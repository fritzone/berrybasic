#ifndef USB_NET_H
#define USB_NET_H

#include <stdint.h>

// USB CDC-ECM Ethernet adapter on the DWC2 (USB-C / OTG) port. This is what
// QEMU's `-device usb-net` presents, so the IP stack has a NIC under emulation;
// standard CDC-ECM dongles on that port work the same way.
//
// Same shape as drivers/genet.h, so drivers/eth.c can use either.

// Called by the DWC2 enumeration (drivers/usb_kbd.c) for a communications-class
// device that has just been given address `addr`. 0 = attached.
int  usbnet_attach(int addr, int ep0_mps, int lowspeed, int nconfigs);

int            usbnet_present(void);
const uint8_t *usbnet_mac(void);        // the adapter's own MAC (iMACAddress)
int            usbnet_link_up(void);    // 1 once configured (no carrier reports)

// Send one frame (destination MAC first, no FCS, 14..1514 bytes). 0 = sent.
int  usbnet_send(const void *frame, int len);
// Next received frame: length (> 0) and *frame pointing into the driver's
// buffer until usbnet_recv_done(); 0 if none.
int  usbnet_recv(const uint8_t **frame);
void usbnet_recv_done(void);

typedef struct {
    uint32_t rx_frames, rx_errors, tx_frames, tx_errors;
} usbnet_stats;
const usbnet_stats *usbnet_get_stats(void);

#endif
