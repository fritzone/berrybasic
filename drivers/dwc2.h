#ifndef DWC2_H
#define DWC2_H

#include <stdint.h>

// The DWC2 (USB-C / OTG) host controller primitives that drivers/usb_kbd.c
// owns, exported for the other class drivers on that port (drivers/usb_net.c).
// Channel 0 carries control transfers, 1 and 2 the keyboard and mouse polls;
// other drivers use channels 3 and up.

#define DWC2_EP_CTRL  0
#define DWC2_EP_BULK  2
#define DWC2_EP_INTR  3
#define DWC2_PID_DATA0 0
#define DWC2_PID_DATA1 2

// A control transfer on EP0 (SETUP, optional DATA stage, STATUS). 0 = ok, <0 error.
int dwc2_ctrl(int devaddr, int mps, int lowspeed, uint8_t bmReqType, uint8_t bReq,
              uint16_t wVal, uint16_t wIdx, uint16_t wLen, void *data);

// Asynchronous transfer on one channel: start it, then poll for completion. A
// NAKed bulk transaction is retried by the controller itself, so a bulk IN
// started with no data waiting simply stays pending until data arrives.
// `buf` must be 4-byte aligned (DMA); cache maintenance is the caller's job.
void dwc2_chan_start(int ch, int devaddr, int ep, int dir_in, int type, int mps,
                     int pid, void *buf, int len, int lowspeed);
// 0 = still running; 1 = complete (*left = bytes of the request NOT moved, so
// a short IN packet shows as left > 0); <0 = STALL (-2),
// transaction error (-3) or another failure (-1). The channel is idle after
// any nonzero result.
int  dwc2_chan_poll(int ch, int *left);
// Halt a running channel (e.g. before re-arming it). Safe if idle.
void dwc2_chan_abort(int ch);

#endif
