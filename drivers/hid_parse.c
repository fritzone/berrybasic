#include "hid_parse.h"

// ---------------------------------------------------------------------------
// HID report descriptor parser (see hid_parse.h).
//
// A report descriptor is a byte-coded program: "global" items set state that
// persists (usage page, logical range, report size/count/ID), "local" items set
// state for the next main item only (usages), and each Input main item declares
// report_count fields of report_size bits at the current bit position of the
// current report. Collections group fields; the outermost Application
// collection says what a field is for (a Mouse, a Keyboard, a Touch Pad...).
//
// We walk it once, tracking the bit position of every input report, and record
// the first occurrence of each field we care about. Pointer fields are recorded
// per kind of application, then the best is chosen: a Mouse/Pointer collection
// (what a touchpad reports in its default mode) beats a touch pad digitizer,
// which beats a touch screen / pen.
// ---------------------------------------------------------------------------

#define UP_GD          0x01u            // Generic Desktop
#define UP_KEYBOARD    0x07u
#define UP_BUTTON      0x09u
#define UP_DIGITIZER   0x0Du
#define U(page, id)    (((uint32_t)(page) << 16) | (id))

#define APP_POINTER    U(UP_GD, 0x01)
#define APP_MOUSE      U(UP_GD, 0x02)
#define APP_KEYBOARD   U(UP_GD, 0x06)
#define APP_KEYPAD     U(UP_GD, 0x07)
#define APP_DIGITIZER  U(UP_DIGITIZER, 0x01)
#define APP_PEN        U(UP_DIGITIZER, 0x02)
#define APP_TOUCHSCR   U(UP_DIGITIZER, 0x04)
#define APP_TOUCHPAD   U(UP_DIGITIZER, 0x05)

#define USE_X          U(UP_GD, 0x30)
#define USE_Y          U(UP_GD, 0x31)
#define USE_WHEEL      U(UP_GD, 0x38)
#define USE_TIP        U(UP_DIGITIZER, 0x42)

#define MAX_USAGES     32
#define MAX_PUSH       4

typedef struct {
    uint32_t page;
    int32_t  lmin, lmax;
    uint32_t rsize, rcount, rid;
} gstate;

// A pointer candidate, one per kind of application collection.
typedef struct { hid_ptr_layout l; int rid_set; } ptr_cand;

static void zero(void *p, int n) { uint8_t *b = (uint8_t *)p; while (n-- > 0) *b++ = 0; }

static void set_field(hid_field *f, uint32_t off, uint32_t size, const gstate *g, int rel) {
    f->off = (uint16_t)off; f->size = (uint8_t)size; f->present = 1;
    f->lmin = g->lmin; f->lmax = g->lmax;
    f->sign = g->lmin < 0; f->rel = (uint8_t)rel;
}

// Record one variable input field in a pointer candidate, if it is one we use
// and belongs to the candidate's report.
static void ptr_field(ptr_cand *c, uint32_t usage, uint32_t off, uint32_t size,
                      const gstate *g, int rel) {
    hid_field *f = 0;
    if ((usage >> 16) == UP_BUTTON && (usage & 0xFFFF) >= 1 && (usage & 0xFFFF) <= 3)
        f = &c->l.btn[(usage & 0xFFFF) - 1];
    else if (usage == USE_X)     f = &c->l.x;
    else if (usage == USE_Y)     f = &c->l.y;
    else if (usage == USE_WHEEL) f = &c->l.wheel;
    else if (usage == USE_TIP)   f = &c->l.tip;
    if (!f || f->present) return;                   // not ours, or the first one wins
    if (c->rid_set && c->l.report_id != (int)g->rid) return;   // another report
    if (!c->rid_set) { c->rid_set = 1; c->l.report_id = (int)g->rid; }
    set_field(f, off, size, g, rel);
}

int hid_parse(const uint8_t *d, int len, hid_layout *L) {
    static uint16_t bitpos[256];                    // input bit position per report ID
    zero(L, sizeof *L);
    zero(bitpos, sizeof bitpos);

    gstate g, gstack[MAX_PUSH];
    zero(&g, sizeof g);
    int gsp = 0;
    uint32_t usages[MAX_USAGES]; int nus = 0;
    uint32_t umin = 0, umax = 0; int have_min = 0, have_max = 0;
    int depth = 0, app_depth = 0;
    uint32_t app = 0;                               // current Application collection
    ptr_cand mouse, pad, scr;
    zero(&mouse, sizeof mouse); zero(&pad, sizeof pad); zero(&scr, sizeof scr);
    int kbd_rid_set = 0;

    for (int i = 0; i < len; ) {
        uint8_t b = d[i];
        if (b == 0xFE) {                            // long item: skip it
            if (i + 1 >= len) break;
            i += 3 + d[i + 1];
            continue;
        }
        int size = b & 3; if (size == 3) size = 4;
        int type = (b >> 2) & 3, tag = b >> 4;
        if (i + 1 + size > len) break;
        uint32_t u = 0;
        for (int k = 0; k < size; k++) u |= (uint32_t)d[i + 1 + k] << (8 * k);
        int32_t s = (int32_t)u;                     // sign-extended value
        if (size == 1) s = (int8_t)u; else if (size == 2) s = (int16_t)u;
        i += 1 + size;

        if (type == 1) {                            // --- global
            switch (tag) {
                case 0x0: g.page = u; break;
                case 0x1: g.lmin = s; break;
                case 0x2: g.lmax = (g.lmin < 0) ? s : (int32_t)u; break;
                case 0x7: g.rsize = u; break;
                case 0x8: g.rid = u & 0xFF; L->uses_ids = 1; break;
                case 0x9: g.rcount = u; break;
                case 0xA: if (gsp < MAX_PUSH) gstack[gsp++] = g; break;
                case 0xB: if (gsp > 0) g = gstack[--gsp]; break;
            }
            continue;
        }
        if (type == 2) {                            // --- local
            uint32_t full = (size == 4) ? u : U(g.page, u & 0xFFFF);
            switch (tag) {
                case 0x0: if (nus < MAX_USAGES) usages[nus++] = full; break;
                case 0x1: umin = full; have_min = 1; break;
                case 0x2: umax = full; have_max = 1; break;
            }
            continue;
        }
        if (type != 0) continue;                    // reserved

        // --- main item
        if (tag == 0xA) {                           // Collection
            depth++;
            uint32_t cu = nus ? usages[0] : (have_min ? umin : 0);
            if (u == 1 && !app) { app = cu; app_depth = depth; }   // Application
        } else if (tag == 0xC) {                    // End Collection
            if (depth == app_depth) { app = 0; app_depth = 0; }
            if (depth > 0) depth--;
        } else if (tag == 0x8 && g.rsize && g.rsize <= 32) {   // Input
            uint32_t base = bitpos[g.rid], total = g.rsize * g.rcount;
            int constant = u & 1, variable = (u >> 1) & 1, rel = (u >> 2) & 1;
            if (!constant && total) {
                ptr_cand *c = (app == APP_MOUSE || app == APP_POINTER) ? &mouse
                            : (app == APP_TOUCHPAD) ? &pad
                            : (app == APP_TOUCHSCR || app == APP_PEN || app == APP_DIGITIZER) ? &scr : 0;
                int kbd = (app == APP_KEYBOARD || app == APP_KEYPAD);
                hid_kbd_layout *K = &L->kbd;
                if (variable) {
                    int bitmap_done = 0;
                    for (uint32_t k = 0; k < g.rcount; k++) {
                        uint32_t usage = nus ? usages[k < (uint32_t)nus ? k : (uint32_t)nus - 1]
                                       : have_min ? umin + k : 0;
                        if (have_min && have_max && !nus && usage > umax) usage = umax;
                        uint32_t off = base + k * g.rsize;
                        if (c) ptr_field(c, usage, off, g.rsize, &g, rel);
                        if (!kbd || (usage >> 16) != UP_KEYBOARD || g.rsize != 1) continue;
                        if (kbd_rid_set && K->report_id != (int)g.rid) continue;
                        uint32_t id = usage & 0xFFFF;
                        if (id >= 0xE0 && id <= 0xE7) {
                            if (!K->mod[id - 0xE0].present) set_field(&K->mod[id - 0xE0], off, 1, &g, 0);
                        } else if (!bitmap_done && !K->bits.present) {
                            // An N-key-rollover bitmap: one bit per key usage. The
                            // rest of this item continues it, so record it whole.
                            set_field(&K->bits, off, 1, &g, 0);
                            K->bits_umin = (int)id;
                            K->nbits = (int)(g.rcount - k);
                            bitmap_done = 1;
                        }
                        if (!kbd_rid_set) { kbd_rid_set = 1; K->report_id = (int)g.rid; }
                    }
                } else if (kbd && !K->keys.present) {
                    uint32_t page = have_min ? (umin >> 16) : g.page;
                    if (page == UP_KEYBOARD && (!kbd_rid_set || K->report_id == (int)g.rid)) {
                        set_field(&K->keys, base, g.rsize, &g, 0);
                        K->nkeys = (int)g.rcount;
                        K->keys_umin = have_min ? (int)(umin & 0xFFFF) : 0;
                        if (!kbd_rid_set) { kbd_rid_set = 1; K->report_id = (int)g.rid; }
                    }
                }
            }
            uint32_t np = base + total;
            bitpos[g.rid] = (uint16_t)(np > 0xFFFF ? 0xFFFF : np);
        }
        // Every main item ends the local state.
        nus = 0; have_min = have_max = 0; umin = umax = 0;
    }

    // Choose the pointer: a Mouse/Pointer collection (a touchpad's default
    // mode is one) over a touch pad digitizer over a touch screen / pen.
    ptr_cand *best = 0;
    if (mouse.l.x.present && mouse.l.y.present)    best = &mouse;
    else if (pad.l.x.present && pad.l.y.present)   best = &pad;
    else if (scr.l.x.present && scr.l.y.present)   best = &scr;
    if (best) {
        L->ptr = best->l;
        if (best == &mouse)    L->ptr.kind = best->l.x.rel ? HID_PTR_REL : HID_PTR_ABS;
        else if (best == &pad) L->ptr.kind = best->l.x.rel ? HID_PTR_REL : HID_PTR_PAD;
        else                   L->ptr.kind = HID_PTR_ABS;
    }
    L->kbd.present = L->kbd.keys.present || L->kbd.bits.present;
    if (!L->kbd.present) zero(&L->kbd, sizeof L->kbd);
    return L->ptr.kind != HID_PTR_NONE || L->kbd.present;
}

// --- decoding ---------------------------------------------------------------------
static uint32_t get_bits(const uint8_t *p, int n, int off, int size) {
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        int bit = off + i;
        if ((bit >> 3) >= n) break;
        if ((p[bit >> 3] >> (bit & 7)) & 1) v |= 1u << i;
    }
    return v;
}

static int32_t field_val(const hid_field *f, const uint8_t *p, int n) {
    uint32_t v = get_bits(p, n, f->off, f->size);
    if (f->sign && f->size < 32 && ((v >> (f->size - 1)) & 1)) v |= ~0u << f->size;
    return (int32_t)v;
}

static int field_fits(const hid_field *f, int n) { return f->present && (int)(f->off + f->size) <= n * 8; }

static int scale16(const hid_field *f, int32_t v) {          // logical range -> 0..65535
    int64_t span = (int64_t)f->lmax - f->lmin;
    if (span <= 0) return 0;
    int64_t r = ((int64_t)v - f->lmin) * 65535 / span;
    return r < 0 ? 0 : r > 65535 ? 65535 : (int)r;
}

// Strip the report ID byte; 0 if this report is not the wanted one.
static const uint8_t *body(const hid_layout *L, int rid, const uint8_t *rep, int *len) {
    if (!L->uses_ids) return rep;
    if (*len < 1 || rep[0] != rid) return 0;
    (*len)--;
    return rep + 1;
}

int hid_decode_ptr(const hid_layout *L, const uint8_t *rep, int len, hid_ptr_report *o) {
    const hid_ptr_layout *P = &L->ptr;
    if (P->kind == HID_PTR_NONE) return 0;
    const uint8_t *b = body(L, P->report_id, rep, &len);
    if (!b || !field_fits(&P->x, len) || !field_fits(&P->y, len)) return 0;
    o->btn = 0;
    for (int i = 0; i < 3; i++)
        if (field_fits(&P->btn[i], len) && field_val(&P->btn[i], b, len)) o->btn |= 1 << i;
    int32_t x = field_val(&P->x, b, len), y = field_val(&P->y, b, len);
    if (P->kind == HID_PTR_REL) { o->x = x; o->y = y; }
    else { o->x = scale16(&P->x, x); o->y = scale16(&P->y, y); }
    o->wheel = (field_fits(&P->wheel, len) && P->wheel.rel) ? field_val(&P->wheel, b, len) : 0;
    o->touch = field_fits(&P->tip, len) ? field_val(&P->tip, b, len) != 0 : 1;
    if (P->kind == HID_PTR_ABS && P->tip.present && o->touch) o->btn |= 1;   // touch = click
    return 1;
}

int hid_decode_kbd(const hid_layout *L, const uint8_t *rep, int len, uint8_t boot[8]) {
    const hid_kbd_layout *K = &L->kbd;
    if (!K->present) return 0;
    const uint8_t *b = body(L, K->report_id, rep, &len);
    if (!b) return 0;
    for (int i = 0; i < 8; i++) boot[i] = 0;
    int nk = 2;
    for (int i = 0; i < 8; i++)
        if (field_fits(&K->mod[i], len) && field_val(&K->mod[i], b, len)) boot[0] |= (uint8_t)(1 << i);
    for (int i = 0; i < K->nkeys; i++) {
        hid_field f = K->keys;
        f.off = (uint16_t)(K->keys.off + i * K->keys.size);
        if (!field_fits(&f, len)) break;
        int32_t v = field_val(&f, b, len);
        if (v < K->keys.lmin || v > K->keys.lmax) continue;
        int usage = K->keys_umin + (v - K->keys.lmin);
        if (usage == 1) return 0;                   // ErrorRollOver: too many keys, ignore
        if (usage >= 0xE0 && usage <= 0xE7) { boot[0] |= (uint8_t)(1 << (usage - 0xE0)); continue; }
        if (usage >= 4 && nk < 8) boot[nk++] = (uint8_t)usage;
    }
    for (int i = 0; i < K->nbits; i++) {
        hid_field f = K->bits;
        f.off = (uint16_t)(K->bits.off + i);
        if (!field_fits(&f, len)) break;
        if (!field_val(&f, b, len)) continue;
        int usage = K->bits_umin + i;
        if (usage >= 0xE0 && usage <= 0xE7) boot[0] |= (uint8_t)(1 << (usage - 0xE0));
        else if (usage >= 4 && usage <= 0xFF && nk < 8) boot[nk++] = (uint8_t)usage;
    }
    return 1;
}

// A full swipe across the pad moves the pointer this many pixels.
#define PAD_SPAN_PX 1200

void hid_pad_motion(hid_pad_state *s, const hid_ptr_report *r, int *dx, int *dy) {
    *dx = *dy = 0;
    if (!r->touch) { s->touching = 0; return; }
    if (!s->touching) {                             // a new stroke: no jump
        s->touching = 1; s->px = r->x; s->py = r->y; s->fx = s->fy = 0;
        return;
    }
    // Scale 0..65535 to PAD_SPAN_PX, keeping the remainder so slow motion adds up.
    int ax = (r->x - s->px) * PAD_SPAN_PX + s->fx;
    int ay = (r->y - s->py) * PAD_SPAN_PX + s->fy;
    *dx = ax / 65536; s->fx = ax - *dx * 65536;
    *dy = ay / 65536; s->fy = ay - *dy * 65536;
    s->px = r->x; s->py = r->y;
}

// --- log summary -------------------------------------------------------------------
typedef struct { char *p; int n, max; } sbuf;
static void sb_s(sbuf *b, const char *s) { while (*s && b->n < b->max - 1) b->p[b->n++] = *s++; b->p[b->n] = 0; }
static void sb_d(sbuf *b, int v) {
    char t[12]; int k = 0; unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
    if (v < 0) sb_s(b, "-");
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    char r[12]; int j = 0; while (k) r[j++] = t[--k]; r[j] = 0;
    sb_s(b, r);
}
static void sb_f(sbuf *b, const char *name, const hid_field *f) {
    if (!f->present) return;
    sb_s(b, " "); sb_s(b, name); sb_s(b, " "); sb_d(b, f->size); sb_s(b, "b@"); sb_d(b, f->off);
    if (f->sign) sb_s(b, "s");
}

void hid_layout_describe(const hid_layout *L, char *out, int max) {
    sbuf b = { out, 0, max };
    if (max > 0) out[0] = 0;
    static const char *kind[] = { "none", "relative", "absolute", "touchpad" };
    if (L->ptr.kind) {
        sb_s(&b, "pointer "); sb_s(&b, kind[L->ptr.kind]);
        if (L->uses_ids) { sb_s(&b, " id "); sb_d(&b, L->ptr.report_id); }
        sb_s(&b, ":");
        int nb = 0; for (int i = 0; i < 3; i++) nb += L->ptr.btn[i].present;
        sb_s(&b, " buttons "); sb_d(&b, nb);
        sb_f(&b, "X", &L->ptr.x); sb_f(&b, "Y", &L->ptr.y);
        sb_f(&b, "wheel", &L->ptr.wheel); sb_f(&b, "tip", &L->ptr.tip);
    }
    if (L->kbd.present) {
        if (L->ptr.kind) sb_s(&b, " | ");
        sb_s(&b, "keyboard");
        if (L->uses_ids) { sb_s(&b, " id "); sb_d(&b, L->kbd.report_id); }
        sb_s(&b, ":");
        int nm = 0; for (int i = 0; i < 8; i++) nm += L->kbd.mod[i].present;
        sb_s(&b, " modifiers "); sb_d(&b, nm);
        if (L->kbd.keys.present) { sb_s(&b, ", "); sb_d(&b, L->kbd.nkeys); sb_s(&b, " keys"); }
        if (L->kbd.bits.present) { sb_s(&b, ", bitmap of "); sb_d(&b, L->kbd.nbits); }
    }
    if (!L->ptr.kind && !L->kbd.present) sb_s(&b, "no pointer or keyboard");
}
