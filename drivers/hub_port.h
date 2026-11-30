#ifndef HUB_PORT_H
#define HUB_PORT_H

#include <stdint.h>

// Bringing up the device on a USB 2.0 hub's downstream port: debounce the
// connection, reset the port, read the speed. Pure logic over the hub-class
// requests the caller supplies, so it runs unchanged against the real xHCI
// driver (drivers/xhci.c) and against simulated hubs on the host
// (drivers/test/hub). See hub_port.c for the sequence and why.

// wPortStatus bits (USB 2.0 11.24.2.7.1).
#define HP_PS_CONNECTION  0x0001
#define HP_PS_ENABLE      0x0002
#define HP_PS_SUSPEND     0x0004
#define HP_PS_OVERCURRENT 0x0008
#define HP_PS_RESET       0x0010
#define HP_PS_POWER       0x0100
#define HP_PS_LOWSPEED    0x0200
#define HP_PS_HIGHSPEED   0x0400
// wPortChange bits (11.24.2.7.2).
#define HP_PC_CONNECTION  0x0001
#define HP_PC_ENABLE      0x0002
#define HP_PC_SUSPEND     0x0004
#define HP_PC_OVERCURRENT 0x0008
#define HP_PC_RESET       0x0010
// Port feature selectors (table 11-17).
#define HP_F_PORT_ENABLE   1
#define HP_F_PORT_RESET    4
#define HP_F_PORT_POWER    8
#define HP_F_C_CONNECTION 16
#define HP_F_C_ENABLE     17
#define HP_F_C_RESET      20

// Speeds, numbered as xHCI does.
#define HP_SPEED_FS 1
#define HP_SPEED_LS 2
#define HP_SPEED_HS 3

// The hub-class requests and services the caller provides.
typedef struct hub_port_io {
    void *ctx;
    // GET_STATUS(port): wPortStatus and wPortChange. 0, or <0 on failure.
    int  (*status)(void *ctx, int port, uint32_t *st, uint32_t *ch);
    // SET_FEATURE (set=1) / CLEAR_FEATURE (set=0). 0, -2 if the hub
    // refused it (STALL), other <0 on failure.
    int  (*feature)(void *ctx, int port, int set, int feature);
    // Wait (and keep other devices serviced meanwhile).
    void (*sleep_ms)(void *ctx, uint32_t ms);
    // Free-running microsecond clock (wraps).
    uint32_t (*now_us)(void *ctx);
    // Write one log line (no trailing newline).
    void (*log)(void *ctx, const char *line);
    // Log prefix naming the hub, e.g. "[HUB] 1.3".
    const char *who;
} hub_port_io;

// Flags for hub_port_up.
#define HP_POWER_CYCLE 1   // power-cycle the port once if resets keep failing
#define HP_QUICK       2   // two resets instead of four (a retry of a failing port)
#define HP_VERBOSE     4   // log each failed reset's status trace, not only a summary

// Bring up the device on a connected port: wait until the connection is
// stable, reset the port until it is enabled, and return the device's speed
// (HP_SPEED_*), or 0 if it would not come up (every step is logged).
// pgood_ms: the hub's power-on-to-power-good time (bPwrOn2PwrGood * 2).
int hub_port_up(const hub_port_io *io, int port, int pgood_ms, int flags);

// The timings, in ms. They follow RISC OS (which drives the same Pi 4 + laptop
// shell hub chain), NetBSD and Linux; see hub_port.c.
#define HP_DEBOUNCE_STEP_MS    25   // connection must not change for ...
#define HP_DEBOUNCE_STABLE_MS 100   // ... this long (USB 2.0 7.1.7.3)
#define HP_DEBOUNCE_LIMIT_MS 1500   // give up on a bouncing connection
#define HP_SETTLE_MS          200   // more power-up time before the reset (300 in all)
#define HP_RESET_POLL_MS       10
#define HP_RESET_TIMEOUT_MS  1000   // for the hub to report the reset is over
#define HP_ENABLE_WAIT_MS     250   // for the port to show ENABLE after that
#define HP_RECOVERY_MS         50   // reset recovery before the device is addressed
#define HP_RETRY_MS           200   // between resets
#define HP_RESET_TRIES          4
#define HP_POWER_OFF_MS       200   // power-cycle: off this long
#define HP_STARTUP_MS         100   // after bring-up, before addressing (RISC OS)

#endif
