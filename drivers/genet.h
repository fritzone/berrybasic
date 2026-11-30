#ifndef GENET_H
#define GENET_H

#include <stdint.h>

// ---------------------------------------------------------------------------
// BCM2711 GENET v5 Ethernet MAC + BCM54213PE PHY (Raspberry Pi 4 / 400 / CM4).
//
// A polled driver: no interrupts. Frames move through one DMA ring per
// direction (the "default" ring 16, all 256 descriptors). The descriptors live
// in the controller's own register space; only the packet buffers are in RAM.
// The link (autonegotiation, cable plug/unplug) is watched by genet_link_poll(),
// so bring-up never blocks waiting for a cable.
//
// genet_init() runs a loopback self-test (MAC, then PHY at 1000 Mbit/s) that
// picks working RGMII clock delays; everything is logged with a [GENET] tag.
//
// Real hardware only: QEMU's raspi4b does not model GENET (it faults).
// ---------------------------------------------------------------------------

// Largest frame genet_send() accepts / genet_recv() returns: 14-byte header +
// 1500 payload + one 802.1Q tag. The FCS is added on TX and stripped on RX.
#define GENET_MAX_FRAME  1518

typedef struct {
    int up;          // 1 = link established
    int speed;       // 10, 100 or 1000 (Mbit/s), 0 while down
    int full_duplex; // 1 = full, 0 = half
} genet_link;

typedef struct {
    uint32_t rx_frames;
    uint32_t rx_errors;      // CRC / overrun / oversize / fragmented frames dropped
    uint32_t rx_discards;    // frames the MAC dropped because the ring was full
    uint32_t tx_frames;
    uint32_t tx_busy;        // sends refused because the TX ring stayed full
} genet_stats;

// Probe and initialise the controller and PHY, program `mac` as the station
// address and start autonegotiation. Returns 0 on success, <0 when no usable
// GENET/PHY is present. The link comes up later (see genet_link_poll).
int  genet_init(const uint8_t mac[6]);

// Check the PHY link state (a few MDIO reads) and reprogram the MAC on a change.
// Fills *st (may be 0) and returns 1 if the state changed since the last call.
int  genet_link_poll(genet_link *st);

// Queue one frame (destination MAC first, no FCS; 14..GENET_MAX_FRAME bytes;
// short frames are zero-padded to the 60-byte Ethernet minimum). The frame is
// copied, so the caller's buffer is free on return. 0 = queued, <0 = error/full.
int  genet_send(const void *frame, int len);

// Fetch the next received frame. Returns its length (>0) and points *frame at
// it - inside the driver's DMA buffer, valid until genet_recv_done() - or 0 if
// nothing is waiting. Every frame returned must be released with genet_recv_done().
int  genet_recv(const uint8_t **frame);
void genet_recv_done(void);

// Accept every frame on the wire (1), or only broadcast + our own address (0).
void genet_set_promisc(int on);

// Diagnostics: genet_watch() runs a one-shot health check some seconds after
// link up (call it regularly, e.g. with the link poll); genet_diag_dump()
// logs the controller's registers, ring indices, MIB counters and PHY state.
void genet_watch(void);
void genet_diag_dump(const char *why);

uint32_t           genet_phy_id(void);   // PHY ID (regs 2:3), 0 before init
const genet_stats *genet_get_stats(void);

#endif
