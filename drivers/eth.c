#include "eth.h"
#include "genet.h"
#include "usb_net.h"
#include "uart.h"

// ---------------------------------------------------------------------------
// Ethernet layer over the GENET driver (see include/eth.h).
//
// Phase-1 diagnostics (ETH_DIAG): frames with the experimental EtherType
// 0x88B5 are answered by a built-in responder, so the whole TX/RX path can be
// checked from another machine on the LAN with tools/ethtest.py, before any IP
// stack exists:
//   - payload "BBPING..." -> we reply "BBPONG..." (same bytes after the tag)
//     to the sender;
//   - on every link-up we broadcast one "BBHELLO <mac> <speed>" frame.
// ---------------------------------------------------------------------------

#ifndef ETH_DIAG
#define ETH_DIAG 1
#endif

const uint8_t ETH_BROADCAST[ETH_ALEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

#define MAX_HANDLERS   8
#define RX_BUDGET      32          // frames dispatched per eth_poll (keeps it short)
#define LINK_POLL_US   250000      // MDIO link check interval
#define TRACE_TX       16          // log the first N frames sent ...
#define TRACE_RX       32          // ... and received (bring-up diagnostics)

static struct { uint16_t type; eth_handler fn; } g_handlers[MAX_HANDLERS];

static int        g_present;
static uint8_t    g_mac[ETH_ALEN];
static genet_link g_link;
static int        g_nic = ETH_NIC_GENET;

// --- the NIC under us: the onboard GENET, or a USB CDC-ECM adapter ---------
void eth_use_nic(int nic) { g_nic = nic; }
int  eth_nic(void)        { return g_nic; }

static int nic_init(const uint8_t *mac) {
    if (g_nic == ETH_NIC_USB) return usbnet_present();
    return genet_init(mac) == 0;
}

static int nic_send(const void *f, int len) {
    return g_nic == ETH_NIC_USB ? usbnet_send(f, len) : genet_send(f, len);
}

static int nic_recv(const uint8_t **f) {
    return g_nic == ETH_NIC_USB ? usbnet_recv(f) : genet_recv(f);
}

static void nic_recv_done(void) {
    if (g_nic == ETH_NIC_USB) usbnet_recv_done(); else genet_recv_done();
}

// 1 if the link state changed. A USB adapter reports no carrier: it is "up"
// once configured, at the speed of its bus (12 Mbit/s full speed).
static int nic_link_poll(genet_link *l) {
    if (g_nic != ETH_NIC_USB) return genet_link_poll(l);
    int up = usbnet_link_up();
    if (up == l->up) return 0;
    l->up = up; l->speed = up ? 12 : 0; l->full_duplex = 1;
    return 1;
}

static uint32_t nic_rx_errors(void) {
    if (g_nic == ETH_NIC_USB) return usbnet_get_stats()->rx_errors;
    const genet_stats *gs = genet_get_stats();
    return gs->rx_errors + gs->rx_discards;
}
static eth_stats  g_stats;
static uint8_t    g_txbuf[ETH_FRAME_MAX] __attribute__((aligned(8)));
static uint32_t   g_rx_foreign;    // unicast frames for another station (promiscuous)
static int        g_trace_tx = TRACE_TX, g_trace_rx = TRACE_RX;

static inline uint32_t clo(void) { return *(volatile uint32_t *)0xFE003004UL; }

static void bcopy8(uint8_t *d, const uint8_t *s, int n) { while (n-- > 0) *d++ = *s++; }

void eth_format_mac(const uint8_t *m, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 6; i++) {
        out[i * 3]     = hx[m[i] >> 4];
        out[i * 3 + 1] = hx[m[i] & 15];
        out[i * 3 + 2] = (i < 5) ? ':' : 0;
    }
}

// "[ETH] tx #3 len 342 ff:ff:ff:ff:ff:ff <- e4:5f:01:ac:38:26 IPv4 udp 68>67 (ok)"
static void trace_frame(const char *dir, int no, const uint8_t *f, int len, const char *res) {
    static const char hx[] = "0123456789abcdef";
    char b[160]; int n = 0;
#define PS(str) do { const char *q_ = (str); while (*q_ && n < 150) b[n++] = *q_++; } while (0)
#define PD(v)   do { char d_[12]; int k_ = 0; uint32_t u_ = (uint32_t)(v); \
                     do { d_[k_++] = (char)('0' + u_ % 10); u_ /= 10; } while (u_); \
                     while (k_ && n < 150) b[n++] = d_[--k_]; } while (0)
    char m[18];
    PS("[ETH] "); PS(dir); PS(" #"); PD(no); PS(" len "); PD(len); PS(" ");
    eth_format_mac(f, m); PS(m); PS(" <- "); eth_format_mac(f + 6, m); PS(m);
    uint16_t type = (uint16_t)((f[12] << 8) | f[13]);
    const uint8_t *p = f + ETH_HLEN;
    int pl = len - ETH_HLEN;
    if (type == ETHERTYPE_ARP && pl >= 28) {
        PS(p[7] == 1 ? " ARP who-has " : " ARP reply ");
        PD(p[24]); PS("."); PD(p[25]); PS("."); PD(p[26]); PS("."); PD(p[27]);
    } else if (type == ETHERTYPE_IPV4 && pl >= 20) {
        int hl = (p[0] & 15) * 4;
        PS(" IPv4 "); PD(p[12]); PS("."); PD(p[13]); PS("."); PD(p[14]); PS("."); PD(p[15]);
        PS(">"); PD(p[16]); PS("."); PD(p[17]); PS("."); PD(p[18]); PS("."); PD(p[19]);
        if (p[9] == 17 && pl >= hl + 8) {
            PS(" udp "); PD((p[hl] << 8) | p[hl + 1]); PS(">"); PD((p[hl + 2] << 8) | p[hl + 3]);
        } else if (p[9] == 6) PS(" tcp");
        else if (p[9] == 1) PS(" icmp");
    } else {
        PS(" type ");
        for (int i = 12; i < 14; i++) { b[n++] = hx[f[i] >> 4]; b[n++] = hx[f[i] & 15]; }
    }
    if (res) { PS(" ("); PS(res); PS(")"); }
    b[n++] = '\n'; b[n] = 0;
#undef PS
#undef PD
    uart_puts(b);
}

int eth_register(uint16_t type, eth_handler fn) {
    int free_slot = -1;
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (g_handlers[i].fn && g_handlers[i].type == type) {
            g_handlers[i].fn = fn;                  // replace (or remove, fn == 0)
            return 0;
        }
        if (!g_handlers[i].fn && free_slot < 0) free_slot = i;
    }
    if (!fn) return 0;
    if (free_slot < 0) return -1;
    g_handlers[free_slot].type = type;
    g_handlers[free_slot].fn   = fn;
    return 0;
}

int eth_send_raw(const void *frame, int len) {
    int r = !g_present ? -10 : !g_link.up ? -11 : nic_send(frame, len);
    if (g_trace_tx > 0 && len >= ETH_HLEN) {
        g_trace_tx--;
        trace_frame("tx", (int)(g_stats.tx_frames + g_stats.tx_errors + 1), (const uint8_t *)frame, len,
                    r == 0 ? "queued" : r == -11 ? "DROPPED: link down" : r == -3 ? "DROPPED: TX ring full"
                                                                       : "DROPPED: NIC error");
    }
    if (r < 0) { g_stats.tx_errors++; return -1; }
    g_stats.tx_frames++;
    g_stats.tx_bytes += (uint32_t)len;
    return 0;
}

int eth_send(const uint8_t *dst, uint16_t type, const void *payload, int len) {
    if (len < 0 || len > ETH_MTU) { g_stats.tx_errors++; return -1; }
    bcopy8(g_txbuf, dst, ETH_ALEN);
    bcopy8(g_txbuf + 6, g_mac, ETH_ALEN);
    g_txbuf[12] = (uint8_t)(type >> 8);
    g_txbuf[13] = (uint8_t)type;
    bcopy8(g_txbuf + ETH_HLEN, (const uint8_t *)payload, len);
    return eth_send_raw(g_txbuf, ETH_HLEN + len);
}

#if ETH_DIAG
static void diag_rx(const uint8_t *src, const uint8_t *dst, const uint8_t *p, int len) {
    (void)dst;
    static const char ping[6] = { 'B', 'B', 'P', 'I', 'N', 'G' };
    if (len < 6) return;
    for (int i = 0; i < 6; i++) if (p[i] != ping[i]) return;
    static uint8_t reply[ETH_MTU];
    bcopy8(reply, p, len);
    reply[2] = 'P'; reply[3] = 'O'; reply[4] = 'N'; reply[5] = 'G';
    uint8_t to[ETH_ALEN];
    bcopy8(to, src, ETH_ALEN);                      // src points into the RX buffer
    eth_send(to, ETHERTYPE_TEST, reply, len);
}

static void diag_hello(void) {
    char msg[64];
    int n = 0;
    const char *h = "BBHELLO ";
    while (*h) msg[n++] = *h++;
    eth_format_mac(g_mac, msg + n);
    n += 17;
    msg[n++] = ' ';
    int s = g_link.speed;                           // 10 / 100 / 1000
    char d[5]; int k = 0;
    do { d[k++] = (char)('0' + s % 10); s /= 10; } while (s);
    while (k) msg[n++] = d[--k];
    eth_send(ETH_BROADCAST, ETHERTYPE_TEST, msg, n);
}
#endif

int eth_init(const uint8_t mac[ETH_ALEN]) {
    bcopy8(g_mac, mac, ETH_ALEN);
    char s[18]; eth_format_mac(g_mac, s);
    uart_puts("[ETH] MAC address "); uart_puts(s); uart_puts("\n");

    g_present = nic_init(g_mac);
    if (!g_present) return 0;
#if ETH_DIAG
    eth_register(ETHERTYPE_TEST, diag_rx);
#endif
    return 1;
}

static void dispatch(const uint8_t *f, int len) {
    if (!(f[0] & 1)) {                              // unicast: must be ours (promiscuous mode)
        int mine = 1;
        for (int i = 0; i < ETH_ALEN; i++) if (f[i] != g_mac[i]) mine = 0;
        if (!mine) { g_rx_foreign++; return; }
    }
    if (g_trace_rx > 0) { g_trace_rx--; trace_frame("rx", (int)g_stats.rx_frames + 1, f, len, 0); }
    g_stats.rx_frames++;
    g_stats.rx_bytes += (uint32_t)len;
    uint16_t type = (uint16_t)((f[12] << 8) | f[13]);
    int off = ETH_HLEN;
    if (type == ETHERTYPE_VLAN && len >= ETH_HLEN + 4) {    // skip one 802.1Q tag
        type = (uint16_t)((f[16] << 8) | f[17]);
        off += 4;
    }
    for (int i = 0; i < MAX_HANDLERS; i++)
        if (g_handlers[i].fn && g_handlers[i].type == type) {
            g_handlers[i].fn(f + 6, f, f + off, len - off);
            return;
        }
    g_stats.rx_unhandled++;
}

int eth_poll(void) {
    if (!g_present) return 0;
    int ev = 0;

    static uint32_t last;
    static int first = 1;
    uint32_t now = clo();
    if (first || now - last >= LINK_POLL_US) {
        first = 0;
        last = now;
        if (g_nic == ETH_NIC_GENET) genet_watch();
        if (nic_link_poll(&g_link)) {
            ev |= ETH_EV_LINK;
#if ETH_DIAG
            if (g_link.up) diag_hello();
#endif
        }
    }

    const uint8_t *f;
    int len;
    for (int n = 0; n < RX_BUDGET && (len = nic_recv(&f)) > 0; n++) {
        dispatch(f, len);
        nic_recv_done();
        ev |= ETH_EV_RX;
    }

    g_stats.rx_errors = nic_rx_errors();
    return ev;
}

void eth_diag(const char *why) {
    if (!g_present) return;
    if (g_nic == ETH_NIC_GENET) genet_diag_dump(why);
    char b[160]; int n = 0;
#define PS(str) do { const char *q_ = (str); while (*q_ && n < 150) b[n++] = *q_++; } while (0)
#define PD(v)   do { char d_[12]; int k_ = 0; uint32_t u_ = (uint32_t)(v); \
                     do { d_[k_++] = (char)('0' + u_ % 10); u_ /= 10; } while (u_); \
                     while (k_ && n < 150) b[n++] = d_[--k_]; } while (0)
    PS("[ETH] stats: link "); PS(g_link.up ? "up " : "down "); PD(g_link.speed);
    PS(" | rx "); PD(g_stats.rx_frames); PS(" unhandled "); PD(g_stats.rx_unhandled);
    PS(" foreign "); PD(g_rx_foreign); PS(" nic-err "); PD(g_stats.rx_errors);
    PS(" | tx "); PD(g_stats.tx_frames); PS(" failed "); PD(g_stats.tx_errors);
    b[n++] = '\n'; b[n] = 0;
#undef PS
#undef PD
    uart_puts(b);
}

int  eth_present(void)          { return g_present; }
int  eth_link_up(void)          { return g_link.up; }
int  eth_link_speed(void)       { return g_link.up ? g_link.speed : 0; }
int  eth_link_full_duplex(void) { return g_link.full_duplex; }
const uint8_t *eth_mac(void)    { return g_mac; }
void eth_set_promisc(int on)    { if (g_nic == ETH_NIC_GENET) genet_set_promisc(on); }
const eth_stats *eth_get_stats(void) { return &g_stats; }
