// hub_port.c - bringing up the device on a USB 2.0 hub's downstream port.
//
// The sequence, and why each step waits as long as it does:
//
//   1. Debounce: the connection must read the same, with no connect change,
//      for 100 ms (USB 2.0 7.1.7.3), sampled every 25 ms as Linux does.
//   2. Settle a further 200 ms. RISC OS waits 300 ms between seeing a
//      connection and resetting the port (USB_PORT_POWERUP_DELAY): a laptop
//      shell's hub may still be starting up when it first pulls D+ up.
//   3. SET_FEATURE(PORT_RESET), then wait up to 1 s for the hub to report the
//      reset *over*: the C_PORT_RESET change bit, as NetBSD and RISC OS do.
//      Waiting only for the PORT_RESET status bit to read 0 is not enough: a
//      hub may show neither bit for a while after accepting the request, and
//      the port then still reads disabled. Calling that a failed reset and
//      resetting again shortly after restarts the reset each time, and the
//      port never comes up. That is what the Pi 4's onboard hub did with the
//      CrowView Note's hub plugged in. A hub that never sets C_PORT_RESET but
//      does enable the port is accepted too.
//   4. Clear C_PORT_RESET, give the port up to 250 ms to show ENABLE (and the
//      connection, which some chips re-establish only after the reset), and
//      the device at least 50 ms of reset recovery (TRSTRCY is 10 ms; RISC OS
//      and Linux allow 50).
//   5. A reset that ends with the port disabled, or with a connect change (the
//      device dropped off the bus during the reset and came back), is repeated
//      after 200 ms, up to 4 times, like Linux's PORT_RESET_TRIES loop.
//   6. If none worked, power-cycle the port once and start again from 1 (Linux
//      does this halfway through its retries). On a hub with ganged power
//      switching, or none, the port stays powered and this does nothing.
//
// The port status is sampled every 10 ms during a reset. The samples that
// differ from the one before are logged as "status/change@ms", so one boot
// log shows how a hub really behaves.

#include "hub_port.h"

// --- log lines (freestanding: no printf) ---------------------------------------
#define LINE_MAX 256
typedef struct { char b[LINE_MAX]; int n; } line;

static void put_s(line *l, const char *s) { while (*s && l->n < LINE_MAX - 1) l->b[l->n++] = *s++; }
static void put_d(line *l, uint32_t v) {
    char d[12]; int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && l->n < LINE_MAX - 1) l->b[l->n++] = d[--k];
}
static void put_x4(line *l, uint32_t v) {
    for (int i = 3; i >= 0 && l->n < LINE_MAX - 1; i--) l->b[l->n++] = "0123456789abcdef"[(v >> (4 * i)) & 15];
}
static void start(const hub_port_io *io, line *l, int port) {
    l->n = 0;
    put_s(l, io->who); put_s(l, " port "); put_d(l, (uint32_t)port); put_s(l, ": ");
}
static void emit(const hub_port_io *io, line *l) { l->b[l->n] = 0; io->log(io->ctx, l->b); l->n = 0; }

// --- the status trace of one reset ------------------------------------------------
#define TRACE_N 8
typedef struct { uint16_t st, ch, ms; } sample;
typedef struct { sample s[TRACE_N]; int n, skipped; } trace;

// Record a sample if it differs from the last one. When full, the last slot
// keeps being overwritten so the trace always ends with the latest state.
static void trace_add(trace *t, uint32_t st, uint32_t ch, uint32_t ms) {
    if (t->n && t->s[t->n - 1].st == st && t->s[t->n - 1].ch == ch) return;
    if (ms > 0xffff) ms = 0xffff;
    if (t->n == TRACE_N) t->skipped = 1;
    else t->n++;
    t->s[t->n - 1].st = (uint16_t)st; t->s[t->n - 1].ch = (uint16_t)ch; t->s[t->n - 1].ms = (uint16_t)ms;
}
static void put_trace(line *l, const trace *t) {
    for (int i = 0; i < t->n; i++) {
        put_s(l, (t->skipped && i == t->n - 1) ? " .. " : " ");
        put_x4(l, t->s[i].st); put_s(l, "/"); put_x4(l, t->s[i].ch);
        put_s(l, "@"); put_d(l, t->s[i].ms);
    }
}

static uint32_t since_ms(const hub_port_io *io, uint32_t t0) { return (io->now_us(io->ctx) - t0) / 1000; }

static int speed_of(uint32_t st) {
    return (st & HP_PS_HIGHSPEED) ? HP_SPEED_HS : (st & HP_PS_LOWSPEED) ? HP_SPEED_LS : HP_SPEED_FS;
}

// --- 1. debounce -------------------------------------------------------------------
// 1 once the port has read connected, with no connect change, for
// HP_DEBOUNCE_STABLE_MS. If that does not happen within limit_ms: 0 if the
// port just reads empty, -1 if the connection kept changing.
static int debounce(const hub_port_io *io, int port, uint32_t limit_ms, uint32_t *pst) {
    uint32_t t0 = io->now_us(io->ctx), st = 0, ch = 0, stable = 0;
    int last = -1, changes = 0;
    for (;;) {
        if (io->status(io->ctx, port, &st, &ch) == 0) {
            int conn = (st & HP_PS_CONNECTION) != 0;
            if (!(ch & HP_PC_CONNECTION) && conn == last) {
                if (conn) stable += HP_DEBOUNCE_STEP_MS;
            } else {
                stable = 0;
                if (last >= 0) changes++;
                last = conn;
            }
            if (ch & HP_PC_CONNECTION) io->feature(io->ctx, port, 0, HP_F_C_CONNECTION);
            if (stable >= HP_DEBOUNCE_STABLE_MS) { *pst = st; return 1; }
        }
        if (since_ms(io, t0) >= limit_ms) { *pst = st; return changes > 1 ? -1 : 0; }
        io->sleep_ms(io->ctx, HP_DEBOUNCE_STEP_MS);
    }
}

// --- 3-4. one reset ------------------------------------------------------------------
enum { R_OK, R_GONE, R_DISABLED, R_BOUNCED, R_TIMEOUT, R_REFUSED };
static const char *const r_name[] = {
    "ok",
    "device gone",
    "reset over but the port is not enabled",
    "device dropped off the bus during the reset",
    "hub never reported the reset over",
    "hub refused the reset request",
};

typedef struct {
    uint32_t st, ch;      // port status at the end
    int flagged;          // the hub set C_PORT_RESET
    int rc;               // R_REFUSED: what the request returned
    trace tr;
} attempt;

static int reset_once(const hub_port_io *io, int port, attempt *a) {
    uint32_t st = 0, ch = 0;
    a->tr.n = 0; a->tr.skipped = 0; a->flagged = 0; a->rc = 0;
    // Clear stale change bits first, so the C_PORT_RESET waited for is this reset's.
    if (io->status(io->ctx, port, &st, &ch) == 0) {
        trace_add(&a->tr, st, ch, 0);
        if (ch & HP_PC_RESET)      io->feature(io->ctx, port, 0, HP_F_C_RESET);
        if (ch & HP_PC_ENABLE)     io->feature(io->ctx, port, 0, HP_F_C_ENABLE);
        if (ch & HP_PC_CONNECTION) io->feature(io->ctx, port, 0, HP_F_C_CONNECTION);
    }
    a->st = st; a->ch = ch;
    int was_enabled = (st & HP_PS_ENABLE) != 0;
    uint32_t t0 = io->now_us(io->ctx);
    int rc = io->feature(io->ctx, port, 1, HP_F_PORT_RESET);
    if (rc < 0) { a->rc = rc; return R_REFUSED; }

    // 3. Wait for the hub to report the reset over.
    int over = 0, saw_reset = 0;
    uint32_t ms = 0;
    do {
        io->sleep_ms(io->ctx, HP_RESET_POLL_MS);
        ms = since_ms(io, t0);
        if (io->status(io->ctx, port, &st, &ch) < 0) continue;
        trace_add(&a->tr, st, ch, ms);
        if ((st & HP_PS_RESET) || !(st & HP_PS_ENABLE)) saw_reset = 1;
        if (ch & HP_PC_RESET) { over = 1; a->flagged = 1; }
        // Not flagged, but plainly over: the port is enabled, and either it
        // was not before or the reset was seen happening.
        else if (!(st & HP_PS_RESET) && (st & HP_PS_ENABLE) && (st & HP_PS_CONNECTION) &&
                 (saw_reset || !was_enabled) && ms >= 2 * HP_RESET_POLL_MS) over = 1;
        // The device dropped off the bus and the hub abandoned the reset: no
        // C_PORT_RESET will come. Go on (to R_BOUNCED or R_GONE) at once.
        else if ((ch & HP_PC_CONNECTION) && !(st & HP_PS_RESET) && ms >= 2 * HP_RESET_POLL_MS) over = 1;
    } while (!over && ms < HP_RESET_TIMEOUT_MS);
    a->st = st; a->ch = ch;
    if (!over) return (st & HP_PS_CONNECTION) ? R_TIMEOUT : R_GONE;

    // 4. Give the port time to show ENABLE and the connection; reset recovery.
    if (ch & HP_PC_RESET) io->feature(io->ctx, port, 0, HP_F_C_RESET);
    uint32_t t1 = io->now_us(io->ctx);
    while (!((st & HP_PS_CONNECTION) && (st & HP_PS_ENABLE)) && since_ms(io, t1) < HP_ENABLE_WAIT_MS) {
        io->sleep_ms(io->ctx, HP_RESET_POLL_MS);
        if (io->status(io->ctx, port, &st, &ch) == 0) trace_add(&a->tr, st, ch, since_ms(io, t0));
    }
    uint32_t rec = since_ms(io, t1);
    if (rec < HP_RECOVERY_MS) io->sleep_ms(io->ctx, HP_RECOVERY_MS - rec);
    if (io->status(io->ctx, port, &st, &ch) == 0) trace_add(&a->tr, st, ch, since_ms(io, t0));
    a->st = st; a->ch = ch;
    if (!(st & HP_PS_CONNECTION)) return R_GONE;
    if (ch & HP_PC_CONNECTION) { io->feature(io->ctx, port, 0, HP_F_C_CONNECTION); return R_BOUNCED; }
    if (ch & HP_PC_ENABLE) io->feature(io->ctx, port, 0, HP_F_C_ENABLE);
    return (st & HP_PS_ENABLE) ? R_OK : R_DISABLED;
}

// --- 6. power cycle ----------------------------------------------------------------
static void power_cycle(const hub_port_io *io, int port, int pgood_ms) {
    int off = io->feature(io->ctx, port, 0, HP_F_PORT_POWER);
    io->sleep_ms(io->ctx, HP_POWER_OFF_MS);
    int on = io->feature(io->ctx, port, 1, HP_F_PORT_POWER);
    io->sleep_ms(io->ctx, (uint32_t)(pgood_ms > 100 ? pgood_ms : 100) + 20);
    line l;
    start(io, &l, port);
    put_s(&l, "power-cycled the port");
    if (off < 0 || on < 0) put_s(&l, " (the hub refused a power request)");
    emit(io, &l);
}

// --- the whole bring-up -----------------------------------------------------------
int hub_port_up(const hub_port_io *io, int port, int pgood_ms, int flags) {
    line l;
    int rounds = (flags & HP_POWER_CYCLE) ? 2 : 1;
    int tries = (flags & HP_QUICK) ? 2 : HP_RESET_TRIES;
    int resets = 0, last = R_GONE;
    uint32_t last_st = 0, last_ch = 0;
    for (int round = 0; round < rounds; round++) {
        if (round) power_cycle(io, port, pgood_ms);
        uint32_t st = 0;
        // 1-2. A stable connection, then time to power up. After a power
        // cycle the device has to connect again first: allow it longer.
        int db = debounce(io, port, HP_DEBOUNCE_LIMIT_MS + (round ? 1000u : 0u), &st);
        if (db != 1) {
            start(io, &l, port);
            put_s(&l, db < 0 ? "connection keeps changing" : "nothing connected");
            if (round) put_s(&l, " after the power cycle");
            put_s(&l, ", status "); put_x4(&l, st);
            emit(io, &l);
            return 0;
        }
        io->sleep_ms(io->ctx, HP_SETTLE_MS);

        // 3-5. Reset until the port is enabled.
        for (int a = 1; a <= tries; a++) {
            attempt at;
            int r = reset_once(io, port, &at);
            resets++;
            // Last chance: a device that drops off during every reset but ends
            // up on an enabled port is tried rather than given up on.
            if (r == R_BOUNCED && round == rounds - 1 && a == tries && (at.st & HP_PS_ENABLE)) r = R_OK;
            if (r == R_OK) {
                int s = speed_of(at.st);
                start(io, &l, port);
                put_s(&l, s == HP_SPEED_HS ? "HS" : s == HP_SPEED_LS ? "LS" : "FS");
                put_s(&l, " device, port enabled");
                if (resets > 1) { put_s(&l, " at reset "); put_d(&l, (uint32_t)resets); }
                if (!at.flagged) put_s(&l, " (hub set no reset-change bit)");
                put_s(&l, ":"); put_trace(&l, &at.tr);
                emit(io, &l);
                return s;
            }
            if ((flags & HP_VERBOSE) || r == R_GONE) {
                start(io, &l, port);
                put_s(&l, "reset "); put_d(&l, (uint32_t)resets); put_s(&l, ": "); put_s(&l, r_name[r]);
                if (r == R_REFUSED) put_s(&l, at.rc == -2 ? " (STALL)" : " (request failed)");
                else { put_s(&l, ":"); put_trace(&l, &at.tr); }
                emit(io, &l);
            }
            last = r; last_st = at.st; last_ch = at.ch;
            if (r == R_GONE) return 0;
            if (a < tries || round < rounds - 1)
                io->sleep_ms(io->ctx, r == R_REFUSED ? 100 : HP_RETRY_MS);
        }
    }
    start(io, &l, port);
    put_s(&l, "device did not come up after "); put_d(&l, (uint32_t)resets); put_s(&l, " resets");
    if (rounds > 1) put_s(&l, " and a power cycle");
    put_s(&l, "; last: "); put_s(&l, r_name[last]);
    put_s(&l, ", status "); put_x4(&l, last_st); put_s(&l, "/"); put_x4(&l, last_ch);
    emit(io, &l);
    return 0;
}
