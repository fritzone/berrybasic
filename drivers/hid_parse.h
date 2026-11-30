#ifndef HID_PARSE_H
#define HID_PARSE_H

#include <stdint.h>

// ---------------------------------------------------------------------------
// HID report descriptor parser, for devices that only speak the HID *report*
// protocol: touchpads, tablets, touch screens, and keyboards or mice whose
// reports are not in the fixed "boot" format (report IDs, 16-bit axes, an
// N-key-rollover bitmap...). A boot keyboard/mouse needs none of this.
//
// The parser finds where the fields we use sit in an input report - buttons,
// X, Y, wheel and touch for a pointer; modifiers and keys for a keyboard - and
// the decoders below read them out of a received report. Pure C, no hardware:
// shared by the USB drivers and the host unit test (drivers/test/hid).
// ---------------------------------------------------------------------------

// One input field: where it sits in the report body (after the report ID
// byte, when the device uses report IDs) and how to read it.
typedef struct {
    uint16_t off;           // bit offset
    uint8_t  size;          // bits (1..32)
    uint8_t  present;
    uint8_t  sign;          // logical minimum < 0: sign-extend
    uint8_t  rel;           // relative value (motion) rather than absolute
    int32_t  lmin, lmax;    // logical range
} hid_field;

#define HID_PTR_NONE 0
#define HID_PTR_REL  1      // mouse, or a touchpad in its default mouse mode
#define HID_PTR_ABS  2      // tablet, touch screen: an absolute screen position
#define HID_PTR_PAD  3      // touchpad digitizer: absolute finger positions,
                            //   turned into relative motion (hid_pad_motion)

typedef struct {
    int       kind;         // HID_PTR_*
    int       report_id;    // the input report carrying it (0 = no IDs)
    hid_field btn[3];       // left, right, middle
    hid_field x, y, wheel;
    hid_field tip;          // digitizer: a finger/pen is touching
} hid_ptr_layout;

typedef struct {
    int       present;
    int       report_id;
    hid_field mod[8];       // Left Ctrl .. Right GUI (usages E0..E7)
    hid_field keys;         // key array: `nkeys` entries of keys.size bits
    int       nkeys;
    int       keys_umin;    // usage of the array value keys.lmin
    hid_field bits;         // N-key-rollover bitmap: one bit per usage ...
    int       nbits;        // ... `nbits` of them,
    int       bits_umin;    // ... starting at this usage
} hid_kbd_layout;

typedef struct {
    int            uses_ids;    // every report starts with a report ID byte
    hid_ptr_layout ptr;
    hid_kbd_layout kbd;
} hid_layout;

// Parse a report descriptor. Returns 1 if it describes a pointer and/or a
// keyboard we can decode, 0 otherwise (*out is filled either way).
int hid_parse(const uint8_t *desc, int len, hid_layout *out);

// One decoded pointer report. For HID_PTR_REL, x/y are motion deltas; for
// HID_PTR_ABS and HID_PTR_PAD they are positions scaled to 0..65535.
typedef struct { int btn, x, y, wheel, touch; } hid_ptr_report;

// Decode an input report as the pointer / the keyboard. Return 1 if the report
// is that one (right report ID, long enough), 0 if it belongs to something else.
// The keyboard decoder converts to the 8-byte boot format (modifiers, 0, up to
// six key usages), so it feeds the same key decoder as a boot keyboard.
int hid_decode_ptr(const hid_layout *L, const uint8_t *rep, int len, hid_ptr_report *out);
int hid_decode_kbd(const hid_layout *L, const uint8_t *rep, int len, uint8_t boot[8]);

// Touchpad digitizer -> relative motion: while a finger touches, report how
// far it moved since the previous report (in screen pixels); lifting it ends
// the stroke, so the next touch does not jump.
typedef struct { int touching, px, py, fx, fy; } hid_pad_state;
void hid_pad_motion(hid_pad_state *s, const hid_ptr_report *r, int *dx, int *dy);

// A one-line summary of what was found, for the log.
void hid_layout_describe(const hid_layout *L, char *out, int max);

#endif
