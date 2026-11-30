#include "xhci.h"
#include "usb_hid.h"
#include "hid_parse.h"
#include "hub_port.h"
#include "uart.h"
#include "mmu.h"

// ---------------------------------------------------------------------------
// xHCI host driver for the VL805 behind the Pi 4's USB-A ports.
//
// Brings the controller up and enumerates every device into a device table -
// through hubs at any depth: the USB-A ports themselves sit behind an onboard
// hub, and a laptop shell like the CrowView adds its own hub (or two) with the
// keyboard and touchpad behind it. On top of the table it drives:
//   - HID keyboards and pointers: boot protocol where the device offers it,
//     otherwise the report protocol, decoded through the device's report
//     descriptor (hid_parse.c) - touchpads, tablets, N-key-rollover keyboards;
//   - a generic control + bulk transport for the mass-storage layer (msc.c).
// xhci_rescan() polls the ports of every hub, so devices can come and go at
// any depth (hot-plug). Bringing up a hub port (debounce, reset, retries) is
// hub_port.c's job.
//
// All controller-visible structures (rings, contexts, buffers) live in a
// dedicated arena that is marked non-cacheable, so the device sees CPU writes
// without cache maintenance. Everything is UART-logged: this only runs on real
// hardware - and in the QEMU harness (drivers/test/xhci), which runs it on
// QEMU's generic xHCI controller.
// ---------------------------------------------------------------------------

// --- register access --------------------------------------------------------
static uintptr_t cap_base;       // capability registers
static uintptr_t op_base;        // operational registers
static uintptr_t rt_base;        // runtime registers
static uintptr_t db_base;        // doorbell array

#define RD32(a)     (*(volatile uint32_t *)(a))
#define WR32(a, v)  (*(volatile uint32_t *)(a) = (v))

// Capability registers
#define CAP_CAPLENGTH   0x00
#define CAP_HCSPARAMS1  0x04
#define CAP_HCSPARAMS2  0x08
#define CAP_HCCPARAMS1  0x10
#define CAP_DBOFF       0x14
#define CAP_RTSOFF      0x18

// Operational registers (relative to op_base)
#define OP_USBCMD       0x00
#define OP_USBSTS       0x04
#define OP_PAGESIZE     0x08
#define OP_CRCR         0x18
#define OP_DCBAAP       0x30
#define OP_CONFIG       0x38
#define OP_PORTSC(p)    (0x400 + ((p) - 1) * 0x10)

#define USBCMD_RS       (1u << 0)
#define USBCMD_HCRST    (1u << 1)
#define USBCMD_INTE     (1u << 2)    // interrupter enable
#define USBSTS_HCH      (1u << 0)
#define USBSTS_CNR      (1u << 11)

#define PORTSC_CCS      (1u << 0)    // current connect status
#define PORTSC_PED      (1u << 1)    // port enabled
#define PORTSC_PR       (1u << 4)    // port reset
#define PORTSC_PRC      (1u << 21)   // port reset change
#define PORTSC_CSC      (1u << 17)   // connect status change

// Runtime interrupter 0 registers (relative to rt_base)
#define IR0_IMAN        0x20
#define IR0_IMOD        0x24
#define IR0_ERSTSZ      0x28
#define IR0_ERSTBA      0x30
#define IR0_ERDP        0x38

// TRB types
#define TRB_NORMAL           1
#define TRB_SETUP            2
#define TRB_DATA             3
#define TRB_STATUS           4
#define TRB_LINK             6
#define TRB_ENABLE_SLOT      9
#define TRB_DISABLE_SLOT     10
#define TRB_ADDRESS_DEVICE   11
#define TRB_CONFIGURE_EP     12
#define TRB_EVALUATE_CONTEXT 13
#define TRB_RESET_ENDPOINT   14
#define TRB_STOP_ENDPOINT    15
#define TRB_SET_TR_DEQUEUE   16
#define TRB_TRANSFER_EVENT   32
#define TRB_CMD_COMPLETION   33
#define TRB_PORT_STATUS      34

#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3f)
#define TRB_CYCLE       (1u << 0)
#define TRB_IOC         (1u << 5)    // interrupt on completion
#define TRB_IDT         (1u << 6)    // immediate data
#define COMP_CODE(s)    (((s) >> 24) & 0xff)

// Completion codes
#define CC_SUCCESS      1
#define CC_BABBLE       3
#define CC_TRANSACTION  4
#define CC_STALL        6
#define CC_SHORT        13
#define CC_STOPPED      26
#define CC_STOPPED_LEN  27
#define CC_SPLIT        36

// What a completion code means, for the log.
static const char *cc_name(int cc) {
    switch (cc) {
    case CC_BABBLE:      return "babble";
    case CC_TRANSACTION: return "transaction error";
    case CC_STALL:       return "stall";
    case 21:             return "event ring full";
    case 23:             return "missed service";
    case CC_SPLIT:       return "split transaction error";
    default:             return "error";
    }
}

typedef struct __attribute__((packed)) {
    uint32_t lo, hi, status, control;
} trb_t;

#define RING_TRBS  16                // command + transfer rings (the last TRB is the link)
#define EV_TRBS    128               // event ring: room for every endpoint's outstanding TRBs

// --- non-cacheable DMA arena ------------------------------------------------
// CRITICAL: mmu_set_noncached() marks whole 2 MiB MMU blocks non-cacheable, so
// the arena MUST occupy its OWN 2 MiB block. If it shared a block with the
// stack / kernel / globals (as a normal BSS array in the low 2 MiB would),
// marking it non-cacheable would make those stale too - corrupting the stack
// (PC alignment fault) and globals like cap_base (garbage MMIO reads). So the
// arena is exactly 2 MiB and 2 MiB-aligned: it fills one block and nothing else
// shares it.
#define ARENA_SIZE (2 * 1024 * 1024)
static uint8_t arena[ARENA_SIZE] __attribute__((aligned(ARENA_SIZE)));
static uint32_t arena_off;

static void *dma_alloc(uint32_t size, uint32_t align) {
    arena_off = (arena_off + align - 1) & ~(align - 1);
    if (arena_off + size > ARENA_SIZE) {       // never write past the arena block
        uart_puts("[XHCI] arena exhausted\n");
        return &arena[0];                       // degrade safely rather than smash memory
    }
    void *p = &arena[arena_off];
    arena_off += size;
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; i < size; i++) b[i] = 0;
    return p;
}

static void zero(void *p, int n) { uint8_t *b = (uint8_t *)p; while (n-- > 0) *b++ = 0; }

// --- clock ------------------------------------------------------------------
// Microsecond clock: the Pi's free-running system timer. The QEMU test harness
// (drivers/test/xhci) overrides it, since its machine has no such timer.
#ifndef XHCI_NOW_US
#define XHCI_NOW_US() (*(volatile uint32_t *)0xFE003004UL)
#endif
static inline uint32_t now_us(void) { return XHCI_NOW_US(); }

static void usleep(uint32_t us) {
    uint32_t t = now_us();
    while (now_us() - t < us) { }
}

static uint64_t pa(const void *p) { return (uint64_t)(uintptr_t)p; }

// Full system barrier: ensure prior memory writes (TRBs, contexts in the
// non-cached arena) are globally visible before the following access.
static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }

// --- log lines --------------------------------------------------------------
typedef struct { char b[160]; int n; } lbuf;
static void lb_s(lbuf *l, const char *s) { while (*s && l->n < 156) l->b[l->n++] = *s++; }
static void lb_d(lbuf *l, uint32_t v) {
    char d[12]; int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && l->n < 156) l->b[l->n++] = d[--k];
}
static void lb_x(lbuf *l, uint32_t v, int digits) {
    for (int i = digits - 1; i >= 0 && l->n < 156; i--) l->b[l->n++] = "0123456789abcdef"[(v >> (4 * i)) & 15];
}
static void lb_end(lbuf *l) { l->b[l->n++] = '\n'; l->b[l->n] = 0; uart_puts(l->b); l->n = 0; }

// Diagnostics worth persisting to the boot log were written (see xhci_take_log_news).
static int      g_log_news;
static uint32_t g_log_t;
static void log_news(void) { g_log_news = 1; g_log_t = now_us(); }

// --- driver state -------------------------------------------------------------
static uint64_t *dcbaa;
static trb_t    *cmd_ring;
static uint32_t  cmd_enq, cmd_cycle;
static trb_t    *event_ring;
static uint32_t  event_deq, event_cycle;
static int       ctx_size;       // 32 or 64
static int       g_up;           // controller running
static int       g_booted;       // boot enumeration done: new HID endpoints are armed at once

// Ring a doorbell (slot 0 = command ring; slot N = device slot, target = DCI).
// The DSB is essential: the TRB we just wrote lives in non-cached memory and the
// doorbell is a Device write; without the barrier the doorbell can reach the
// controller before the TRB lands, so it reads a stale/zero TRB (e.g. a null
// input-context pointer) and the command never completes.
static void ring_db(int slot, uint32_t target) {
    dsb();
    WR32(db_base + slot * 4, target);
}

// Take the next event TRB if there is one (never waits). Advances the dequeue
// pointer and updates ERDP.
static int poll_event(trb_t *out) {
    trb_t *e = &event_ring[event_deq];
    if ((e->control & TRB_CYCLE) != event_cycle) return 0;
    out->lo = e->lo; out->hi = e->hi;
    out->status = e->status; out->control = e->control;
    if (++event_deq >= EV_TRBS) { event_deq = 0; event_cycle ^= TRB_CYCLE; }
    uint64_t erdp = pa(&event_ring[event_deq]) | (1u << 3);  // EHB clear
    WR32(rt_base + IR0_ERDP, (uint32_t)erdp);
    WR32(rt_base + IR0_ERDP + 4, (uint32_t)(erdp >> 32));
    return 1;
}

// Wait up to timeout_ms for the next event TRB; 0 on timeout.
static int next_event(trb_t *out, int timeout_ms) {
    for (int i = 0; i < timeout_ms * 10; i++) {
        if (poll_event(out)) return 1;
        usleep(100);
    }
    return poll_event(out);
}

// Enqueue a TRB on a transfer/command ring (with link-TRB wrap at the end).
static void ring_push(trb_t *ring, uint32_t *enq, uint32_t *cyc,
                      uint64_t param, uint32_t status, uint32_t control) {
    trb_t *t = &ring[*enq];
    t->lo = (uint32_t)param;
    t->hi = (uint32_t)(param >> 32);
    t->status = status;
    t->control = control | *cyc;
    if (++(*enq) >= RING_TRBS - 1) {
        // Link TRB back to start, toggling the cycle.
        trb_t *l = &ring[RING_TRBS - 1];
        l->lo = (uint32_t)pa(ring);
        l->hi = (uint32_t)(pa(ring) >> 32);
        l->status = 0;
        l->control = TRB_TYPE(TRB_LINK) | (1u << 1) /*TC*/ | *cyc;
        *enq = 0;
        *cyc ^= TRB_CYCLE;
    }
}

// A transfer event that is not the one being waited for: HID reports land
// whenever a key is pressed, including while we wait for a command or a
// control/bulk transfer. Routed to the HID endpoint it belongs to (below).
static void xfer_event(const trb_t *ev);

// Issue a command TRB and wait for its completion event. Returns the slot id
// from the completion; <0 on error.
static int run_command(uint64_t param, uint32_t control) {
    // Remember the address of the command TRB we are about to enqueue. The
    // Command Completion Event echoes this pointer, so we can match the
    // completion to OUR command and ignore completions that belong to an
    // earlier, slow-to-finish command (otherwise the event pipeline shifts by
    // one and every later wait reads the wrong event).
    uint64_t my_trb = pa(&cmd_ring[cmd_enq]);
    ring_push(cmd_ring, &cmd_enq, &cmd_cycle, param, 0, control);
    ring_db(0, 0);
    uint32_t t0 = now_us();
    trb_t ev;
    // Poll in short slices, re-ringing the command doorbell between them. After
    // the command ring goes idle (following the previous command), a single
    // doorbell can be missed by the controller; periodically re-ringing nudges a
    // stalled command ring without re-executing already-finished commands.
    for (int tries = 0; tries < 60; tries++) {     // ~3 s total
        if (!next_event(&ev, 50)) {
            ring_db(0, 0);                          // nudge a possibly-stalled ring
            continue;
        }
        if (TRB_GET_TYPE(ev.control) == TRB_CMD_COMPLETION) {
            uint64_t ev_trb = (uint64_t)ev.lo | ((uint64_t)ev.hi << 32);
            if (ev_trb != my_trb) {            // completion for a previous command
                uart_hex("[XHCI] stale cmd comp ", (uint32_t)ev_trb);
                continue;
            }
            uint32_t dt = now_us() - t0;
            if (dt > 20000) uart_dec("[XHCI] slow command, us ", dt);
            int cc = COMP_CODE(ev.status);
            if (cc != CC_SUCCESS) {
                lbuf l = { .n = 0 };
                lb_s(&l, "[XHCI] command "); lb_d(&l, TRB_GET_TYPE(control));
                lb_s(&l, " failed, code "); lb_d(&l, (uint32_t)cc);
                lb_end(&l);
                return -1;
            }
            return (ev.control >> 24) & 0xff;     // slot id
        }
        if (TRB_GET_TYPE(ev.control) == TRB_TRANSFER_EVENT) xfer_event(&ev);
    }
    uart_puts("[XHCI] cmd timeout\n");
    uart_hex("[XHCI]   USBSTS: ", RD32(op_base + OP_USBSTS));
    uart_hex("[XHCI]   CRCR lo: ", RD32(op_base + OP_CRCR));
    return -1;
}

// Get a halted or stuck endpoint going again: Reset Endpoint (Halted ->
// Stopped) - or Stop Endpoint if a transfer is merely stuck - then move the
// ring's dequeue pointer to where we enqueue next, dropping whatever failed.
static void ep_recover(int slot, int dci, trb_t *ring, uint32_t enq, uint32_t cyc, int halted) {
    if (!halted &&
        run_command(0, TRB_TYPE(TRB_STOP_ENDPOINT) | ((uint32_t)dci << 16) | ((uint32_t)slot << 24)) < 0)
        halted = 1;                              // Stop refused: it is halted after all
    if (halted)
        run_command(0, TRB_TYPE(TRB_RESET_ENDPOINT) | ((uint32_t)dci << 16) | ((uint32_t)slot << 24));
    run_command(pa(&ring[enq]) | (cyc & 1),
                TRB_TYPE(TRB_SET_TR_DEQUEUE) | ((uint32_t)dci << 16) | ((uint32_t)slot << 24));
}

// Slot/endpoint context field helpers (32 dwords each, ctx_size bytes apart).
static uint32_t *slot_ctx(uint8_t *ctx)        { return (uint32_t *)ctx; }
static uint32_t *ep_ctx(uint8_t *ctx, int dci) { return (uint32_t *)(ctx + dci * ctx_size); }

// --- controller bring-up ----------------------------------------------------
static int xhci_start(void) {
    uint32_t cap0 = RD32(cap_base + CAP_CAPLENGTH);
    uint8_t  caplen  = cap0 & 0xff;
    uint16_t hciver  = (cap0 >> 16) & 0xffff;
    uart_hex("[XHCI] cap0 raw: ", cap0);
    uart_hex("[XHCI] HCIVERSION: ", hciver);
    // Sanity: a working xHCI has CAPLENGTH ~0x20-0x40 and HCIVERSION 0x0100/0x0110.
    // If these are wild, the MMIO window isn't reaching the controller - bail
    // gracefully rather than computing a misaligned op_base and data-aborting.
    if (caplen < 0x20 || caplen > 0x40 || (hciver != 0x0100 && hciver != 0x0110)) {
        uart_puts("[XHCI] MMIO not responding (bad CAPLENGTH/HCIVERSION)\n");
        return -1;
    }
    op_base = cap_base + caplen;
    rt_base = cap_base + (RD32(cap_base + CAP_RTSOFF) & ~0x1fu);
    db_base = cap_base + (RD32(cap_base + CAP_DBOFF) & ~0x3u);

    uint32_t hcc = RD32(cap_base + CAP_HCCPARAMS1);
    ctx_size = (hcc & (1u << 2)) ? 64 : 32;
    uint32_t hcs1 = RD32(cap_base + CAP_HCSPARAMS1);
    int maxslots = hcs1 & 0xff;
    int maxports = (hcs1 >> 24) & 0xff;
    uart_dec("[XHCI] max slots: ", maxslots);
    uart_dec("[XHCI] max ports: ", maxports);

    uart_hex("[XHCI] USBSTS pre : ", RD32(op_base + OP_USBSTS));

    // CRITICAL: the VL805 sets CNR (Controller Not Ready) while its firmware
    // (re)loads after the reset-notify. The xHCI spec forbids writing ANY
    // register except USBSTS while CNR=1; writing USBCMD too early wedges the
    // controller (HSE set, HCRST never clears). So wait for CNR to clear FIRST.
    int i;
    for (i = 0; i < 8000 && (RD32(op_base + OP_USBSTS) & USBSTS_CNR); i++) usleep(1000);
    uart_dec("[XHCI] initial CNR clear after ms ", i);
    if (RD32(op_base + OP_USBSTS) & USBSTS_CNR) {
        uart_puts("[XHCI] controller never became ready (VL805 firmware?)\n");
        return -1;
    }

    // Now it is safe to halt: clear Run/Stop, wait for HCHalted.
    uint32_t cmd = RD32(op_base + OP_USBCMD);
    WR32(op_base + OP_USBCMD, cmd & ~USBCMD_RS);
    for (i = 0; i < 200 && !(RD32(op_base + OP_USBSTS) & USBSTS_HCH); i++) usleep(1000);
    uart_hex("[XHCI] USBSTS halt: ", RD32(op_base + OP_USBSTS));

    // Reset: set HCRST and wait for it to self-clear, then for CNR to clear again.
    WR32(op_base + OP_USBCMD, USBCMD_HCRST);
    for (i = 0; i < 1000 && (RD32(op_base + OP_USBCMD) & USBCMD_HCRST); i++) usleep(1000);
    uart_dec("[XHCI] HCRST cleared after ms ", i);
    for (i = 0; i < 2000 && (RD32(op_base + OP_USBSTS) & USBSTS_CNR); i++) usleep(1000);
    uart_dec("[XHCI] CNR cleared after ms ", i);
    uart_hex("[XHCI] USBSTS post: ", RD32(op_base + OP_USBSTS));
    if (RD32(op_base + OP_USBSTS) & USBSTS_CNR) { uart_puts("[XHCI] controller not ready\n"); return -1; }

    // DCBAA, command ring, event ring, scratchpad.
    dcbaa = dma_alloc((maxslots + 1) * 8, 64);
    cmd_ring = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
    event_ring = dma_alloc(EV_TRBS * sizeof(trb_t), 64);
    cmd_enq = 0; cmd_cycle = TRB_CYCLE;
    event_deq = 0; event_cycle = TRB_CYCLE;

    // Scratchpad buffers if the controller wants them.
    uint32_t hcs2 = RD32(cap_base + CAP_HCSPARAMS2);
    int spb = ((hcs2 >> 27) & 0x1f) | (((hcs2 >> 21) & 0x1f) << 5);
    if (spb > 64) spb = 64;                 // sanity clamp (real controllers use few)
    if (spb) {
        uint64_t *spa = dma_alloc(spb * 8, 64);
        for (int i = 0; i < spb; i++) spa[i] = pa(dma_alloc(4096, 4096));
        dcbaa[0] = pa(spa);
    }
    uart_dec("[XHCI] scratchpad bufs: ", spb);

    WR32(op_base + OP_DCBAAP, (uint32_t)pa(dcbaa));
    WR32(op_base + OP_DCBAAP + 4, (uint32_t)(pa(dcbaa) >> 32));
    WR32(op_base + OP_CONFIG, maxslots);

    uint64_t crcr = pa(cmd_ring) | TRB_CYCLE;   // RCS=1
    WR32(op_base + OP_CRCR, (uint32_t)crcr);
    WR32(op_base + OP_CRCR + 4, (uint32_t)(crcr >> 32));

    // Event ring segment table (one segment).
    uint32_t *erst = dma_alloc(16, 64);
    erst[0] = (uint32_t)pa(event_ring);
    erst[1] = (uint32_t)(pa(event_ring) >> 32);
    erst[2] = EV_TRBS;       // segment size
    erst[3] = 0;
    WR32(rt_base + IR0_ERSTSZ, 1);
    uint64_t erdp = pa(event_ring);
    WR32(rt_base + IR0_ERDP, (uint32_t)erdp);
    WR32(rt_base + IR0_ERDP + 4, (uint32_t)(erdp >> 32));
    uint64_t erstba = pa(erst);
    WR32(rt_base + IR0_ERSTBA, (uint32_t)erstba);
    WR32(rt_base + IR0_ERSTBA + 4, (uint32_t)(erstba >> 32));

    // Interrupter 0: no moderation (IMOD=0 -> post events immediately) and
    // enable it (IMAN.IE=1, write 1 to IP to clear). We poll the event ring, but
    // the VL805 appears to defer posting completion events for ~1 s unless the
    // interrupter is enabled and moderation is disabled.
    WR32(rt_base + IR0_IMOD, 0);
    WR32(rt_base + IR0_IMAN, 0x3);

    // Run (Run/Stop + Interrupter Enable).
    WR32(op_base + OP_USBCMD, USBCMD_RS | USBCMD_INTE);
    for (int i = 0; i < 100 && (RD32(op_base + OP_USBSTS) & USBSTS_HCH); i++) usleep(1000);
    uart_puts("[XHCI] controller running\n");
    return maxports;
}

// PORTSC has dangerous bits when writing: PED (bit 1) is write-1-to-DISABLE, and
// the change bits [23:17] are write-1-to-clear. So when we write to set PR we
// must mask both off, or we accidentally disable the port / clear changes.
#define PORTSC_PP        (1u << 9)        // port power
#define PORTSC_CHANGES   (0x7fu << 17)    // CSC,PEC,WRC,OCC,PRC,PLC,CEC
#define PORTSC_PRESERVE  (~(PORTSC_PED | PORTSC_CHANGES))

// Reset a root port and return 1 if a device is present and enabled. force:
// reset even an enabled port (recovering the device on it).
static int port_reset(int port, int force) {
    uint32_t sc = RD32(op_base + OP_PORTSC(port));
    if (!(sc & PORTSC_CCS)) return 0;               // nothing connected

    // Ensure the port is powered.
    if (!(sc & PORTSC_PP)) {
        WR32(op_base + OP_PORTSC(port), (sc & PORTSC_PRESERVE) | PORTSC_PP);
        usleep(20000);
        sc = RD32(op_base + OP_PORTSC(port));
    }

    // A SuperSpeed (USB3) port enables itself in hardware on connect - it is
    // already in the Enabled state, no PR needed (and PR would be wrong).
    if ((sc & PORTSC_PED) && !force) {
        uart_puts("[XHCI] port already enabled (SuperSpeed)\n");
        return 1;
    }

    // USB2 port: issue a port reset (PR) and wait for the reset-change (PRC).
    WR32(op_base + OP_PORTSC(port), (sc & PORTSC_PRESERVE) | PORTSC_PR);
    int i;
    for (i = 0; i < 500; i++) {
        sc = RD32(op_base + OP_PORTSC(port));
        if (sc & PORTSC_PRC) break;
        usleep(1000);
    }

    // Acknowledge the reset + connect changes (write 1 to clear them only).
    WR32(op_base + OP_PORTSC(port),
         (sc & PORTSC_PRESERVE) | PORTSC_PRC | PORTSC_CSC);
    usleep(20000);
    sc = RD32(op_base + OP_PORTSC(port));
    uart_hex("[XHCI] PORTSC after reset: ", sc);
    return (sc & PORTSC_PED) ? 1 : 0;
}

// ===========================================================================
// Device table. Every enumerated device - hubs included - has an entry with its
// place in the tree and its private pipes. An entry's controller structures
// (contexts, EP0 ring) are allocated once and reused when a device that was
// unplugged is replaced, so hot-plug does not eat the bump-only arena.
// ===========================================================================
#define XHCI_MAX_DEV 16

typedef struct {
    trb_t   *ep0_ring; uint32_t ep0_enq, ep0_cyc;
    uint8_t *input_ctx, *dev_ctx;
    trb_t   *in_ring;  uint32_t in_enq,  in_cyc;  int in_dci;     // mass-storage bulk pipes
    trb_t   *out_ring; uint32_t out_enq, out_cyc; int out_dci;
    int      max_dci;       // highest endpoint context in use (Configure Endpoint)
    int      ttt;           // hub: TT think time
    int      cfg_value;     // bConfigurationValue
    int      tt_hs;         // hub: high speed, i.e. it has the TT for FS/LS children
    int      dev_proto;     // bDeviceProtocol (hub: 1 single TT, 2 multiple TTs)
    int      pgood;         // hub: power-on to power-good, ms
    uint8_t  pfail[16];     // hub: failed bring-ups of the device on each port ...
    uint32_t pnext[16];     // ... and when to try it again (now_us)
    uint8_t  restarts[16];  // hub: recoveries of the device on each port ...
    uint32_t restart_t[16]; // ... counted since this time
    // Hub: its status-change endpoint (interrupt IN). The hub answers it when a
    // port changes, with a bitmap (bit N = port N, bit 0 = the hub itself).
    trb_t   *st_ring; uint32_t st_enq, st_cyc;
    uint8_t *st_buf;
    int      st_dci, st_len; // 0 = none: the hub's ports are polled instead
    uint32_t st_bits;       // ports reported changed, not yet looked at
    int      st_cc;         // the endpoint stopped with this completion code
    int      unanswered;    // rescans in a row in which the hub did not answer
    const char *recover;    // why it must be reset and enumerated again (0 = no need)
    int      mtt;           // hub: its multiple transaction translators are in use
    uint32_t up_t;          // when it was enumerated (now_us)
    uint32_t polled_t;      // hub without a status endpoint: when its ports were last read
} dev_priv;

// Multi-TT hubs (a TT per port) are run in multi-TT mode, as Linux, Windows and
// macOS do - unless a device behind one fails to come up in it (then a single
// TT is used from then on).
static int g_tt_multi = 1;
static const char WHY_TT_SWITCH[] = "is enumerated again to use a single TT";

static xhci_dev g_devs[XHCI_MAX_DEV];
static dev_priv g_priv[XHCI_MAX_DEV];
static int      g_dev_n;

static const char *speed_name(int s) {
    return s == 1 ? "FS" : s == 2 ? "LS" : s == 3 ? "HS" : s == 4 ? "SS" : "?";
}

// "1.3.2": the root port, then the port on each hub down to the device.
static void lb_path(lbuf *l, int di) {
    const xhci_dev *d = &g_devs[di];
    lb_d(l, (uint32_t)d->root_port);
    for (int k = 0; k < d->depth; k++) { lb_s(l, "."); lb_d(l, (d->route >> (4 * k)) & 0xF); }
}

static int dev_by_slot(int slot) {
    for (int i = 0; i < g_dev_n; i++) if (g_devs[i].valid && g_devs[i].slot == slot) return i;
    return -1;
}

// A free table entry, its pipes allocated (or reused) and cleared.
static int dev_new(void) {
    int i = -1;
    for (int k = 0; k < g_dev_n; k++) if (!g_devs[k].valid) { i = k; break; }
    if (i < 0) {
        if (g_dev_n >= XHCI_MAX_DEV) { uart_puts("[USB] device table full\n"); return -1; }
        i = g_dev_n++;
    }
    dev_priv *p = &g_priv[i];
    if (!p->dev_ctx) {
        p->dev_ctx   = dma_alloc(32 * ctx_size, 64);
        p->input_ctx = dma_alloc(33 * ctx_size, 64);
        p->ep0_ring  = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
    }
    zero(p->dev_ctx, 32 * ctx_size);
    zero(p->input_ctx, 33 * ctx_size);
    zero(p->ep0_ring, RING_TRBS * sizeof(trb_t));
    p->ep0_enq = 0; p->ep0_cyc = TRB_CYCLE;
    p->in_ring = p->out_ring = 0; p->in_dci = p->out_dci = 0;
    p->max_dci = 1; p->ttt = 0; p->cfg_value = 1; p->tt_hs = 0;
    p->dev_proto = 0; p->pgood = 100;
    zero(p->pfail, sizeof p->pfail); zero(p->pnext, sizeof p->pnext);
    zero(p->restarts, sizeof p->restarts); zero(p->restart_t, sizeof p->restart_t);
    p->st_dci = 0; p->st_len = 0; p->st_bits = 0; p->st_cc = 0;   // st_ring/st_buf are kept
    p->unanswered = 0; p->recover = 0; p->mtt = 0; p->up_t = 0; p->polled_t = 0;
    zero(&g_devs[i], sizeof g_devs[i]);
    g_devs[i].parent = -1;
    return i;
}

// The slot context for device di, as every Configure Endpoint needs it in full.
static void fill_slot_ctx(int di, uint32_t *slot, int ctx_entries) {
    const xhci_dev *d = &g_devs[di];
    zero(slot, 32);
    slot[0] = ((uint32_t)ctx_entries << 27) | ((uint32_t)d->speed << 20) | (d->route & 0xfffff);
    slot[1] = ((uint32_t)d->root_port << 16);
    if (d->tt_slot) {
        slot[2] = (d->tt_slot & 0xff) | ((uint32_t)(d->tt_port & 0xff) << 8);
        int tt = dev_by_slot(d->tt_slot);                        // its TT is one of several
        if (tt >= 0 && g_priv[tt].mtt) slot[0] |= 1u << 25;     // MTT
    }
    if (d->is_hub) {
        slot[0] |= 1u << 26;                                     // Hub
        if (g_priv[di].mtt) slot[0] |= 1u << 25;                 // MTT
        slot[1] |= (uint32_t)d->nports << 24;                    // Number of Ports
        slot[2] |= (uint32_t)g_priv[di].ttt << 16;               // TT Think Time
    }
}

// --- control transfers --------------------------------------------------------
// Control transfer on device di's default pipe (EP0). Returns 0 on success, <0
// on error. `buf` (in the arena) holds the data stage. A STALL (an unsupported
// request - perfectly normal) or any other error halts EP0 in the controller,
// and a transfer that never completes blocks it; either way EP0 is recovered
// before returning, so the next request works.
static int ctrl(int di, uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                uint16_t wIndex, uint16_t wLength, void *buf) {
    dev_priv *p = &g_priv[di];
    int slot = g_devs[di].slot;
    uint64_t setup = (uint64_t)bmReqType | ((uint64_t)bReq << 8) |
                     ((uint64_t)wValue << 16) | ((uint64_t)wIndex << 32) |
                     ((uint64_t)wLength << 48);
    int in = (bmReqType & 0x80) != 0;

    // Setup stage (immediate data).
    uint32_t trt = wLength ? (in ? 3 : 2) : 0;       // transfer type
    ring_push(p->ep0_ring, &p->ep0_enq, &p->ep0_cyc, setup, 8,
              TRB_TYPE(TRB_SETUP) | TRB_IDT | (trt << 16));
    // Data stage.
    if (wLength)
        ring_push(p->ep0_ring, &p->ep0_enq, &p->ep0_cyc, pa(buf), wLength,
                  TRB_TYPE(TRB_DATA) | (in ? (1u << 16) : 0));
    // Status stage (opposite direction, IOC).
    ring_push(p->ep0_ring, &p->ep0_enq, &p->ep0_cyc, 0, 0,
              TRB_TYPE(TRB_STATUS) | ((wLength && in) ? 0 : (1u << 16)) | TRB_IOC);

    ring_db(slot, 1);                                 // EP0 = DCI 1
    trb_t ev;
    // Drain until our Transfer Event, re-ringing the doorbell between polls
    // (the same lost-doorbell race as the command ring) and routing other
    // events (HID reports) to their endpoints.
    for (int tries = 0; tries < 60; tries++) {        // ~3 s total
        if (!next_event(&ev, 50)) { ring_db(slot, 1); continue; }
        if (TRB_GET_TYPE(ev.control) != TRB_TRANSFER_EVENT) continue;
        int sid = (ev.control >> 24) & 0xff, eid = (ev.control >> 16) & 0x1f;
        if (sid != slot || eid != 1) { xfer_event(&ev); continue; }
        int cc = COMP_CODE(ev.status);
        if (cc == CC_SUCCESS || cc == CC_SHORT) return 0;
        if (cc != CC_STALL) {                             // a STALL is an answer, not a fault
            lbuf l = { .n = 0 };
            lb_s(&l, "[XHCI] control "); lb_x(&l, bmReqType, 2); lb_s(&l, "/"); lb_x(&l, bReq, 2);
            lb_s(&l, " to "); lb_path(&l, di); lb_s(&l, " failed: "); lb_s(&l, cc_name(cc));
            lb_s(&l, " ("); lb_d(&l, (uint32_t)cc); lb_s(&l, ")");
            lb_end(&l);
        }
        ep_recover(slot, 1, p->ep0_ring, p->ep0_enq, p->ep0_cyc, 1);
        return cc == CC_STALL ? -2 : -1;
    }
    lbuf l = { .n = 0 };
    lb_s(&l, "[XHCI] control "); lb_x(&l, bmReqType, 2); lb_s(&l, "/"); lb_x(&l, bReq, 2);
    lb_s(&l, " to "); lb_path(&l, di); lb_s(&l, " timed out");
    lb_end(&l);
    ep_recover(slot, 1, p->ep0_ring, p->ep0_enq, p->ep0_cyc, 0);
    return -1;
}

// --- addressing ---------------------------------------------------------------
// Enable a slot and Address device di (whose topology fields are filled in).
// Returns the slot id, or 0 on failure.
static int dev_address(int di) {
    xhci_dev *d = &g_devs[di];
    dev_priv *p = &g_priv[di];
    int sid = run_command(0, TRB_TYPE(TRB_ENABLE_SLOT));
    if (sid <= 0) { uart_puts("[XHCI] enable slot failed\n"); return 0; }
    d->slot = sid;
    dcbaa[sid] = pa(p->dev_ctx);

    int mps0 = (d->speed == 4) ? 512 : (d->speed == 3) ? 64 : 8;

    uint32_t *icc = (uint32_t *)p->input_ctx;
    icc[1] = (1u << 0) | (1u << 1);                       // add slot + EP0
    uint32_t *slot = slot_ctx(p->input_ctx + ctx_size);
    fill_slot_ctx(di, slot, 1);
    uint32_t *ep0 = ep_ctx(p->input_ctx + ctx_size, 1);
    ep0[1] = (4u << 3) | ((uint32_t)mps0 << 16) | (3u << 1);
    ep0[4] = 8;                                           // Average TRB Length
    uint64_t trp = pa(p->ep0_ring) | 1;                   // DCS=1
    ep0[2] = (uint32_t)trp;
    ep0[3] = (uint32_t)(trp >> 32);

    // Two-step addressing (BSR=1 first) as before: some devices want the
    // default-address request before SET_ADDRESS.
    if (run_command(pa(p->input_ctx),
                    TRB_TYPE(TRB_ADDRESS_DEVICE) | (1u << 9) | ((uint32_t)sid << 24)) < 0 ||
        run_command(pa(p->input_ctx), TRB_TYPE(TRB_ADDRESS_DEVICE) | ((uint32_t)sid << 24)) < 0) {
        uart_puts("[XHCI] address device failed\n");
        run_command(0, TRB_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)sid << 24));
        dcbaa[sid] = 0;
        return 0;
    }
    return sid;
}

// Update device di's EP0 Max Packet Size (Evaluate Context). A full-speed
// device may use 8/16/32/64; we address it at a provisional 8.
static int evaluate_ep0_mps(int di, int mps) {
    dev_priv *p = &g_priv[di];
    uint32_t *icc = (uint32_t *)p->input_ctx;
    icc[0] = 0;
    icc[1] = (1u << 1);                          // evaluate EP0 (DCI 1) only
    uint32_t *ep0 = ep_ctx(p->input_ctx + ctx_size, 1);
    ep0[1] = (ep0[1] & 0x0000ffffu) | ((uint32_t)mps << 16);   // MPS = bits 31:16
    return run_command(pa(p->input_ctx),
                       TRB_TYPE(TRB_EVALUATE_CONTEXT) | ((uint32_t)g_devs[di].slot << 24));
}

// Read the 18-byte device descriptor safely. A full-speed device may use an EP0
// Max Packet Size larger than the provisional 8 we addressed it with; issuing an
// 18-byte read against MPS 8 makes such a device babble. So fetch the first 8
// bytes (always exactly one short reply), take the real bMaxPacketSize0 from
// byte 7, correct EP0 for FS devices, then read the full descriptor.
static int get_device_descriptor(int di, uint8_t *buf) {
    int speed = g_devs[di].speed;
    if (speed != 1) return ctrl(di, 0x80, 6, (1 << 8), 0, 18, buf);
    int r = ctrl(di, 0x80, 6, (1 << 8), 0, 8, buf);
    if (r < 0) return r;
    if (buf[7] > 8) evaluate_ep0_mps(di, buf[7]);
    return ctrl(di, 0x80, 6, (1 << 8), 0, 18, buf);
}

// Scratch buffers for descriptors (arena), allocated at init.
#define CFG_MAX   1024
#define RDESC_MAX 1024
static uint8_t *g_desc;          // device / hub descriptors, small replies
static uint8_t *g_cfg;           // configuration descriptor
static uint8_t *g_rdesc;         // HID report descriptor

// ===========================================================================
// HID: keyboards and pointers.
// ===========================================================================
#define MAX_HID          8
#define HID_BUFSZ        256             // bytes per transfer buffer (>= any report)
#define HID_TRBS         (RING_TRBS - 1) // usable TRBs per ring; one buffer each
#define HID_LOG_REPORTS  6               // raw pointer reports logged per endpoint
#define HID_MAX_ERRORS   20              // then the endpoint is given up on
#ifndef XHCI_LOG_KBD_REPORTS
#define XHCI_LOG_KBD_REPORTS 0           // log keyboard reports too (they are what is typed)
#endif

enum { HM_NONE, HM_BOOT_KBD, HM_BOOT_MOUSE, HM_REPORT };

typedef struct {
    int        used, mode;
    int        dev, slot, dci, iface, ep_addr;
    int        is_kbd, is_ptr;
    hid_layout lay;                     // report protocol layout (HM_REPORT)
    trb_t     *ring; uint32_t enq, cyc;
    uint8_t   *bufs;                    // HID_TRBS x HID_BUFSZ: one per ring slot
    int        len;                     // bytes asked for per transfer
    int        depth;                   // transfers kept queued
    int        need_reset, last_cc, errors, logged, led_fail;
    uint32_t   reset_t;                 // last endpoint reset (rate limit)
    uint32_t   fail_t;                  // first error since the last good transfer (0 = none)
    int        spec_logged;             // reports with lock/F-keys logged
    int        other_logged;            // reports nothing here decodes, logged
    uint8_t    prev[8];                 // keyboard: the previous boot-format report
    hid_pad_state pad;
} hid_ep;

static hid_ep g_hid[MAX_HID];

// Decoded keys (drained by xhci_kbd_getchar). Keys are int: F-keys and friends
// live above 0xFF (see usb_hid.h).
#define KEY_FIFO_N 32
static int key_fifo[KEY_FIFO_N];
static int key_head, key_tail;

static void key_push(int c) {
    if (!c) return;
    int nt = (key_tail + 1) % KEY_FIFO_N;
    if (nt == key_head) return;                  // full: drop the new key
    key_fifo[key_tail] = c; key_tail = nt;
}
static int key_pop(void) {
    if (key_head == key_tail) return 0;
    int c = key_fifo[key_head];
    key_head = (key_head + 1) % KEY_FIFO_N;
    return c;
}

// Pointer state, accumulated from every pointer (drained by xhci_mouse_poll).
static int ptr_have, ptr_btn, ptr_dx, ptr_dy, ptr_wheel;
static int ptr_abs_have, ptr_ax, ptr_ay;

static void ptr_rel(int btn, int dx, int dy, int wheel) {
    ptr_btn = btn; ptr_dx += dx; ptr_dy += dy; ptr_wheel += wheel; ptr_have = 1;
}
static void ptr_abs(int btn, int x, int y, int wheel) {
    ptr_btn = btn; ptr_ax = x; ptr_ay = y; ptr_wheel += wheel; ptr_abs_have = 1;
}

static void lb_hid(lbuf *l, const hid_ep *h) {
    lb_s(l, "[HID] "); lb_path(l, h->dev); lb_s(l, " if"); lb_d(l, (uint32_t)h->iface);
}

static hid_ep *hid_find(int slot, int dci) {
    for (int i = 0; i < MAX_HID; i++)
        if (g_hid[i].used && g_hid[i].slot == slot && g_hid[i].dci == dci) return &g_hid[i];
    return 0;
}

// Queue n transfers, each into the buffer that belongs to its ring slot.
static void hid_arm(hid_ep *h, int n) {
    for (int i = 0; i < n; i++) {
        uint8_t *buf = h->bufs + h->enq * HID_BUFSZ;
        ring_push(h->ring, &h->enq, &h->cyc, pa(buf), (uint32_t)h->len, TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    }
    ring_db(h->slot, (uint32_t)h->dci);
}

// Lock keys and F-keys in a keyboard report (boot format), as usage codes:
// they reveal nothing typed, and they show what a laptop keyboard's Fn
// combinations really send (Fn+F12 = NumLock, F12, or both?). First 20 only.
#define HID_LOG_SPECIAL 20
static void log_special_keys(hid_ep *h, const uint8_t b[8], const uint8_t prev[8]) {
    if (h->spec_logged >= HID_LOG_SPECIAL) return;
    int changed = 0;
    for (int i = 0; i < 8; i++) if (b[i] != prev[i]) changed = 1;
    if (!changed) return;
    lbuf l = { .n = 0 };
    int any = 0;
    for (int i = 2; i < 8; i++) {
        uint8_t kc = b[i];
        if (kc == 0x39 || (kc >= 0x3A && kc <= 0x48) || kc == 0x53 || (kc >= 0x68 && kc <= 0x73)) {
            if (!any) { lb_hid(&l, h); lb_s(&l, " lock/F-keys down:"); any = 1; }
            lb_s(&l, " "); lb_x(&l, kc, 2);
        }
    }
    if (!any) return;
    lb_s(&l, " (modifiers "); lb_x(&l, b[0], 2); lb_s(&l, ")");
    lb_end(&l);
    h->spec_logged++;
    log_news();
}

static void hid_deliver(hid_ep *h, const uint8_t *r, int n) {
    // Log the first few reports of a pointer (what a touchpad really sends is
    // the first thing to look at if it misbehaves). Keyboards only say that
    // they report - their reports are what the user types.
    int raw = h->is_ptr || XHCI_LOG_KBD_REPORTS;
    if (h->logged < (raw ? HID_LOG_REPORTS : 1)) {
        lbuf l = { .n = 0 };
        lb_hid(&l, h);
        if (raw) {
            lb_s(&l, " report:");
            for (int i = 0; i < n && i < 24; i++) { lb_s(&l, " "); lb_x(&l, r[i], 2); }
        } else {
            lb_s(&l, " keyboard reports arrive");
        }
        lb_end(&l);
        h->logged++;
        log_news();
    }
    uint32_t t = now_us();
    if (h->mode == HM_BOOT_KBD) {
        uint8_t b[8] = { 0 };
        for (int i = 0; i < n && i < 8; i++) b[i] = r[i];
        log_special_keys(h, b, h->prev);
        key_push(hid_report_key(b, h->prev, t));
    } else if (h->mode == HM_BOOT_MOUSE) {
        int btn, dx, dy, w;
        if (hid_mouse_decode(r, n, &btn, &dx, &dy, &w)) ptr_rel(btn, dx, dy, w);
    } else if (h->mode == HM_REPORT) {
        uint8_t b[8];
        int used = 0;
        if (hid_decode_kbd(&h->lay, r, n, b)) {
            log_special_keys(h, b, h->prev);
            key_push(hid_report_key(b, h->prev, t));
            used = 1;
        }
        hid_ptr_report p;
        if (hid_decode_ptr(&h->lay, r, n, &p)) {
            if (h->lay.ptr.kind == HID_PTR_REL)      ptr_rel(p.btn, p.x, p.y, p.wheel);
            else if (h->lay.ptr.kind == HID_PTR_ABS) ptr_abs(p.btn, p.x, p.y, p.wheel);
            else { int dx, dy; hid_pad_motion(&h->pad, &p, &dx, &dy); ptr_rel(p.btn, dx, dy, p.wheel); }
            used = 1;
        }
        // A report nothing here decodes - e.g. the media / Fn-key collection
        // many keyboards report on their second interface: log the first few.
        if (!used && h->other_logged < 10) {
            lbuf l = { .n = 0 };
            lb_hid(&l, h); lb_s(&l, " other report:");
            for (int i = 0; i < n && i < 16; i++) { lb_s(&l, " "); lb_x(&l, r[i], 2); }
            lb_end(&l);
            h->other_logged++;
            log_news();
        }
    }
}

static int hub_status_event(int sid, int eid, const trb_t *ev);

static void xfer_event(const trb_t *ev) {
    int sid = (ev->control >> 24) & 0xff, eid = (ev->control >> 16) & 0x1f;
    int cc = COMP_CODE(ev->status);
    if (hub_status_event(sid, eid, ev)) return;      // a hub reporting port changes
    hid_ep *h = hid_find(sid, eid);
    if (!h) return;                                  // e.g. a stopped EP0 transfer
    if (cc == CC_SUCCESS || cc == CC_SHORT) {
        uint64_t tp = (uint64_t)ev->lo | ((uint64_t)ev->hi << 32), base = pa(h->ring);
        int idx = tp >= base ? (int)((tp - base) / sizeof(trb_t)) : -1;
        int got = h->len - (int)(ev->status & 0xffffff);
        if (got < 0) got = 0;
        h->fail_t = 0;
        if (idx >= 0 && idx < HID_TRBS) hid_deliver(h, h->bufs + idx * HID_BUFSZ, got);
        hid_arm(h, 1);
    } else if (cc != CC_STOPPED && cc != CC_STOPPED_LEN) {
        // The endpoint is halted now: reset it from the pump (not here - this
        // may run inside a command wait, and recovery issues commands itself).
        h->errors++; h->last_cc = cc; h->need_reset = 1;
        if (!h->fail_t) h->fail_t = now_us() | 1;
        if (h->errors <= 5) {
            lbuf l = { .n = 0 };
            lb_hid(&l, h); lb_s(&l, " transfer error: "); lb_s(&l, cc_name(cc));
            lb_s(&l, " ("); lb_d(&l, (uint32_t)cc); lb_s(&l, ")");
            lb_end(&l);
            log_news();
        }
    }
}

// Reset a halted HID endpoint: controller side (Reset Endpoint + dequeue) and,
// after a STALL, device side too (CLEAR_FEATURE(ENDPOINT_HALT)), then queue
// transfers again. Other errors (babble, transaction errors - typically a
// device being unplugged) leave the device's endpoint running, and asking a
// vanished device anything would only time out.
static void hid_reset(hid_ep *h) {
    h->need_reset = 0;
    h->reset_t = now_us();
    if (h->errors > HID_MAX_ERRORS) {
        lbuf l = { .n = 0 };
        lb_hid(&l, h); lb_s(&l, " keeps failing - giving up on it");
        lb_end(&l);
        if (h->is_kbd) hid_release_all();
        h->used = 0;
        return;
    }
    ep_recover(h->slot, h->dci, h->ring, h->enq, h->cyc, 1);
    if (h->last_cc == CC_STALL)
        ctrl(h->dev, 0x02, 1 /*CLEAR_FEATURE*/, 0 /*ENDPOINT_HALT*/, (uint16_t)h->ep_addr, 0, 0);
    hid_arm(h, h->depth);
}

// One HID interface, from the configuration descriptor.
typedef struct { int ifnum, sub, proto, ep_addr, mps, interval, rdlen; } hid_if;

// Decide how to talk to a HID interface and set it up (device side). Fills
// *h (minus the controller endpoint). Returns 1 if it is a keyboard/pointer.
static int hid_probe(int di, const hid_if *f, hid_ep *h) {
    zero(h, sizeof *h);
    h->dev = di; h->slot = g_devs[di].slot; h->iface = f->ifnum; h->ep_addr = f->ep_addr;
    lbuf l = { .n = 0 };

    // A boot keyboard/mouse: switch it to the boot protocol (addressed to ITS
    // interface) and use the fixed boot report format.
    if (f->sub == 1 && (f->proto == 1 || f->proto == 2) &&
        ctrl(di, 0x21, 0x0B /*SET_PROTOCOL*/, 0 /*boot*/, (uint16_t)f->ifnum, 0, 0) == 0) {
        h->mode = f->proto == 1 ? HM_BOOT_KBD : HM_BOOT_MOUSE;
    } else {
        // Report protocol (the default after reset): learn the report format
        // from the report descriptor.
        int rl = f->rdlen > 0 ? f->rdlen : 256;
        if (rl > RDESC_MAX) rl = RDESC_MAX;
        zero(g_rdesc, rl);
        if (ctrl(di, 0x81, 6, (0x22 << 8), (uint16_t)f->ifnum, (uint16_t)rl, g_rdesc) == 0 &&
            hid_parse(g_rdesc, rl, &h->lay))
            h->mode = HM_REPORT;
        // Log the descriptor itself: it is what a misbehaving touchpad needs.
        lb_s(&l, "[HID] "); lb_path(&l, di); lb_s(&l, " if"); lb_d(&l, (uint32_t)f->ifnum);
        lb_s(&l, " report descriptor ("); lb_d(&l, (uint32_t)rl); lb_s(&l, " bytes):"); lb_end(&l);
        for (int i = 0; i < rl && i < 512; i += 32) {
            lb_s(&l, "[HID]  ");
            for (int k = i; k < rl && k < i + 32; k++) { lb_s(&l, " "); lb_x(&l, g_rdesc[k], 2); }
            lb_end(&l);
        }
    }

    lb_s(&l, "[HID] "); lb_path(&l, di); lb_s(&l, " if"); lb_d(&l, (uint32_t)f->ifnum);
    lb_s(&l, " (subclass "); lb_d(&l, (uint32_t)f->sub); lb_s(&l, " protocol "); lb_d(&l, (uint32_t)f->proto);
    lb_s(&l, "): ");
    if (h->mode == HM_BOOT_KBD)       { h->is_kbd = 1; lb_s(&l, "boot keyboard"); }
    else if (h->mode == HM_BOOT_MOUSE) { h->is_ptr = 1; lb_s(&l, "boot mouse"); }
    else if (h->mode == HM_REPORT) {
        h->is_kbd = h->lay.kbd.present;
        h->is_ptr = h->lay.ptr.kind != HID_PTR_NONE;
        char d[120]; hid_layout_describe(&h->lay, d, sizeof d);
        lb_s(&l, d);
    } else lb_s(&l, "no keyboard or pointer here - ignored");
    lb_end(&l);
    if (h->mode == HM_NONE) return 0;

    // Keyboards report on change only (SET_IDLE 0); harmless if refused.
    if (h->is_kbd) ctrl(di, 0x21, 0x0A /*SET_IDLE*/, 0, (uint16_t)f->ifnum, 0, 0);

    h->dci = (f->ep_addr & 0x0f) * 2 + 1;           // IN endpoint
    h->len = f->mps > HID_BUFSZ ? HID_BUFSZ : (f->mps > 0 ? f->mps : 8);
    h->depth = h->is_kbd ? 8 : 4;
    return 1;
}

// The xHCI Interval for an interrupt endpoint: the endpoint is serviced every
// 2^Interval microframes (125 us). Full/low speed bInterval counts 1 ms frames
// (8 microframes); high speed encodes 2^(bInterval-1) microframes.
static int ep_interval(int speed, int binterval) {
    if (speed >= 3) {
        int v = binterval - 1;
        return v < 0 ? 0 : v > 15 ? 15 : v;
    }
    int frames = binterval > 0 ? binterval : 8;
    int iv = 3;
    while (iv < 10 && (1 << (iv + 1)) <= frames * 8) iv++;
    return iv;
}

// Add device di's HID endpoints to the controller in one Configure Endpoint.
static int hid_configure_eps(int di, hid_ep **hs, const hid_if **fs, int n) {
    dev_priv *p = &g_priv[di];
    uint8_t *ic = p->input_ctx;
    zero(ic, 33 * ctx_size);
    uint32_t *icc = (uint32_t *)ic;
    icc[1] = 1u << 0;
    int maxd = p->max_dci;
    for (int i = 0; i < n; i++) {
        hid_ep *h = hs[i];
        const hid_if *f = fs[i];
        if (!h->ring) {                                         // first use of this table entry
            h->ring = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
            h->bufs = dma_alloc(HID_TRBS * HID_BUFSZ, 64);
        }
        zero(h->ring, RING_TRBS * sizeof(trb_t));
        h->enq = 0; h->cyc = TRB_CYCLE;
        icc[1] |= 1u << h->dci;
        if (h->dci > maxd) maxd = h->dci;
        uint32_t *e = ep_ctx(ic + ctx_size, h->dci);
        e[0] = (uint32_t)ep_interval(g_devs[di].speed, f->interval) << 16;
        e[1] = (7u << 3) | ((uint32_t)f->mps << 16) | (3u << 1);   // interrupt IN, CErr=3
        uint64_t r = pa(h->ring) | 1;
        e[2] = (uint32_t)r; e[3] = (uint32_t)(r >> 32);
        // Average TRB length | Max ESIT Payload: how much bus time to reserve
        // each interval. Left 0, a low-speed keyboard behind a hub's TT is only
        // serviced intermittently.
        e[4] = (uint32_t)f->mps | ((uint32_t)f->mps << 16);
    }
    fill_slot_ctx(di, slot_ctx(ic + ctx_size), maxd);
    if (run_command(pa(ic), TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)g_devs[di].slot << 24)) < 0) {
        uart_puts("[XHCI] configure HID endpoints failed\n");
        return -1;
    }
    p->max_dci = maxd;
    return 0;
}

// ===========================================================================
// Leaf devices: everything that is not a hub.
// ===========================================================================
static int hid_count(int kbd) {
    int n = 0;
    for (int i = 0; i < MAX_HID; i++)
        if (g_hid[i].used && (kbd ? g_hid[i].is_kbd : g_hid[i].is_ptr)) n++;
    return n;
}

static void leaf_configure(int di) {
    xhci_dev *d = &g_devs[di];
    dev_priv *p = &g_priv[di];
    if (ctrl(di, 0x80, 6, (2 << 8), 0, 9, g_cfg) < 0) { uart_puts("[USB] config descriptor failed\n"); return; }
    int tlen = g_cfg[2] | (g_cfg[3] << 8);
    if (tlen > CFG_MAX) tlen = CFG_MAX;
    if (tlen < 9 || ctrl(di, 0x80, 6, (2 << 8), 0, (uint16_t)tlen, g_cfg) < 0) {
        uart_puts("[USB] config descriptor failed\n"); return;
    }
    p->cfg_value = g_cfg[5];

    // Walk the interfaces (alternate setting 0 only). Record the first
    // interface's class - or a mass-storage interface's, with its bulk
    // endpoints, for msc.c - and collect the HID interfaces.
    hid_if hif[4]; int nh = 0;
    int have_if = 0, msc = 0, cur_hid = -1, cur_msc = 0, alt0 = 0;
    for (int o = 0; o + 2 <= tlen; ) {
        int blen = g_cfg[o], btype = g_cfg[o + 1];
        if (blen < 2 || o + blen > tlen) break;
        const uint8_t *b = &g_cfg[o];
        if (btype == 4 && blen >= 9) {                         // interface
            alt0 = b[3] == 0;
            cur_hid = -1; cur_msc = 0;
            if (!alt0) { o += blen; continue; }
            if (!have_if) { d->ifnum = b[2]; d->cls = b[5]; d->subcls = b[6]; d->proto = b[7]; have_if = 1; }
            if (b[5] == 0x08 && !msc) {
                d->ifnum = b[2]; d->cls = b[5]; d->subcls = b[6]; d->proto = b[7];
                msc = cur_msc = 1;
            }
            if (b[5] == 0x03 && nh < 4) {
                cur_hid = nh;
                hif[nh].ifnum = b[2]; hif[nh].sub = b[6]; hif[nh].proto = b[7];
                hif[nh].ep_addr = 0; hif[nh].rdlen = 0;
                nh++;
            }
        } else if (btype == 0x21 && alt0 && cur_hid >= 0 && blen >= 9) {   // HID class descriptor
            for (int k = 0; k < b[5] && 6 + 3 * k + 2 < blen; k++)
                if (b[6 + 3 * k] == 0x22) hif[cur_hid].rdlen = b[7 + 3 * k] | (b[8 + 3 * k] << 8);
        } else if (btype == 5 && alt0 && blen >= 7) {                     // endpoint
            int ea = b[2], type = b[3] & 3, mps = (b[4] | (b[5] << 8)) & 0x7ff;
            if (cur_hid >= 0 && type == 3 && (ea & 0x80) && !hif[cur_hid].ep_addr) {
                hif[cur_hid].ep_addr = ea; hif[cur_hid].mps = mps; hif[cur_hid].interval = b[6];
            }
            if (cur_msc && type == 2) {
                if (ea & 0x80) { if (!d->bulk_in) d->bulk_in = ea; }
                else if (!d->bulk_out) d->bulk_out = ea;
                if (!d->bulk_mps) d->bulk_mps = mps;
            }
        }
        o += blen;
    }

    lbuf l = { .n = 0 };
    lb_s(&l, "[USB] "); lb_path(&l, di); lb_s(&l, ": ");
    lb_d(&l, (uint32_t)nh); lb_s(&l, " HID interface(s)");
    if (msc) { lb_s(&l, ", mass storage (bulk "); lb_x(&l, (uint32_t)d->bulk_in, 2); lb_s(&l, "/");
               lb_x(&l, (uint32_t)d->bulk_out, 2); lb_s(&l, ")"); }
    if (!have_if) lb_s(&l, ", no interfaces");
    lb_end(&l);
    if (!nh && !msc) return;

    if (ctrl(di, 0x00, 9 /*SET_CONFIGURATION*/, (uint16_t)p->cfg_value, 0, 0, 0) < 0) {
        uart_puts("[USB] SET_CONFIGURATION failed\n"); return;
    }

    // Set up each HID interface; then add all their endpoints at once.
    hid_ep *hs[4]; const hid_if *fs[4]; int n = 0;
    for (int i = 0; i < nh; i++) {
        if (!hif[i].ep_addr) continue;
        int slot = -1;
        for (int k = 0; k < MAX_HID; k++) if (!g_hid[k].used) { slot = k; break; }
        if (slot < 0) { uart_puts("[HID] too many HID interfaces\n"); break; }
        hid_ep *h = &g_hid[slot];
        trb_t *ring = h->ring; uint8_t *bufs = h->bufs;           // keep this entry's DMA memory
        if (!hid_probe(di, &hif[i], h)) { h->ring = ring; h->bufs = bufs; continue; }
        h->ring = ring; h->bufs = bufs;
        h->used = 1;                                               // reserved
        hs[n] = h; fs[n] = &hif[i]; n++;
    }
    // A keyboard may offer its keys twice: a boot interface plus a report-
    // protocol one (an N-key-rollover mode). Using both would type everything
    // twice, so with a boot keyboard the other interfaces only point.
    int boot_kbd = 0;
    for (int i = 0; i < n; i++) if (hs[i]->mode == HM_BOOT_KBD) boot_kbd = 1;
    for (int i = 0; boot_kbd && i < n; i++) {
        hid_ep *h = hs[i];
        if (h->mode != HM_REPORT || !h->is_kbd) continue;
        h->is_kbd = 0; h->lay.kbd.present = 0;
        lb_hid(&l, h); lb_s(&l, " keys ignored: the boot keyboard interface has them"); lb_end(&l);
        if (!h->is_ptr) {                                   // nothing left to use it for
            h->used = 0;
            for (int k = i; k + 1 < n; k++) { hs[k] = hs[k + 1]; fs[k] = fs[k + 1]; }
            n--; i--;
        }
    }
    if (!n) return;
    if (hid_configure_eps(di, hs, fs, n) < 0) { for (int i = 0; i < n; i++) hs[i]->used = 0; return; }
    for (int i = 0; i < n; i++) {
        hid_ep *h = hs[i];
        lb_hid(&l, h);
        if (h->is_kbd) lb_s(&l, " keyboard found");
        if (h->is_kbd && h->is_ptr) lb_s(&l, ",");
        if (h->is_ptr) lb_s(&l, " pointer found");
        uint32_t per = 125u << ep_interval(d->speed, fs[i]->interval);   // polling period, us
        lb_s(&l, " (ep "); lb_x(&l, (uint32_t)fs[i]->ep_addr, 2); lb_s(&l, ", ");
        lb_d(&l, (uint32_t)fs[i]->mps); lb_s(&l, " bytes, bInterval "); lb_d(&l, (uint32_t)fs[i]->interval);
        lb_s(&l, ": every "); lb_d(&l, per >= 1000 ? per / 1000 : per); lb_s(&l, per >= 1000 ? " ms)" : " us)");
        lb_end(&l);
        if (g_booted) hid_arm(h, h->depth);       // hot-plugged: start polling now
    }
}

// ===========================================================================
// Hubs.
// ===========================================================================
static int hub_port_status(int di, int port, uint32_t *st, uint32_t *ch) {
    if (ctrl(di, 0xA3, 0 /*GET_STATUS*/, 0, (uint16_t)port, 4, g_desc) < 0) return -1;
    *st = g_desc[0] | (g_desc[1] << 8);
    *ch = g_desc[2] | (g_desc[3] << 8);
    return 0;
}

// SET_FEATURE / CLEAR_FEATURE on a hub port: 0, -2 if the hub refused (STALL).
static int hub_feature(int di, int port, int set, int feature) {
    return ctrl(di, 0x23, set ? 3 : 1, (uint16_t)feature, (uint16_t)port, 0, 0);
}

// Wait, servicing HID transfers meanwhile: bringing up a hub port can take
// seconds, and a touchpad's reports (~125 a second) must not pile up in the
// event ring while a hot-plugged device is being brought up.
static void wait_ms(uint32_t ms) {
    uint32_t t = now_us();
    trb_t ev;
    do {
        while (poll_event(&ev))
            if (TRB_GET_TYPE(ev.control) == TRB_TRANSFER_EVENT) xfer_event(&ev);
    } while (now_us() - t < ms * 1000u);
}

// The hub requests hub_port.c works through, for hub di.
typedef struct { int di; lbuf who; } hub_io_ctx;
static int hio_status(void *c, int port, uint32_t *st, uint32_t *ch) {
    return hub_port_status(((hub_io_ctx *)c)->di, port, st, ch);
}
static int hio_feature(void *c, int port, int set, int f) {
    return hub_feature(((hub_io_ctx *)c)->di, port, set, f);
}
static void hio_sleep(void *c, uint32_t ms) { (void)c; wait_ms(ms); }
static uint32_t hio_now(void *c) { (void)c; return now_us(); }
static void hio_log(void *c, const char *s) { (void)c; uart_puts(s); uart_puts("\n"); }

static void hub_io(hub_io_ctx *c, hub_port_io *io, int di) {
    c->di = di; c->who.n = 0;
    lb_s(&c->who, "[HUB] "); lb_path(&c->who, di);
    c->who.b[c->who.n] = 0;
    io->ctx = c; io->status = hio_status; io->feature = hio_feature;
    io->sleep_ms = hio_sleep; io->now_us = hio_now; io->log = hio_log;
    io->who = c->who.b;
}

// Queue one transfer on hub di's status-change endpoint: it completes when a
// port changes. Only one is ever queued, so st_buf is read before reuse.
static void st_arm(int di) {
    dev_priv *p = &g_priv[di];
    ring_push(p->st_ring, &p->st_enq, &p->st_cyc, pa(p->st_buf), (uint32_t)p->st_len,
              TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    ring_db(g_devs[di].slot, (uint32_t)p->st_dci);
}

// A transfer event on a hub's status-change endpoint: note which ports changed
// (xhci_rescan looks at them) and wait for the next change. 1 if it was one.
static int hub_status_event(int sid, int eid, const trb_t *ev) {
    int di = dev_by_slot(sid);
    if (di < 0 || !g_priv[di].st_dci || eid != g_priv[di].st_dci) return 0;
    dev_priv *p = &g_priv[di];
    int cc = COMP_CODE(ev->status);
    if (cc == CC_SUCCESS || cc == CC_SHORT) {
        int got = p->st_len - (int)(ev->status & 0xffffff);
        for (int i = 0; i < got && i < 4; i++) p->st_bits |= (uint32_t)p->st_buf[i] << (8 * i);
        st_arm(di);
    } else if (cc != CC_STOPPED && cc != CC_STOPPED_LEN) {
        p->st_cc = cc;                        // halted: xhci_rescan finds out why
    }
    return 1;
}

// The hub's status-change endpoint (interrupt IN) in alternate setting alt -
// 1 is a multi-TT hub's multi-TT mode - else in alternate setting 0, from its
// configuration descriptor (read into g_cfg). *has_alt: alt exists. 0 if none.
static int hub_find_status_ep(int di, int alt, int *mps, int *ival, int *cfg, int *has_alt) {
    *cfg = 1; *has_alt = 0;
    if (ctrl(di, 0x80, 6, (2 << 8), 0, 9, g_cfg) < 0) return 0;
    int tlen = g_cfg[2] | (g_cfg[3] << 8);
    if (tlen > CFG_MAX) tlen = CFG_MAX;
    *cfg = g_cfg[5];
    if (tlen < 9 || ctrl(di, 0x80, 6, (2 << 8), 0, (uint16_t)tlen, g_cfg) < 0) return 0;
    int cur = -1, ep0 = 0, mps0 = 1, ival0 = 12;
    for (int o = 0; o + 2 <= tlen; ) {
        int blen = g_cfg[o], btype = g_cfg[o + 1];
        if (blen < 2 || o + blen > tlen) break;
        const uint8_t *b = &g_cfg[o];
        if (btype == 4 && blen >= 9) {
            cur = b[3];
            if (cur == alt) *has_alt = 1;
        } else if (btype == 5 && blen >= 7 && (b[2] & 0x80) && (b[3] & 3) == 3) {
            int m = (b[4] | (b[5] << 8)) & 0x7ff;
            if (cur == alt) { *mps = m; *ival = b[6]; return b[2]; }
            if (cur == 0 && !ep0) { ep0 = b[2]; mps0 = m; ival0 = b[6]; }
        }
        o += blen;
    }
    if (ep0) { *mps = mps0; *ival = ival0; }
    return ep0;
}

// One-time hub setup: configure it, tell the controller it is a hub (so it
// routes split transactions through its TT), start listening on its
// status-change endpoint, power its ports.
static int hub_configure(int di) {
    xhci_dev *d = &g_devs[di];
    dev_priv *p = &g_priv[di];
    int st_mps = 1, st_ival = 12, cfg = 1, has_mtt_alt = 0;
    // A multi-TT hub (bDeviceProtocol 2) starts in single-TT mode; its
    // alternate setting 1 gives each port its own TT. Linux, Windows and macOS
    // select it, so that is the mode such hubs are built and tested for.
    int want_mtt = d->speed == 3 && p->dev_proto == 2 && g_tt_multi;
    int st_ep = hub_find_status_ep(di, want_mtt ? 1 : 0, &st_mps, &st_ival, &cfg, &has_mtt_alt);
    if (ctrl(di, 0x00, 9, (uint16_t)cfg, 0, 0, 0) < 0) { uart_puts("[HUB] SET_CONFIGURATION failed\n"); return -1; }
    p->mtt = 0;
    if (want_mtt && has_mtt_alt) {
        if (ctrl(di, 0x01, 11 /*SET_INTERFACE*/, 1, 0, 0, 0) == 0) p->mtt = 1;
        else uart_puts("[HUB] multi-TT mode refused - using a single TT\n");
    }
    // Class hub descriptor (type 0x29): bNbrPorts, wHubCharacteristics, pwr-good.
    if (ctrl(di, 0xA0, 6, (0x29 << 8), 0, 8, g_desc) < 0) { uart_puts("[HUB] hub descriptor failed\n"); return -1; }
    int nports = g_desc[2];
    if (nports > 15) nports = 15;                   // one route-string nibble per tier
    int whc = g_desc[3] | (g_desc[4] << 8);
    int pgood = g_desc[5] * 2;                      // ms
    d->is_hub = 1; d->nports = nports;
    p->ttt = (whc >> 5) & 3;
    p->tt_hs = d->speed == 3;
    p->pgood = pgood;

    // One Configure Endpoint: Hub=1, NumberOfPorts, TTT in the slot context
    // (keeping route and TT), plus the status-change endpoint. Linux and RISC
    // OS learn about port changes from that endpoint rather than by asking
    // every port: some hubs do not take well to being polled. If the
    // controller refuses the endpoint, the ports are polled after all.
    int sdci = st_ep ? (st_ep & 0x0f) * 2 + 1 : 0;
    if (sdci && st_mps < 1) st_mps = 1;
    if (sdci && !p->st_ring) {
        p->st_ring = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
        p->st_buf  = dma_alloc(64, 64);
    }
    for (int tries = 0; tries < 2; tries++) {
        uint32_t *icc = (uint32_t *)p->input_ctx;
        zero(p->input_ctx, 33 * ctx_size);
        icc[1] = 1u << 0;
        int maxd = p->max_dci;
        if (sdci) {
            zero(p->st_ring, RING_TRBS * sizeof(trb_t));
            p->st_enq = 0; p->st_cyc = TRB_CYCLE;
            icc[1] |= 1u << sdci;
            if (sdci > maxd) maxd = sdci;
            uint32_t *e = ep_ctx(p->input_ctx + ctx_size, sdci);
            e[0] = (uint32_t)ep_interval(d->speed, st_ival) << 16;
            e[1] = (7u << 3) | ((uint32_t)st_mps << 16) | (3u << 1);   // interrupt IN, CErr=3
            uint64_t r = pa(p->st_ring) | 1;
            e[2] = (uint32_t)r; e[3] = (uint32_t)(r >> 32);
            e[4] = (uint32_t)st_mps | ((uint32_t)st_mps << 16);
        }
        fill_slot_ctx(di, slot_ctx(p->input_ctx + ctx_size), maxd);
        if (run_command(pa(p->input_ctx), TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)d->slot << 24)) >= 0) {
            p->max_dci = maxd;
            break;
        }
        if (!sdci) { uart_puts("[HUB] marking the slot as a hub failed (continuing)\n"); break; }
        uart_puts("[HUB] status-change endpoint refused - polling the ports instead\n");
        sdci = 0;
    }
    if (sdci) {
        p->st_dci = sdci;
        p->st_len = st_mps > 64 ? 64 : st_mps;
        p->st_bits = 0; p->st_cc = 0;
        st_arm(di);
    }

    for (int port = 1; port <= nports; port++)
        if (hub_feature(di, port, 1, HP_F_PORT_POWER) < 0) {
            lbuf e = { .n = 0 };
            lb_s(&e, "[HUB] "); lb_path(&e, di); lb_s(&e, " port "); lb_d(&e, (uint32_t)port);
            lb_s(&e, ": power-on request refused"); lb_end(&e);
        }
    wait_ms((uint32_t)pgood + 50);

    // What the hub says about itself (USB 2.0 table 11-13): what it can do to
    // a misbehaving port depends on it (a power cycle needs power switching).
    lbuf l = { .n = 0 };
    lb_s(&l, "[HUB] "); lb_path(&l, di); lb_s(&l, ": "); lb_d(&l, (uint32_t)nports);
    lb_s(&l, " ports, "); lb_s(&l, speed_name(d->speed));
    if (d->speed == 3)
        lb_s(&l, p->dev_proto == 2 ? (p->mtt ? ", multi-TT (in use)" : ", multi-TT (one TT in use)")
                 : p->dev_proto == 1 ? ", single TT" : ", TT?");
    lb_s(&l, ", power switching ");
    lb_s(&l, (whc & 2) ? "none" : (whc & 1) ? "per port" : "ganged");
    lb_s(&l, ", over-current ");
    lb_s(&l, (whc & 0x10) ? "none" : (whc & 8) ? "per port" : "global");
    lb_s(&l, ", power-good "); lb_d(&l, (uint32_t)pgood); lb_s(&l, " ms");
    if (whc & 4) lb_s(&l, ", compound device");
    lb_s(&l, p->st_dci ? ", status endpoint" : ", ports polled");
    lb_end(&l);
    return 0;
}

static int enum_device(int root_port, uint32_t route, int speed, int depth,
                       int parent, int hub_port, int tt_slot, int tt_port);

static void lb_port(lbuf *l, int di, int port) {
    lb_s(l, "[HUB] "); lb_path(l, di); lb_s(l, " port "); lb_d(l, (uint32_t)port); lb_s(l, ": ");
}

// Bring up (hub_port.c) and enumerate the device on hub di's port, which reads
// connected. flags: HP_*. Returns the device's table index, or -1.
static int hub_enum_port(int di, int port, int flags) {
    const xhci_dev *h = &g_devs[di];
    if (h->depth >= 5) { uart_puts("[HUB] too many hub tiers - device ignored\n"); return -1; }
    hub_io_ctx c;
    hub_port_io io;
    hub_io(&c, &io, di);
    for (int t = 0; t < 2; t++) {
        int speed = hub_port_up(&io, port, g_priv[di].pgood, flags);
        if (!speed) return -1;                      // hub_port.c said why
        wait_ms(HP_STARTUP_MS);
        // A full/low-speed device talks through the transaction translator of
        // the nearest high-speed hub above it: this hub if it is high speed,
        // otherwise whichever one this hub itself uses.
        int tts = 0, ttp = 0;
        if (speed < 3) {
            if (g_priv[di].tt_hs) { tts = h->slot; ttp = port; }
            else                  { tts = h->tt_slot; ttp = h->tt_port; }
        }
        uint32_t route = h->route | ((uint32_t)(port & 0xf) << (4 * h->depth));
        int r = enum_device(h->root_port, route, speed, h->depth + 1, di, port, tts, ttp);
        if (r >= 0) return r;
        // It did not take an address or answer at it. Disable the port: an
        // enabled port with a device still at address 0 behind it would answer
        // for the next device being addressed anywhere below this hub.
        hub_feature(di, port, 0, HP_F_PORT_ENABLE);
        if (r == -2) return -1;                     // no room for it: retrying will not help
        lbuf l = { .n = 0 };
        lb_port(&l, di, port);
        lb_s(&l, t == 0 ? "device did not answer - resetting it again" : "device did not answer - giving up");
        lb_end(&l);
    }
    return -1;
}

// A device's bring-up failed: try it again from the hot-plug rescan, backing
// off (2, 4, 8, 16, then every 30 s) instead of resetting it every second.
// Unplugging it starts over.
static void port_failed(int di, int port) {
    dev_priv *p = &g_priv[di];
    if (p->pfail[port] < 250) p->pfail[port]++;
    uint32_t s = p->pfail[port] >= 5 ? 30u : 2u << (p->pfail[port] - 1);
    p->pnext[port] = now_us() + s * 1000000u;
    lbuf l = { .n = 0 };
    lb_port(&l, di, port);
    lb_s(&l, "will try again in "); lb_d(&l, s); lb_s(&l, " s");
    lb_end(&l);
    if (p->pfail[port] <= 3) log_news();          // get the first failures into BOOTLOG.TXT
    // Behind a hub in multi-TT mode: perhaps that mode is the trouble. Go back
    // to a single TT and have the hub enumerated again (by xhci_rescan).
    if (p->mtt && g_tt_multi) {
        g_tt_multi = 0;
        p->recover = WHY_TT_SWITCH;
        lb_s(&l, "[HUB] "); lb_path(&l, di);
        lb_s(&l, ": a device behind it failed in multi-TT mode - switching to a single TT");
        lb_end(&l);
    }
}

// One line with every port's status/change, for the log.
static void hub_log_ports(int di) {
    lbuf l = { .n = 0 };
    lb_s(&l, "[HUB] "); lb_path(&l, di); lb_s(&l, " ports:");
    for (int port = 1; port <= g_devs[di].nports; port++) {
        uint32_t st, ch;
        lb_s(&l, " "); lb_d(&l, (uint32_t)port); lb_s(&l, "=");
        if (hub_port_status(di, port, &st, &ch) == 0) { lb_x(&l, st, 4); lb_s(&l, "/"); lb_x(&l, ch, 4); }
        else lb_s(&l, "?");
    }
    lb_end(&l);
}

static uint32_t hub_children(int di) {
    uint32_t m = 0;
    for (int i = 0; i < g_dev_n; i++)
        if (g_devs[i].valid && g_devs[i].parent == di) m |= 1u << g_devs[i].hub_port;
    return m;
}

// Enumerate every connected port of a hub that has no device yet. The hub was
// just powered, so poll up to `tries` x 100 ms for its first device to connect
// (a monitor's or laptop shell's own hub can be slow to show).
static void hub_scan(int di, int tries) {
    int n = g_devs[di].nports;
    uint32_t st, ch, conn = 0;
    for (int t = 0; t < tries; t++) {
        conn = 0;
        for (int port = 1; port <= n; port++)
            if (hub_port_status(di, port, &st, &ch) == 0 && (st & HP_PS_CONNECTION)) conn |= 1u << port;
        if (conn) break;
        wait_ms(100);
    }
    hub_log_ports(di);
    conn &= ~hub_children(di);
    if (!conn) {
        lbuf l = { .n = 0 }; lb_s(&l, "[HUB] "); lb_path(&l, di); lb_s(&l, ": nothing connected"); lb_end(&l);
        return;
    }
    for (int port = 1; port <= n; port++)
        if ((conn & (1u << port)) && hub_enum_port(di, port, HP_POWER_CYCLE | HP_VERBOSE) < 0)
            port_failed(di, port);
}

// ===========================================================================
// Enumeration.
// ===========================================================================
// Address and describe a device, then configure it (a hub: and everything
// behind it). Returns its table index; -1 if it did not take an address or
// answer at it (another reset may help); -2 if there is no room for it.
static int enum_device(int root_port, uint32_t route, int speed, int depth,
                       int parent, int hub_port, int tt_slot, int tt_port) {
    int di = dev_new();
    if (di < 0) return -2;
    xhci_dev *d = &g_devs[di];
    d->root_port = root_port; d->route = route; d->speed = speed; d->depth = depth;
    d->parent = parent; d->hub_port = hub_port; d->tt_slot = tt_slot; d->tt_port = tt_port;
    d->valid = 1;                                      // reserve the entry while we work
    if (!dev_address(di)) { d->valid = 0; return -1; }
    // A device slow to come out of reset may not answer the first request
    // (RISC OS retries it every 200 ms): once more before giving up on it.
    if (get_device_descriptor(di, g_desc) < 0) {
        wait_ms(200);
        if (get_device_descriptor(di, g_desc) < 0) {
            uart_puts("[USB] device descriptor failed\n");
            run_command(0, TRB_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)d->slot << 24));
            dcbaa[d->slot] = 0;
            d->valid = 0;
            return -1;
        }
    }
    d->vid = (uint16_t)(g_desc[8] | (g_desc[9] << 8));
    d->pid = (uint16_t)(g_desc[10] | (g_desc[11] << 8));
    d->dev_class = g_desc[4];
    g_priv[di].dev_proto = g_desc[6];
    g_priv[di].up_t = now_us();

    lbuf l = { .n = 0 };
    lb_s(&l, "[USB] "); lb_path(&l, di); lb_s(&l, " "); lb_s(&l, speed_name(speed));
    lb_s(&l, " "); lb_x(&l, d->vid, 4); lb_s(&l, ":"); lb_x(&l, d->pid, 4);
    lb_s(&l, " class "); lb_x(&l, g_desc[4], 2); lb_s(&l, " slot "); lb_d(&l, (uint32_t)d->slot);
    if (d->tt_slot) { lb_s(&l, " (TT slot "); lb_d(&l, (uint32_t)d->tt_slot); lb_s(&l, " port ");
                      lb_d(&l, (uint32_t)d->tt_port); lb_s(&l, ")"); }
    lb_end(&l);

    if (g_desc[4] == 0x09) {                           // a hub
        d->cls = 0x09;
        if (speed == 4) {
            // A USB 3 hub shows up twice: its SuperSpeed half here and its USB
            // 2.0 half behind the onboard hub, which is where keyboards and
            // mice appear. The SuperSpeed half is left alone.
            uart_puts("[HUB]   SuperSpeed hub half - not used (its USB 2.0 half carries HID)\n");
            return di;
        }
        // Just powered: give its devices time to connect - generously at boot,
        // briefly on hot-plug (the input loop is waiting; rescans catch the rest).
        if (hub_configure(di) == 0) hub_scan(di, g_booted ? 15 : 60);
        return di;
    }
    leaf_configure(di);
    return di;
}

// Forget device di and everything behind it (it was unplugged).
static int dev_remove(int di) {
    int fl = 2;
    for (int c = 0; c < g_dev_n; c++)
        if (g_devs[c].valid && g_devs[c].parent == di) fl |= dev_remove(c);
    for (int i = 0; i < MAX_HID; i++) {
        hid_ep *h = &g_hid[i];
        if (!h->used || h->dev != di) continue;
        if (h->is_kbd) { fl |= XHCI_EV_KBD_GONE; hid_release_all(); }   // no release report will come
        if (h->is_ptr) { fl |= XHCI_EV_PTR_GONE; ptr_btn = 0; }
        h->used = 0;
    }
    xhci_dev *d = &g_devs[di];
    lbuf l = { .n = 0 };
    lb_s(&l, "[USB] hotplug: REMOVED "); lb_path(&l, di);
    lb_s(&l, " (hub port "); lb_d(&l, (uint32_t)d->hub_port); lb_s(&l, ") ");
    lb_x(&l, d->vid, 4); lb_s(&l, ":"); lb_x(&l, d->pid, 4);
    lb_end(&l);
    g_priv[di].st_dci = 0;                       // a hub: no more status events from it
    g_priv[di].recover = 0;
    run_command(0, TRB_TYPE(TRB_DISABLE_SLOT) | ((uint32_t)d->slot << 24));
    dcbaa[d->slot] = 0;
    d->valid = 0;
    return fl;
}

// --- hot-plug and recovery ----------------------------------------------------
// The device on hub di's port, or -1.
static int hub_child(int di, int port) {
    for (int c = 0; c < g_dev_n; c++)
        if (g_devs[c].valid && g_devs[c].parent == di && g_devs[c].hub_port == port) return c;
    return -1;
}

// Enumerate the device on hub di's port; XHCI_EV_* flags for what appeared.
static int port_enum(int di, int port, int flags) {
    int k = hid_count(1), p = hid_count(0), fl = 0;
    if (hub_enum_port(di, port, flags) >= 0) { fl |= XHCI_EV_ADDED; g_priv[di].pfail[port] = 0; }
    else port_failed(di, port);
    if (hid_count(1) > k) fl |= XHCI_EV_KBD_NEW;
    if (hid_count(0) > p) fl |= XHCI_EV_PTR_NEW;
    return fl;
}

static void lb_dev(lbuf *l, int di) {
    lb_s(l, "[USB] "); lb_path(l, di); lb_s(l, " ");
    lb_x(l, g_devs[di].vid, 4); lb_s(l, ":"); lb_x(l, g_devs[di].pid, 4); lb_s(l, " ");
}

// Device di stopped working (why says how): take it out of the table, with
// everything behind it, reset its port and enumerate it again - what Linux does
// to a HID device whose transfers keep failing, or to a hub that errors. If
// its hub does not answer either, the hub is the one recovered. A device that
// needs this more than 5 times a minute is left to the hot-plug back-off.
// Returns XHCI_EV_* flags.
static int dev_recover(int di, const char *why) {
    xhci_dev *d = &g_devs[di];
    int parent = d->parent, port = d->hub_port, root = d->root_port;
    lbuf l = { .n = 0 };
    g_priv[di].recover = 0;
    log_news();
    if (parent < 0) {
        // Straight on a root port (the onboard hub): reset the root port and
        // enumerate everything on it again.
        static uint32_t root_t; static int root_n;
        if (now_us() - root_t > 60000000u) { root_t = now_us(); root_n = 0; }
        lb_dev(&l, di); lb_s(&l, why);
        if (++root_n > 5) { lb_s(&l, " - too often, leaving it"); lb_end(&l); return 0; }
        lb_s(&l, " - resetting root port "); lb_d(&l, (uint32_t)root); lb_end(&l);
        int fl = dev_remove(di);
        int k = hid_count(1), p = hid_count(0);
        if (port_reset(root, 1)) {
            int speed = (RD32(op_base + OP_PORTSC(root)) >> 10) & 0xf;
            if (enum_device(root, 0, speed, 0, -1, 0, 0, 0) >= 0) fl |= XHCI_EV_ADDED;
        }
        if (hid_count(1) > k) fl |= XHCI_EV_KBD_NEW;
        if (hid_count(0) > p) fl |= XHCI_EV_PTR_NEW;
        return fl;
    }
    uint32_t st, ch;
    if (hub_port_status(parent, port, &st, &ch) < 0) {
        lb_dev(&l, di); lb_s(&l, why); lb_s(&l, ", and its hub does not answer either");
        lb_end(&l);
        return dev_recover(parent, "stopped answering");
    }
    dev_priv *pp = &g_priv[parent];
    if (now_us() - pp->restart_t[port] > 60000000u) { pp->restart_t[port] = now_us(); pp->restarts[port] = 0; }
    uint32_t up_ms = (now_us() - g_priv[di].up_t) / 1000;
    lb_dev(&l, di); lb_s(&l, why);
    lb_s(&l, " after "); lb_d(&l, up_ms / 1000); lb_s(&l, "."); lb_d(&l, (up_ms % 1000) / 100); lb_s(&l, " s");
    lb_s(&l, "; its port: "); lb_x(&l, st, 4); lb_s(&l, "/"); lb_x(&l, ch, 4);
    int again = ++pp->restarts[port] <= 5;
    lb_s(&l, again ? " - enumerating it again" : " - too often, backing off");
    lb_end(&l);
    int fl = dev_remove(di);
    if (!(st & HP_PS_CONNECTION)) return fl;          // it was unplugged after all
    if (!again) { port_failed(parent, port); return fl; }
    return fl | port_enum(parent, port, HP_POWER_CYCLE | HP_VERBOSE);
}

// Look at one port of hub di after it reported a change (or because it is
// polled, or a failed device is due for another try), the way Linux's
// port_event does: acknowledge the change bits, forget an unplugged device,
// enumerate a new one, and enumerate again a device that dropped off the bus
// and came back (a connect change) or whose port the hub disabled (a port
// error - "disabled by hub (EMI?), re-enabling" in Linux's words).
// Returns -1 if the hub did not answer, else 0; *pfl collects XHCI_EV_* flags.
static int port_event(int di, int port, int *pfl) {
    dev_priv *pv = &g_priv[di];
    uint32_t st, ch;
    if (hub_port_status(di, port, &st, &ch) < 0) return -1;
    int reconnected = 0, dropped = 0;
    if (ch & HP_PC_CONNECTION) { hub_feature(di, port, 0, HP_F_C_CONNECTION); reconnected = 1; }
    if (ch & HP_PC_ENABLE) { hub_feature(di, port, 0, HP_F_C_ENABLE); dropped = !(st & HP_PS_ENABLE); }
    if (ch & HP_PC_SUSPEND) hub_feature(di, port, 0, 18 /*C_PORT_SUSPEND*/);
    if (ch & HP_PC_RESET) hub_feature(di, port, 0, HP_F_C_RESET);
    if (ch & HP_PC_OVERCURRENT) {
        hub_feature(di, port, 0, 19 /*C_PORT_OVER_CURRENT*/);
        lbuf l = { .n = 0 };
        lb_port(&l, di, port); lb_s(&l, "over-current, status "); lb_x(&l, st, 4); lb_end(&l);
        log_news();
    }
    int child = hub_child(di, port);
    if (child >= 0) {
        if (!(st & HP_PS_CONNECTION)) { *pfl |= dev_remove(child); pv->pfail[port] = 0; return 0; }
        if (!reconnected && !dropped && (st & HP_PS_ENABLE)) return 0;     // all well
        lbuf l = { .n = 0 };                      // the status as the hub reported it
        lb_port(&l, di, port); lb_s(&l, "status "); lb_x(&l, st, 4); lb_s(&l, "/"); lb_x(&l, ch, 4);
        lb_end(&l);
        *pfl |= dev_recover(child, reconnected ? "dropped off the bus and came back"
                                               : "was cut off by its hub (port disabled)");
        return 0;
    }
    if (!(st & HP_PS_CONNECTION)) { pv->pfail[port] = 0; return 0; }   // the next device starts afresh
    int fails = pv->pfail[port];
    if (fails && (int32_t)(now_us() - pv->pnext[port]) < 0) return 0;   // backing off
    lbuf l = { .n = 0 };
    if (!fails) {
        lb_s(&l, "[USB] hotplug: NEW device on "); lb_path(&l, di); lb_s(&l, " port "); lb_d(&l, (uint32_t)port);
    } else {
        lb_port(&l, di, port); lb_s(&l, "trying again (attempt "); lb_d(&l, (uint32_t)fails + 1); lb_s(&l, ")");
    }
    lb_end(&l);
    // A new device gets the full treatment; a retry of one that failed is
    // quicker (it holds up the input loop), and quiet after a few.
    *pfl |= port_enum(di, port, !fails ? HP_POWER_CYCLE | HP_VERBOSE : HP_QUICK | (fails < 3 ? HP_VERBOSE : 0));
    return 0;
}

// The ports of hub di that need looking at: those it reported changed (or all
// of them, for a hub that is polled) and those with a failed device due for
// another try. Then the hub's status endpoint is checked: if it stopped with
// an error and the hub does not answer either, the hub is recovered.
static int hub_rescan(int di) {
    dev_priv *pv = &g_priv[di];
    int n = g_devs[di].nports;
    uint32_t mask = 0;
    if (pv->st_dci) {
        if (pv->st_cc) {                              // the endpoint stopped with an error
            uint32_t st, ch;
            int cc = pv->st_cc;
            if (hub_port_status(di, 1, &st, &ch) < 0) {
                if (++pv->unanswered >= 2) {
                    lbuf l = { .n = 0 };
                    lb_s(&l, "status endpoint: "); lb_s(&l, cc_name(cc));
                    l.b[l.n] = 0;
                    return dev_recover(di, l.b);
                }
                return 0;
            }
            lbuf l = { .n = 0 };
            lb_s(&l, "[HUB] "); lb_path(&l, di); lb_s(&l, ": status endpoint stopped ("); lb_s(&l, cc_name(cc));
            lb_s(&l, ") - restarting it"); lb_end(&l);
            log_news();
            pv->st_cc = 0;
            ep_recover(g_devs[di].slot, pv->st_dci, pv->st_ring, pv->st_enq, pv->st_cyc, 1);
            st_arm(di);
            mask = ~0u;                               // changes may have been missed meanwhile
        }
        mask |= pv->st_bits;
        pv->st_bits = 0;
    } else if (now_us() - pv->polled_t >= 1000000u) {   // polled: every port once a second
        pv->polled_t = now_us();
        mask = ~1u;                                   // (not the hub itself)
    }
    uint32_t now = now_us();
    for (int port = 1; port <= n; port++)
        if (pv->pfail[port] && (int32_t)(now - pv->pnext[port]) >= 0) mask |= 1u << port;
    int fl = 0;
    if (mask & 1) {                                   // the hub itself (power, over-current)
        if (ctrl(di, 0xA0, 0 /*GET_STATUS*/, 0, 0, 4, g_desc) == 0 && (g_desc[2] | g_desc[3])) {
            lbuf l = { .n = 0 };
            lb_s(&l, "[HUB] "); lb_path(&l, di); lb_s(&l, ": hub status ");
            lb_x(&l, (uint32_t)(g_desc[0] | (g_desc[1] << 8)), 4); lb_s(&l, "/");
            lb_x(&l, (uint32_t)(g_desc[2] | (g_desc[3] << 8)), 4);
            lb_end(&l);
            if (g_desc[2] & 1) ctrl(di, 0x20, 1, 0 /*C_HUB_LOCAL_POWER*/, 0, 0, 0);
            if (g_desc[2] & 2) ctrl(di, 0x20, 1, 1 /*C_HUB_OVER_CURRENT*/, 0, 0, 0);
        }
    }
    for (int port = 1; port <= n; port++) {
        if (!(mask & (1u << port))) continue;
        if (!g_devs[di].valid) break;                 // recovered (re-enumerated) meanwhile
        if (port_event(di, port, &fl) < 0) {
            if (++pv->unanswered >= 2) fl |= dev_recover(di, "stopped answering");
            return fl;
        }
        pv->unanswered = 0;
    }
    return fl;
}

int xhci_rescan(void) {
    if (!g_up) return 0;
    int fl = 0;
    // Devices found not working (a HID device whose transfers keep failing).
    for (int di = 0; di < g_dev_n; di++)
        if (g_devs[di].valid && g_priv[di].recover) fl |= dev_recover(di, g_priv[di].recover);
    for (int di = 0; di < g_dev_n; di++)               // new hubs are appended: scanned too
        if (g_devs[di].valid && g_devs[di].is_hub) fl |= hub_rescan(di);
    // A keyboard or pointer that went and came back (recovered): no toasts.
    if ((fl & XHCI_EV_KBD_GONE) && (fl & XHCI_EV_KBD_NEW)) fl &= ~(XHCI_EV_KBD_GONE | XHCI_EV_KBD_NEW);
    if ((fl & XHCI_EV_PTR_GONE) && (fl & XHCI_EV_PTR_NEW)) fl &= ~(XHCI_EV_PTR_GONE | XHCI_EV_PTR_NEW);
    return fl;
}

// --- the event pump ---------------------------------------------------------------
// No doorbells are rung here: every HID ring always has several transfers
// queued (h->depth: each one that completes is replaced), so the controller
// never runs out of work to wait for. (An earlier
// version re-rang every HID endpoint's doorbell after 64 ms of quiet, against a
// lost doorbell. Neither Linux nor RISC OS does that, and behind a hub's TT an
// extra doorbell can make the controller start a new split transaction while
// the hub still holds a pending one - the CrowView's hub dropped off the bus
// exactly when data started to flow after a quiet spell.)
static void xhci_pump(void) {
    trb_t ev;
    while (poll_event(&ev))
        if (TRB_GET_TYPE(ev.control) == TRB_TRANSFER_EVENT) xfer_event(&ev);
    uint32_t now = now_us();
    for (int i = 0; i < MAX_HID; i++) {
        hid_ep *h = &g_hid[i];
        if (!h->used || !h->need_reset) continue;
        // Nothing but errors for a second: resetting the endpoint is not
        // enough. Have the device (or its hub, if that is what died) reset
        // and enumerated again, like Linux's usbhid does.
        if (h->fail_t && now - h->fail_t >= 1000000) {
            h->need_reset = 0;
            g_priv[h->dev].recover = "stopped answering (its transfers keep failing)";   // xhci_rescan does it
            continue;
        }
        if (now - h->reset_t >= 250000) hid_reset(h);   // at most 4 a second
    }
}

// Push the lock LEDs to every keyboard when they change (SET_REPORT, output
// report). A keyboard that refuses three times is not asked again.
static void sync_leds(void) {
    if (!hid_leds_dirty()) return;
    static uint8_t *led;
    if (!led) led = dma_alloc(4, 64);
    led[0] = (uint8_t)hid_leds();
    for (int i = 0; i < MAX_HID; i++) {
        hid_ep *h = &g_hid[i];
        if (!h->used || !h->is_kbd || h->led_fail >= 3) continue;
        if (h->mode == HM_REPORT && h->lay.uses_ids) continue;     // its output report needs an ID
        if (ctrl(h->dev, 0x21, 0x09, 0x0200, (uint16_t)h->iface, 1, led) < 0) h->led_fail++;
    }
    hid_leds_ack();
}

// ===========================================================================
// Public API.
// ===========================================================================
int xhci_kbd_init(uintptr_t mmio_base) {
    cap_base = mmio_base;
    arena_off = 0;
    g_dev_n = 0; g_up = 0; g_booted = 0;
    zero(g_devs, sizeof g_devs); zero(g_priv, sizeof g_priv); zero(g_hid, sizeof g_hid);
    key_head = key_tail = 0;
    ptr_have = ptr_abs_have = 0; ptr_dx = ptr_dy = ptr_wheel = 0;

    // The arena must be non-cacheable so the controller sees our writes.
    mmu_set_noncached(pa(arena), ARENA_SIZE);

    int maxports = xhci_start();
    if (maxports < 0) return 0;
    g_up = 1;
    g_desc  = dma_alloc(64, 64);
    g_cfg   = dma_alloc(CFG_MAX, 64);
    g_rdesc = dma_alloc(RDESC_MAX, 64);

    // Enumerate every connected root port. On the Pi 4 the USB-A ports hang off
    // the onboard hub on root port 1 (USB 2.0); SuperSpeed devices sit directly
    // on root ports 2-5. Hubs are descended recursively.
    for (int port = 1; port <= maxports; port++) {
        uint32_t sc = RD32(op_base + OP_PORTSC(port));
        if (!(sc & PORTSC_CCS)) continue;
        uart_dec("[XHCI] device on root port ", (uint32_t)port);
        if (!port_reset(port, 0)) { uart_puts("[XHCI] port reset failed\n"); continue; }
        int speed = (RD32(op_base + OP_PORTSC(port)) >> 10) & 0xf;
        enum_device(port, 0, speed, 0, -1, 0, 0, 0);
    }

    // All devices are configured; NOW start polling the HID endpoints.
    g_booted = 1;
    for (int i = 0; i < MAX_HID; i++) if (g_hid[i].used) hid_arm(&g_hid[i], g_hid[i].depth);
    uart_dec("[USB] keyboards: ", (uint32_t)hid_count(1));
    uart_dec("[USB] pointers:  ", (uint32_t)hid_count(0));
    return 1;
}

int xhci_kbd_present(void)   { return g_up && hid_count(1) > 0; }
int xhci_mouse_present(void) { return g_up && hid_count(0) > 0; }

int xhci_kbd_getchar(void) {
    if (!g_up) return 0;
    xhci_pump();
    sync_leds();                          // a lock key may have toggled
    int k = key_pop();
    if (!k) k = hid_repeat(now_us());     // held key auto-repeat
    return k;
}

int xhci_mouse_poll(int *btn, int *dx, int *dy, int *wheel) {
    if (!g_up) return 0;
    xhci_pump();
    if (ptr_abs_have) {                   // a tablet / touch screen: where it points
        if (btn)   *btn   = ptr_btn;
        if (dx)    *dx    = ptr_ax;
        if (dy)    *dy    = ptr_ay;
        if (wheel) *wheel = ptr_wheel;
        ptr_abs_have = 0; ptr_wheel = 0;
        return XHCI_PTR_ABS;
    }
    if (!ptr_have) return 0;
    if (btn)   *btn   = ptr_btn;
    if (dx)    *dx    = ptr_dx;
    if (dy)    *dy    = ptr_dy;
    if (wheel) *wheel = ptr_wheel;
    ptr_have = 0; ptr_dx = 0; ptr_dy = 0; ptr_wheel = 0;
    return XHCI_PTR_REL;
}

int xhci_take_log_news(void) {
    // Once the burst of diagnostics (first reports, errors) has been quiet for
    // 2 s, say so once - the kernel then saves the boot log.
    if (!g_log_news || now_us() - g_log_t < 2000000) return 0;
    g_log_news = 0;
    return 1;
}

// --- generic control + bulk transport (mass storage) -----------------------------
void *xhci_dma_alloc(unsigned size, unsigned align) { return dma_alloc(size, align); }

int       xhci_dev_count(void)  { return g_dev_n; }
xhci_dev *xhci_dev_get(int i)   { if (i < 0 || i >= g_dev_n) return 0; return &g_devs[i]; }

int xhci_slot_valid(int slot) { return dev_by_slot(slot) >= 0; }

int xhci_control(int slot, unsigned char bmReqType, unsigned char bReq,
                 unsigned short wValue, unsigned short wIndex,
                 unsigned short wLength, void *buf) {
    int di = dev_by_slot(slot);
    if (di < 0) return -1;
    return ctrl(di, bmReqType, bReq, wValue, wIndex, wLength, buf) < 0 ? -1 : 0;
}

static int ep_addr_dci(int ep_addr) { return (ep_addr & 0x0f) * 2 + ((ep_addr & 0x80) ? 1 : 0); }

int xhci_bulk_config(int slot, int ep_in, int ep_out, int mps) {
    int i = dev_by_slot(slot);
    if (i < 0) return -1;
    dev_priv *p = &g_priv[i];
    int in_dci  = ep_addr_dci(ep_in);
    int out_dci = ep_addr_dci(ep_out);
    int max_dci = p->max_dci;
    if (in_dci > max_dci)  max_dci = in_dci;
    if (out_dci > max_dci) max_dci = out_dci;

    if (!p->in_ring)  p->in_ring  = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
    if (!p->out_ring) p->out_ring = dma_alloc(RING_TRBS * sizeof(trb_t), 64);
    zero(p->in_ring, RING_TRBS * sizeof(trb_t));
    zero(p->out_ring, RING_TRBS * sizeof(trb_t));
    p->in_enq = 0;  p->in_cyc = TRB_CYCLE;  p->in_dci = in_dci;
    p->out_enq = 0; p->out_cyc = TRB_CYCLE; p->out_dci = out_dci;

    uint8_t *ic = p->input_ctx;
    zero(ic, 33 * ctx_size);
    uint32_t *icc = (uint32_t *)ic;
    icc[1] = (1u << 0) | (1u << in_dci) | (1u << out_dci);     // slot + both endpoints
    fill_slot_ctx(i, slot_ctx(ic + ctx_size), max_dci);
    // Bulk IN endpoint: EP Type 6. Bulk OUT: EP Type 2. Interval irrelevant (0).
    uint32_t *epi = ep_ctx(ic + ctx_size, in_dci);
    epi[1] = (6u << 3) | ((uint32_t)mps << 16) | (3u << 1);    // EP type + MPS + CErr=3
    { uint64_t r = pa(p->in_ring) | 1; epi[2] = (uint32_t)r; epi[3] = (uint32_t)(r >> 32); }
    epi[4] = (uint32_t)mps;                                   // average TRB length
    uint32_t *epo = ep_ctx(ic + ctx_size, out_dci);
    epo[1] = (2u << 3) | ((uint32_t)mps << 16) | (3u << 1);
    { uint64_t r = pa(p->out_ring) | 1; epo[2] = (uint32_t)r; epo[3] = (uint32_t)(r >> 32); }
    epo[4] = (uint32_t)mps;

    if (run_command(pa(ic), TRB_TYPE(TRB_CONFIGURE_EP) | ((uint32_t)slot << 24)) < 0) {
        uart_puts("[XHCI] bulk configure EP failed\n"); return -1;
    }
    p->max_dci = max_dci;
    return 0;
}

// Wait for the Transfer Event on (slot, dci), routing HID completions so a report
// arriving mid-transfer is not lost. Returns the completion code and fills
// *residue (bytes NOT transferred); -1 on timeout.
static int bulk_wait(int slot, int dci, int *residue, int timeout_ms) {
    trb_t ev;
    int slices = timeout_ms / 50 + 1;
    for (int t = 0; t < slices; t++) {
        if (!next_event(&ev, 50)) { ring_db(slot, (uint32_t)dci); continue; }
        if (TRB_GET_TYPE(ev.control) != TRB_TRANSFER_EVENT) continue;
        int sid = (ev.control >> 24) & 0xff;
        int eid = (ev.control >> 16) & 0x1f;
        if (sid == slot && eid == dci) {
            if (residue) *residue = ev.status & 0xffffff;
            return COMP_CODE(ev.status);
        }
        xfer_event(&ev);                                     // not ours: keep HID alive
    }
    return -1;
}

// One Normal-TRB TD. Caps at 64 KiB (the SCSI layer loops for more). Completion
// codes: 1 Success, 13 Short Packet (success, shorter), 6 Stall. -> bytes, or
// <0: -1 timeout/error, -2 stall.
static int bulk_xfer(int slot, void *buf, int len, int in, int timeout_ms) {
    int i = dev_by_slot(slot);
    if (i < 0) return -1;
    dev_priv *p = &g_priv[i];
    trb_t *ring; uint32_t *enq; uint32_t *cyc; int dci;
    if (in)  { ring = p->in_ring;  enq = &p->in_enq;  cyc = &p->in_cyc;  dci = p->in_dci;  }
    else     { ring = p->out_ring; enq = &p->out_enq; cyc = &p->out_cyc; dci = p->out_dci; }
    if (!ring) return -1;

    ring_push(ring, enq, cyc, pa(buf), (uint32_t)len, TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    dsb();
    ring_db(slot, (uint32_t)dci);

    int resid = 0;
    int cc = bulk_wait(slot, dci, &resid, timeout_ms);
    if (cc < 0) return -1;                                    // timeout
    if (cc == CC_STALL) return -2;                            // stall
    if (cc != CC_SUCCESS && cc != CC_SHORT) { uart_hex("[XHCI] bulk cc ", (uint32_t)cc); return -1; }
    return len - resid;                                       // short packet -> fewer bytes
}

int xhci_bulk_in (int slot, void *buf, int len, int timeout_ms)       { return bulk_xfer(slot, buf, len, 1, timeout_ms); }
int xhci_bulk_out(int slot, const void *buf, int len, int timeout_ms) { return bulk_xfer(slot, (void *)buf, len, 0, timeout_ms); }

int xhci_ep_reset(int slot, int ep_addr) {
    int i = dev_by_slot(slot);
    if (i < 0) return -1;
    dev_priv *p = &g_priv[i];
    int dci = ep_addr_dci(ep_addr);
    if      (dci == p->in_dci)  ep_recover(slot, dci, p->in_ring,  p->in_enq,  p->in_cyc,  1);
    else if (dci == p->out_dci) ep_recover(slot, dci, p->out_ring, p->out_enq, p->out_cyc, 1);
    else return -1;
    ctrl(i, 0x02, 1 /*CLEAR_FEATURE*/, 0 /*ENDPOINT_HALT*/, (uint16_t)ep_addr, 0, 0);
    return 0;
}

// --- the device tree, for the boot log -----------------------------------------------
void xhci_selftest(void) {
    uart_puts("[USB] device tree:\n");
    for (int i = 0; i < g_dev_n; i++) {
        xhci_dev *d = &g_devs[i];
        if (!d->valid) continue;
        lbuf l = { .n = 0 };
        lb_s(&l, "[USB]   ");
        for (int k = 0; k < d->depth; k++) lb_s(&l, "  ");
        lb_path(&l, i); lb_s(&l, " "); lb_s(&l, speed_name(d->speed)); lb_s(&l, " ");
        lb_x(&l, d->vid, 4); lb_s(&l, ":"); lb_x(&l, d->pid, 4);
        if (d->is_hub) { lb_s(&l, " hub, "); lb_d(&l, (uint32_t)d->nports); lb_s(&l, " ports"); }
        else { lb_s(&l, " class "); lb_x(&l, d->cls, 2); lb_x(&l, d->subcls, 2); lb_x(&l, d->proto, 2); }
        for (int h = 0; h < MAX_HID; h++) {
            if (!g_hid[h].used || g_hid[h].dev != i) continue;
            lb_s(&l, g_hid[h].is_kbd ? " [keyboard" : " [");
            if (g_hid[h].is_kbd && g_hid[h].is_ptr) lb_s(&l, "+");
            if (g_hid[h].is_ptr) lb_s(&l, "pointer");
            lb_s(&l, "]");
        }
        if (d->cls == 0x08 && d->subcls == 0x06 && d->proto == 0x50) lb_s(&l, " [mass storage]");
        lb_end(&l);
    }
}
