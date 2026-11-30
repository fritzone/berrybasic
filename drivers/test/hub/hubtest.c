// Host unit test of the hub port bring-up (drivers/hub_port.c).
//   drivers/test/hub/run.sh        (-v prints every log line)
//
// Each case is a simulated hub port with a virtual clock, set up to behave
// like a particular kind of hub or device: instant (QEMU), slow to start and
// flag its reset (what the Pi 4's onboard hub appears to do with the CrowView
// Note's hub on it), bouncing devices, refused requests, dead ports, and so
// on. The bring-up must end with the right speed, within a time bound, having
// logged enough to tell what happened.

#include <stdio.h>
#include <string.h>
#include "hub_port.h"

static int fails, checks, verbose;
#define CHECK(cond) do { checks++; if (!(cond)) { fails++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// --- the simulated port ---------------------------------------------------------
typedef struct {
    // behaviour
    int speed;                 // HP_SPEED_* of the device
    int start_ms;              // the reset starts this long after the request ...
    int len_ms;                // ... and lasts this long
    int hide_reset_bit;        // PORT_RESET never reads 1
    int no_c_reset;            // C_PORT_RESET is never set
    int enable_ms;             // ENABLE comes this long after the reset ends
    int fail_resets;           // the first N resets end with the port disabled
    int bounce_resets;         // the first N resets: the device drops off ...
    int bounce_back_ms;        // ... and reconnects this long after the reset ends
    int bounce_enabled;        // ... and the port ends up enabled anyway
    int abandon_resets;        // the first N resets: the device drops off, the hub
                               // gives up the reset (no C_PORT_RESET), it reconnects
    int stall_resets;          // the first N PORT_RESET requests are refused
    int dead_until_power_cycle;
    int unplug_at_reset;       // the device is unplugged at reset N (0 = never)
    int flap_until_ms;         // the connection toggles every 30 ms until then
    int never_connects;        // nothing plugged in
    // state
    uint64_t now_us;
    int powered, connected, enabled, resetting, unplugged;
    uint32_t chg;
    int resets, power_cycles, requests;
    long t_start, t_end, t_enable, t_reconnect;   // pending events (ms), -1 = none
    int outcome;               // of the pending reset: 0 ok, 1 disabled, 2 bounce, 3 abandoned
    long last_flap;
    char log[64][300];
    int nlog;
} sim;

static long now_ms(const sim *s) { return (long)(s->now_us / 1000); }

// Apply every pending event that is due.
static void update(sim *s) {
    long t = now_ms(s);
    while (s->flap_until_ms && !s->unplugged && t < s->flap_until_ms && t - s->last_flap >= 30) {
        s->last_flap += 30;
        s->connected = !s->connected; s->chg |= HP_PC_CONNECTION; s->enabled = 0;
    }
    if (s->flap_until_ms && t >= s->flap_until_ms && !s->connected && !s->unplugged && s->powered) {
        s->connected = 1; s->chg |= HP_PC_CONNECTION;
    }
    if (s->t_start >= 0 && t >= s->t_start) {
        s->t_start = -1;
        s->resetting = 1; s->enabled = 0;
        if (s->outcome == 2 || s->outcome == 3) { s->connected = 0; s->chg |= HP_PC_CONNECTION; }
    }
    if (s->t_end >= 0 && t >= s->t_end) {
        s->t_end = -1;
        s->resetting = 0;
        if (!s->no_c_reset && s->outcome != 3) s->chg |= HP_PC_RESET;
        if (s->outcome == 0 && s->connected) s->t_enable = t + s->enable_ms;
        if (s->outcome == 2 || s->outcome == 3) s->t_reconnect = t + s->bounce_back_ms;
    }
    if (s->t_reconnect >= 0 && t >= s->t_reconnect) {
        s->t_reconnect = -1;
        if (!s->unplugged && s->powered) {
            s->connected = 1; s->chg |= HP_PC_CONNECTION;
            if (s->bounce_enabled) s->enabled = 1;
        }
    }
    if (s->t_enable >= 0 && t >= s->t_enable) {
        s->t_enable = -1;
        if (s->connected) s->enabled = 1;
    }
}

static void cost(sim *s) { s->now_us += 500; s->requests++; }   // a control transfer

static int sim_status(void *ctx, int port, uint32_t *st, uint32_t *ch) {
    (void)port;
    sim *s = ctx;
    cost(s); update(s);
    uint32_t v = 0;
    if (s->connected) v |= HP_PS_CONNECTION;
    if (s->enabled) v |= HP_PS_ENABLE;
    if (s->resetting && !s->hide_reset_bit) v |= HP_PS_RESET;
    if (s->powered) v |= HP_PS_POWER;
    if (s->enabled && s->speed == HP_SPEED_HS) v |= HP_PS_HIGHSPEED;
    if (s->connected && s->speed == HP_SPEED_LS) v |= HP_PS_LOWSPEED;
    *st = v; *ch = s->chg;
    return 0;
}

static int sim_feature(void *ctx, int port, int set, int f) {
    (void)port;
    sim *s = ctx;
    cost(s); update(s);
    if (set && f == HP_F_PORT_RESET) {
        if (s->stall_resets > 0) { s->stall_resets--; return -2; }
        if (!s->connected || !s->powered) return 0;         // nothing to reset
        s->resets++;
        // A new request restarts a reset that is still pending.
        s->t_start = now_ms(s) + s->start_ms;
        s->t_end = s->t_start + s->len_ms;
        s->t_enable = -1; s->t_reconnect = -1;
        if (s->unplug_at_reset && s->resets == s->unplug_at_reset) {
            s->unplugged = 1; s->connected = 0; s->enabled = 0; s->chg |= HP_PC_CONNECTION;
            s->t_start = s->t_end = -1;
        } else if (s->dead_until_power_cycle && !s->power_cycles) s->outcome = 1;
        else if (s->resets <= s->fail_resets) s->outcome = 1;
        else if (s->resets <= s->bounce_resets) s->outcome = 2;
        else if (s->resets <= s->abandon_resets) s->outcome = 3;
        else s->outcome = 0;
        return 0;
    }
    if (!set && f == HP_F_C_RESET)      { s->chg &= ~HP_PC_RESET; return 0; }
    if (!set && f == HP_F_C_ENABLE)     { s->chg &= ~HP_PC_ENABLE; return 0; }
    if (!set && f == HP_F_C_CONNECTION) { s->chg &= ~HP_PC_CONNECTION; return 0; }
    if (!set && f == HP_F_PORT_ENABLE)  { s->enabled = 0; return 0; }
    if (!set && f == HP_F_PORT_POWER) {
        if (s->connected) s->chg |= HP_PC_CONNECTION;
        s->powered = 0; s->connected = 0; s->enabled = 0; s->resetting = 0;
        s->t_start = s->t_end = s->t_enable = s->t_reconnect = -1;
        return 0;
    }
    if (set && f == HP_F_PORT_POWER) {
        if (!s->powered) {
            s->powered = 1; s->power_cycles++;
            if (!s->unplugged && !s->never_connects) s->t_reconnect = now_ms(s) + 60;   // device boots
        }
        return 0;
    }
    return -2;
}

static void sim_sleep(void *ctx, uint32_t ms) { sim *s = ctx; s->now_us += (uint64_t)ms * 1000; update(s); }
static uint32_t sim_now(void *ctx) { return (uint32_t)((sim *)ctx)->now_us; }
static void sim_log(void *ctx, const char *line) {
    sim *s = ctx;
    if (verbose) printf("      %s\n", line);
    if (s->nlog < 64) { strncpy(s->log[s->nlog], line, sizeof s->log[0] - 1); s->nlog++; }
}

static int logged(const sim *s, const char *what) {
    for (int i = 0; i < s->nlog; i++) if (strstr(s->log[i], what)) return 1;
    return 0;
}

// A port with the device connected and the hub's port powered, at a time well
// past power-on.
static void sim_init(sim *s) {
    memset(s, 0, sizeof *s);
    s->speed = HP_SPEED_HS; s->len_ms = 15;
    s->now_us = 5000000;
    s->powered = 1; s->connected = 1;
    s->t_start = s->t_end = s->t_enable = s->t_reconnect = -1;
}

static hub_port_io io_for(sim *s) {
    hub_port_io io = { s, sim_status, sim_feature, sim_sleep, sim_now, sim_log, "[HUB] 1" };
    return io;
}

// Bring the port up; returns the speed and puts the time taken in *ms.
static int run(sim *s, int flags, long *ms) {
    hub_port_io io = io_for(s);
    uint64_t t0 = s->now_us;
    int sp = hub_port_up(&io, 1, 100, flags);
    *ms = (long)((s->now_us - t0) / 1000);
    return sp;
}

#define FULL (HP_POWER_CYCLE | HP_VERBOSE)

// --- the driver's previous reset loop, for the reproduction check ----------------------
// Reset, wait for PORT_RESET to read 0, clear C_PORT_RESET, wait 20 ms, and
// call it failed if the port is not enabled; three tries.
static int old_reset(sim *s, int *not_enabled_lines) {
    hub_port_io io = io_for(s);
    uint32_t st = 0, ch = 0;
    *not_enabled_lines = 0;
    io.feature(s, 1, 0, HP_F_C_CONNECTION);
    for (int attempt = 0; attempt < 3; attempt++) {
        io.feature(s, 1, 1, HP_F_PORT_RESET);
        for (int i = 0; i < 50; i++) {
            io.sleep_ms(s, 10);
            if (io.status(s, 1, &st, &ch) == 0 && !(st & HP_PS_RESET)) break;
        }
        io.feature(s, 1, 0, HP_F_C_RESET);
        io.sleep_ms(s, 20);
        io.status(s, 1, &st, &ch);
        if (st & HP_PS_ENABLE) return 1;
        if (st == 0x0101) (*not_enabled_lines)++;
        io.sleep_ms(s, 50);
    }
    return 0;
}

// --- cases ------------------------------------------------------------------------------
int main(int argc, char **argv) {
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    sim s; long ms; int sp, n;

    printf("instant hub (QEMU's usb-hub)\n");
    sim_init(&s); s.len_ms = 0;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 1); CHECK(ms < 450);
    CHECK(logged(&s, "HS device, port enabled:"));

    printf("slow hub: reset starts late, PORT_RESET never shows, ENABLE 30 ms after\n");
    // The model of the Pi 4 onboard hub + CrowView hub. First: the old loop
    // fails on it exactly as the boot log shows (status 0101, three times).
    sim_init(&s); s.start_ms = 5; s.len_ms = 20; s.hide_reset_bit = 1; s.enable_ms = 30;
    CHECK(old_reset(&s, &n) == 0); CHECK(n == 3); CHECK(s.resets == 3);
    sim_init(&s); s.start_ms = 5; s.len_ms = 20; s.hide_reset_bit = 1; s.enable_ms = 30;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 1); CHECK(ms < 500);

    printf("slower still: reset starts after 40 ms and lasts 60 ms\n");
    sim_init(&s); s.start_ms = 40; s.len_ms = 60; s.hide_reset_bit = 1; s.enable_ms = 100;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 1);

    printf("hub that never sets C_PORT_RESET (but enables the port)\n");
    sim_init(&s); s.start_ms = 5; s.len_ms = 20; s.no_c_reset = 1; s.enable_ms = 0;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 1);
    CHECK(logged(&s, "no reset-change bit"));

    printf("full- and low-speed devices\n");
    sim_init(&s); s.speed = HP_SPEED_FS;
    CHECK(run(&s, FULL, &ms) == HP_SPEED_FS);
    sim_init(&s); s.speed = HP_SPEED_LS;
    CHECK(run(&s, FULL, &ms) == HP_SPEED_LS);

    printf("the first two resets end with the port disabled\n");
    sim_init(&s); s.fail_resets = 2;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 3);
    CHECK(logged(&s, "reset over but the port is not enabled"));
    CHECK(logged(&s, "at reset 3"));

    printf("device drops off the bus during the first reset and comes back\n");
    sim_init(&s); s.bounce_resets = 1; s.bounce_back_ms = 40;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 2);
    CHECK(logged(&s, "dropped off the bus"));

    printf("device drops off during the reset and the hub abandons it (no C_PORT_RESET)\n");
    // As the Pi 4's onboard hub did with the CrowView's hub: "0511/0000@10
    // 0101/0001@20". The retry must not wait out the 1 s reset timeout.
    sim_init(&s); s.abandon_resets = 1; s.bounce_back_ms = 5;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 2); CHECK(ms < 1100);
    CHECK(logged(&s, "dropped off the bus during the reset"));

    printf("device that drops off during every reset but ends up enabled\n");
    sim_init(&s); s.bounce_resets = 100; s.bounce_back_ms = 20; s.bounce_enabled = 1;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 2 * HP_RESET_TRIES); CHECK(s.power_cycles == 1);

    printf("port that only works after a power cycle\n");
    sim_init(&s); s.dead_until_power_cycle = 1;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.power_cycles == 1); CHECK(s.resets == HP_RESET_TRIES + 1);
    CHECK(logged(&s, "power-cycled the port"));
    sim_init(&s); s.dead_until_power_cycle = 1;
    CHECK(run(&s, HP_VERBOSE, &ms) == 0);                      // not allowed to power-cycle
    CHECK(s.power_cycles == 0);

    printf("hub refuses the first reset request\n");
    sim_init(&s); s.stall_resets = 1;
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(logged(&s, "refused the reset request (STALL)"));

    printf("dead port: every reset ends disabled\n");
    sim_init(&s); s.fail_resets = 1000;
    sp = run(&s, FULL, &ms);
    CHECK(sp == 0); CHECK(s.resets == 2 * HP_RESET_TRIES); CHECK(ms < 6000);
    CHECK(logged(&s, "did not come up after 8 resets and a power cycle"));
    sim_init(&s); s.fail_resets = 1000;
    sp = run(&s, HP_QUICK, &ms);                               // a retry of a failing port
    CHECK(sp == 0); CHECK(s.resets == 2); CHECK(ms < 1500);
    CHECK(s.nlog == 1);                                        // one summary line, no traces

    printf("dead hub: reset never reported over\n");
    sim_init(&s); s.no_c_reset = 1; s.fail_resets = 1000;
    sp = run(&s, HP_VERBOSE, &ms);
    CHECK(sp == 0); CHECK(ms < 6000);
    CHECK(logged(&s, "hub never reported the reset over"));

    printf("device unplugged during the reset\n");
    sim_init(&s); s.unplug_at_reset = 1;
    sp = run(&s, FULL, &ms);
    CHECK(sp == 0); CHECK(s.resets == 1); CHECK(ms < 1500);
    CHECK(logged(&s, "device gone"));

    printf("connection bouncing for 400 ms after plug-in, then stable\n");
    sim_init(&s); s.flap_until_ms = (int)now_ms(&s) + 400; s.last_flap = now_ms(&s);
    sp = run(&s, FULL, &ms);
    CHECK(sp == HP_SPEED_HS); CHECK(s.resets == 1); CHECK(ms >= 400 + HP_DEBOUNCE_STABLE_MS);

    printf("connection never settles\n");
    sim_init(&s); s.flap_until_ms = (int)now_ms(&s) + 100000; s.last_flap = now_ms(&s);
    sp = run(&s, FULL, &ms);
    CHECK(sp == 0); CHECK(s.resets == 0); CHECK(ms <= HP_DEBOUNCE_LIMIT_MS + 100);
    CHECK(logged(&s, "connection keeps changing"));

    printf("nothing connected\n");
    sim_init(&s); s.connected = 0; s.never_connects = 1;
    sp = run(&s, FULL, &ms);
    CHECK(sp == 0); CHECK(s.resets == 0);
    CHECK(logged(&s, "nothing connected"));

    printf("== %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
