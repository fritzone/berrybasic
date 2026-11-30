#ifndef ETH_H
#define ETH_H

#include <stdint.h>

// ---------------------------------------------------------------------------
// Ethernet layer (network phase 1): one wired interface, raw Ethernet II frames.
//
// Sits on the NIC driver (GENET on the Pi 4) and gives the protocols above it -
// ARP / IPv4 next - a small, hardware-agnostic interface: send a payload with
// an EtherType, register a receive handler per EtherType, watch the link.
// Everything is polled: eth_poll() must be called regularly (the kernel calls
// it from the console idle loop, alongside USB hot-plug).
// ---------------------------------------------------------------------------

#define ETH_ALEN        6
#define ETH_HLEN        14          // dst + src + EtherType
#define ETH_MTU         1500        // max payload
#define ETH_FRAME_MAX   (ETH_HLEN + ETH_MTU)

#define ETHERTYPE_IPV4  0x0800
#define ETHERTYPE_ARP   0x0806
#define ETHERTYPE_VLAN  0x8100
#define ETHERTYPE_IPV6  0x86DD
#define ETHERTYPE_TEST  0x88B5      // IEEE local experimental: BerryBasiC diagnostics

extern const uint8_t ETH_BROADCAST[ETH_ALEN];

// eth_poll() event bits.
#define ETH_EV_LINK     0x1         // link went up or down (see eth_link_up)
#define ETH_EV_RX       0x2         // at least one frame was received

// Called for each received frame of the registered EtherType. `payload` points
// just past the 14-byte header and is only valid during the call.
typedef void (*eth_handler)(const uint8_t *src, const uint8_t *dst,
                            const uint8_t *payload, int len);

typedef struct {
    uint32_t rx_frames, rx_bytes;
    uint32_t rx_unhandled;      // no handler for the EtherType
    uint32_t rx_errors;         // dropped by the NIC (CRC, overrun, ring full)
    uint32_t tx_frames, tx_bytes;
    uint32_t tx_errors;         // link down, bad length, TX ring full
} eth_stats;

// Which network controller eth_init brings up: the Pi's onboard GENET (the
// default) or a USB CDC-ECM adapter on the USB-C port (QEMU's usb-net, or a
// dongle) - select before eth_init / inet_init.
#define ETH_NIC_GENET 1
#define ETH_NIC_USB   2
void eth_use_nic(int nic);
int  eth_nic(void);

// Bring the interface up with station address `mac`. Returns 1 if a NIC is
// present (the link may still be down), 0 otherwise.
int  eth_init(const uint8_t mac[ETH_ALEN]);

// Watch the link and dispatch received frames; returns ETH_EV_* bits.
int  eth_poll(void);

int  eth_present(void);
int  eth_link_up(void);
int  eth_link_speed(void);          // Mbit/s, 0 while the link is down
int  eth_link_full_duplex(void);
const uint8_t *eth_mac(void);

// Send `len` payload bytes to `dst` (6 bytes) with `ethertype`. 0 = sent.
int  eth_send(const uint8_t *dst, uint16_t ethertype, const void *payload, int len);
// Send a complete frame (header included, no FCS). 0 = sent.
int  eth_send_raw(const void *frame, int len);

// Install (or with fn == 0 remove) the handler for one EtherType. 0 = ok,
// -1 = table full.
int  eth_register(uint16_t ethertype, eth_handler fn);

void eth_set_promisc(int on);

// Log the NIC's registers/counters and the layer's statistics (why = a tag).
void eth_diag(const char *why);
const eth_stats *eth_get_stats(void);

// "aa:bb:cc:dd:ee:ff" into out (>= 18 bytes).
void eth_format_mac(const uint8_t *mac, char *out);

#endif
