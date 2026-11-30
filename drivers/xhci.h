#ifndef XHCI_H
#define XHCI_H

#include <stdint.h>

// xHCI host-controller driver for the VL805 (Pi 4 USB-A ports). Enumerates every
// device - through hubs at any depth - into a table, drives HID keyboards and
// pointers (mice, touchpads, tablets), and offers a generic control + bulk
// transport so a USB mass-storage stick can be driven on top (see msc.c).
// Returns 1 if the controller is running (devices may still be plugged in later).
int  xhci_kbd_init(uintptr_t mmio_base);

// 1 while at least one keyboard / pointer is attached (they come and go).
int  xhci_kbd_present(void);
int  xhci_mouse_present(void);

// Poll the keyboards; returns a key (see usb_hid.h) or 0 if nothing new.
int  xhci_kbd_getchar(void);

// Poll the pointers. Returns 0 if nothing new; XHCI_PTR_REL with relative
// motion in *dx/*dy (mice, touchpads); or XHCI_PTR_ABS with an absolute
// position scaled to 0..65535 in *dx/*dy (tablets, touch screens). Buttons:
// bit0=left, bit1=right, bit2=middle.
#define XHCI_PTR_REL 1
#define XHCI_PTR_ABS 2
int  xhci_mouse_poll(int *btn, int *dx, int *dy, int *wheel);

// --- device table + transport ---------------------------------------------------
// Every device found is recorded here, hubs included. `cls/subcls/proto` come
// from its first INTERFACE descriptor - or its mass-storage interface, if it has
// one (0x08/0x06/0x50 = a BOT/SCSI stick). `valid` is 0 for empty entries.
typedef struct xhci_dev {
    int slot, speed, root_port, tt_slot, tt_port;
    uint32_t route;
    uint8_t  cls, subcls, proto;      // from the INTERFACE descriptor (hub: cls 0x09)
    int      ifnum, valid;
    int      bulk_in, bulk_out, bulk_mps;  // mass-storage bulk endpoints (0 if none)
    int      hub_port;                // port on the parent hub (0 = on a root port)
    int      parent;                  // table index of the parent hub (-1 = root port)
    int      depth;                   // hub tiers above it (0 = on a root port)
    int      is_hub, nports;
    uint16_t vid, pid;
    uint8_t  dev_class;               // bDeviceClass
} xhci_dev;

int       xhci_dev_count(void);
xhci_dev *xhci_dev_get(int i);        // 0 if out of range

// --- hot-plug (real hardware) -----------------------------------------------
// Look at the hub ports that reported a change (on each hub's status-change
// endpoint; a hub without one is polled once a second): enumerate newly attached
// devices (at any depth), forget the ones that vanished with everything behind
// them, and enumerate again devices that dropped off the bus or stopped working.
// Costs no USB traffic when nothing changed. Call it often (every ~100 ms).
// Returns a bitmask of XHCI_EV_* (0 = no change).
#define XHCI_EV_ADDED     1           // a device was added
#define XHCI_EV_REMOVED   2           // a device was removed
#define XHCI_EV_KBD_NEW   4           // ... and it was a keyboard
#define XHCI_EV_KBD_GONE  8
#define XHCI_EV_PTR_NEW   16          // ... a pointer (mouse / touchpad / tablet)
#define XHCI_EV_PTR_GONE  32
int  xhci_rescan(void);
// 1 if `slot` still describes a live (valid) enumerated device.
int  xhci_slot_valid(int slot);

// 1 (once) when diagnostics worth keeping were logged since the last call and
// things have gone quiet - the kernel then saves the boot log.
int  xhci_take_log_news(void);

// Control transfer on a device's default (EP0) pipe. Buffers MUST come from
// xhci_dma_alloc. Returns 0 on success, <0 on error.
int xhci_control(int slot, unsigned char bmReqType, unsigned char bReq,
                 unsigned short wValue, unsigned short wIndex,
                 unsigned short wLength, void *buf);

// Configure a device's bulk IN + OUT endpoints in one CONFIGURE_ENDPOINT.
// ep_in/ep_out are endpoint ADDRESSES (e.g. 0x81, 0x02); mps is the max packet
// size. 0 on success, <0 on error.
int xhci_bulk_config(int slot, int ep_in, int ep_out, int mps);

// Bulk transfers. Buffers MUST come from xhci_dma_alloc. -> bytes transferred,
// or <0: -1 timeout, -2 stall.
int xhci_bulk_in (int slot, void *buf, int len, int timeout_ms);
int xhci_bulk_out(int slot, const void *buf, int len, int timeout_ms);

// Clear a halted bulk endpoint (CLEAR_FEATURE(HALT) + RESET_ENDPOINT). ep_addr
// is the endpoint address (0x81 / 0x02). 0 on success, <0 on error.
int xhci_ep_reset(int slot, int ep_addr);

// Allocate zeroed, aligned memory from the controller's non-cached DMA arena.
// Bump-only (never freed): allocate once at init, never per transfer.
void *xhci_dma_alloc(unsigned size, unsigned align);

// Log the device tree (path, speed, VID:PID, class, what it is used as).
void xhci_selftest(void);

#endif
