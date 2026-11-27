#include "usb_net.h"
#include "dwc2.h"
#include "uart.h"
#include "mmu.h"

// ---------------------------------------------------------------------------
// USB CDC-ECM (Ethernet Control Model) driver on the DWC2 port.
//
// The adapter has a communications interface (class 2, subclass 6) carrying
// an Ethernet functional descriptor (its MAC, as a string descriptor index),
// and a data interface (class 0x0A) whose working alternate setting has one
// bulk IN and one bulk OUT endpoint. Each Ethernet frame is one USB transfer:
// a short packet ends it, and a frame that is an exact multiple of the packet
// size is followed by a zero-length packet.
//
// Receive keeps one 1536-byte bulk IN request armed on its own channel; the
// controller retries NAKs by itself, so polling is just "has it completed?".
// Transmit is a synchronous bulk OUT on a second channel. Data toggles are
// tracked here (QEMU's DWC2 model does not update the PID field).
//
// QEMU's usb-net lists RNDIS first and CDC-ECM second; we look through every
// configuration for the ECM one and select it.
// ---------------------------------------------------------------------------

#define CH_RX     3
#define CH_TX     4
#define RX_LEN    1536                 // <= 1536 keeps QEMU's per-packet path
#define ETH_MAX   1514

static int     g_ok, g_addr, g_mps0, g_ls;
static int     g_ep_in, g_ep_out, g_mps = 64;
static int     g_rx_pid = DWC2_PID_DATA0, g_tx_pid = DWC2_PID_DATA0;
static int     g_rx_armed, g_rx_have;
static uint8_t g_mac[6];
static usbnet_stats g_stats;

static uint8_t g_desc[512]   __attribute__((aligned(64)));
static uint8_t g_rx[RX_LEN]  __attribute__((aligned(64)));
static uint8_t g_tx[RX_LEN]  __attribute__((aligned(64)));
static uint8_t g_zlp[4]      __attribute__((aligned(64)));

static inline uint32_t clo(void) { return *(volatile uint32_t *)0xFE003004UL; }

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The MAC lives in a string descriptor as 12 hex digits (UTF-16LE).
static int read_mac(int idx) {
    if (!idx) return -1;
    if (dwc2_ctrl(g_addr, g_mps0, g_ls, 0x80, 6, (uint16_t)((3u << 8) | idx), 0x0409, 26, g_desc) < 0)
        return -1;
    if (g_desc[0] < 26 || g_desc[1] != 3) return -1;
    for (int i = 0; i < 6; i++) {
        int hi = hexval(g_desc[2 + i * 4]), lo = hexval(g_desc[2 + i * 4 + 2]);
        if (hi < 0 || lo < 0) return -1;
        g_mac[i] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}

typedef struct {
    int cfg_value, comm_if, data_if, data_alt, ep_in, ep_out, mps, mac_idx;
} ecm_layout;

// Scan one configuration descriptor for a CDC-ECM function. 1 = found.
static int parse_config(const uint8_t *d, int n, ecm_layout *L) {
    int cur_if = -1, cur_alt = 0, cur_class = 0, cur_sub = 0;
    int in = 0, out = 0, mps = 64;
    L->cfg_value = d[5];
    L->comm_if = L->data_if = -1;
    L->mac_idx = 0;
    for (int i = 0; i + 2 <= n;) {
        int len = d[i], type = d[i + 1];
        if (len < 2 || i + len > n) break;
        if (type == 4 && len >= 9) {                       // interface
            if (L->data_if >= 0 && L->ep_in && L->ep_out) break;   // already complete
            cur_if = d[i + 2]; cur_alt = d[i + 3];
            cur_class = d[i + 5]; cur_sub = d[i + 6];
            in = out = 0;
            if (cur_class == 2 && cur_sub == 6) L->comm_if = cur_if;
        } else if (type == 0x24 && len >= 13 && d[i + 2] == 0x0F && cur_class == 2) {
            L->mac_idx = d[i + 3];                        // Ethernet functional descriptor
        } else if (type == 5 && len >= 7 && cur_class == 0x0A && L->comm_if >= 0) {
            int ea = d[i + 2], at = d[i + 3] & 3;
            int m = (d[i + 4] | (d[i + 5] << 8)) & 0x7FF;
            if (at == 2) {
                if (ea & 0x80) in = ea & 15; else out = ea & 15;
                if (m) mps = m;
                if (in && out) {
                    L->data_if = cur_if; L->data_alt = cur_alt;
                    L->ep_in = in; L->ep_out = out; L->mps = mps;
                }
            }
        }
        i += len;
    }
    return L->comm_if >= 0 && L->data_if >= 0;
}

static void rx_arm(void) {
    dcache_clean_inval(g_rx, RX_LEN);                     // no dirty lines over the DMA
    dwc2_chan_start(CH_RX, g_addr, g_ep_in, 1, DWC2_EP_BULK, g_mps, g_rx_pid, g_rx, RX_LEN, g_ls);
    g_rx_armed = 1;
}

int usbnet_attach(int addr, int ep0_mps, int lowspeed, int nconfigs) {
    g_addr = addr; g_mps0 = ep0_mps; g_ls = lowspeed;
    uart_puts("[USBNET] communications device, looking for CDC Ethernet\n");
    if (nconfigs < 1) nconfigs = 1;
    ecm_layout L = { 0 };
    int found = 0;
    for (int c = 0; c < nconfigs && c < 4 && !found; c++) {
        if (dwc2_ctrl(addr, ep0_mps, lowspeed, 0x80, 6, (uint16_t)((2u << 8) | c), 0, 9, g_desc) < 0) continue;
        int tl = g_desc[2] | (g_desc[3] << 8);
        if (tl > (int)sizeof g_desc) tl = (int)sizeof g_desc;
        if (dwc2_ctrl(addr, ep0_mps, lowspeed, 0x80, 6, (uint16_t)((2u << 8) | c), 0, (uint16_t)tl, g_desc) < 0) continue;
        L.ep_in = L.ep_out = 0;
        found = parse_config(g_desc, tl, &L);
    }
    if (!found) { uart_puts("[USBNET] no CDC-ECM configuration (RNDIS-only devices are not supported)\n"); return -1; }

    if (read_mac(L.mac_idx) < 0) {                        // no usable MAC string: make one up
        static const uint8_t m[6] = { 0x02, 'B', 'B', 'U', 'S', 'B' };
        for (int i = 0; i < 6; i++) g_mac[i] = m[i];
    }
    if (dwc2_ctrl(addr, ep0_mps, lowspeed, 0x00, 9, (uint16_t)L.cfg_value, 0, 0, 0) < 0) {
        uart_puts("[USBNET] SET_CONFIGURATION failed\n"); return -2;
    }
    if (L.data_alt)                                        // the alternate setting with the endpoints
        dwc2_ctrl(addr, ep0_mps, lowspeed, 0x01, 11, (uint16_t)L.data_alt, (uint16_t)L.data_if, 0, 0);
    // SET_ETHERNET_PACKET_FILTER: directed + broadcast + all multicast (a
    // device that does not implement it stalls; that is fine).
    dwc2_ctrl(addr, ep0_mps, lowspeed, 0x21, 0x43, 0x000E, (uint16_t)L.comm_if, 0, 0);

    g_ep_in = L.ep_in; g_ep_out = L.ep_out; g_mps = L.mps;
    g_rx_pid = g_tx_pid = DWC2_PID_DATA0;
    g_ok = 1;
    uart_dec("[USBNET] CDC-ECM ready, configuration ", (uint32_t)L.cfg_value);
    uart_dec("[USBNET] bulk in/out endpoints ", (uint32_t)(g_ep_in * 10 + g_ep_out));
    rx_arm();
    return 0;
}

int            usbnet_present(void) { return g_ok; }
const uint8_t *usbnet_mac(void)     { return g_mac; }
int            usbnet_link_up(void) { return g_ok; }
const usbnet_stats *usbnet_get_stats(void) { return &g_stats; }

// Wait (briefly) for a synchronous OUT transfer on the TX channel.
static int tx_wait(void) {
    uint32_t t = clo();
    for (;;) {
        int r = dwc2_chan_poll(CH_TX, 0);
        if (r) return r;
        if (clo() - t > 20000) { dwc2_chan_abort(CH_TX); return -5; }
    }
}

static void toggle(int *pid, int packets) { if (packets & 1) *pid ^= DWC2_PID_DATA1; }

int usbnet_send(const void *frame, int len) {
    if (!g_ok || len < 14 || len > ETH_MAX) return -1;
    const uint8_t *s = (const uint8_t *)frame;
    for (int i = 0; i < len; i++) g_tx[i] = s[i];
    dcache_clean_inval(g_tx, (uint64_t)len);
    dwc2_chan_start(CH_TX, g_addr, g_ep_out, 0, DWC2_EP_BULK, g_mps, g_tx_pid, g_tx, len, g_ls);
    int r = tx_wait();
    if (r != 1) { g_stats.tx_errors++; return -2; }
    toggle(&g_tx_pid, (len + g_mps - 1) / g_mps);
    if (len % g_mps == 0) {                               // no short packet ended it: a ZLP does
        dwc2_chan_start(CH_TX, g_addr, g_ep_out, 0, DWC2_EP_BULK, g_mps, g_tx_pid, g_zlp, 0, g_ls);
        if (tx_wait() == 1) toggle(&g_tx_pid, 1);
    }
    g_stats.tx_frames++;
    return 0;
}

int usbnet_recv(const uint8_t **frame) {
    if (!g_ok) return 0;
    if (g_rx_have) usbnet_recv_done();                    // caller forgot to release
    if (!g_rx_armed) rx_arm();
    int left = 0;
    int r = dwc2_chan_poll(CH_RX, &left);
    if (r == 0) return 0;                                 // nothing yet
    g_rx_armed = 0;
    if (r < 0) { g_stats.rx_errors++; rx_arm(); return 0; }
    int got = RX_LEN - left;
    // Packets moved: the data packets, plus a zero-length one if that is what
    // ended a transfer whose data filled whole packets.
    int packets = got ? (got + g_mps - 1) / g_mps : 1;
    if (got && got % g_mps == 0 && got < RX_LEN) packets++;
    toggle(&g_rx_pid, packets);
    if (got < 14) { rx_arm(); return 0; }                 // a lone ZLP / runt
    dcache_clean_inval(g_rx, (uint64_t)got);              // read what the DMA wrote
    *frame = g_rx;
    g_rx_have = 1;
    g_stats.rx_frames++;
    return got;
}

void usbnet_recv_done(void) {
    if (!g_rx_have) return;
    g_rx_have = 0;
    rx_arm();
}
