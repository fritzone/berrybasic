#ifndef TERM_H
#define TERM_H

#include <stdint.h>

// ---------------------------------------------------------------------------
// The console (drivers/term.c) and the platform layer underneath it.
//
// term.c implements console.h and gfx.h - the text terminal, line editor, VDU
// driver, BBC graphics, sprites, mouse pointer and F12 overlay - on top of a
// plain 32bpp framebuffer in memory. It is compiled unchanged into both the
// bare-metal Pi kernel and the SDL2 desktop host, so whatever a program draws
// looks the same on both. Each platform supplies the plat_* functions below
// (kernel/kernel.c on the Pi, host/sdl_host.c on the desktop) plus
// con_micros() from console.h.
// ---------------------------------------------------------------------------

// --- provided by term.c, for the platform layer -----------------------------

// Hand the console a freshly (re)allocated w x h framebuffer: 32bpp, `pitch`
// bytes per row, pixels 0xAABBGGRR (red in the low byte). Called from
// plat_fb_configure.
void term_fb_attach(uint32_t *fb, uint32_t w, uint32_t h, uint32_t pitch);
// Boot: configure the display at w x h (via plat_fb_configure) and remember it
// as the resolution SCREEN restores to. Returns 1 on success.
int  term_init_display(uint32_t w, uint32_t h);
int  term_ready(void);                     // 1 once a framebuffer is attached
void term_show_logo(int on);               // let con_splash draw the boot logo
void term_putchar(char c);                 // raw terminal output (no serial mirror)
void term_puts(const char *s);
void term_toast_show(const char *msg, int good);   // ~3.5 s corner notification
void term_panic_screen(void);              // black screen, white cursor at home

// --- provided by the platform -----------------------------------------------

// (Re)allocate the framebuffer at w x h and pass it to term_fb_attach. The
// platform may grant a different size (term_fb_attach gets the real one).
// Returns 1 on success, 0 on failure (the old framebuffer stays in use).
int  plat_fb_configure(uint32_t w, uint32_t h);

// Next key from the keyboard, already decoded (Latin-1 character or a KEY_*
// code from usb_hid.h), or 0 if none is pending. Never blocks.
int  plat_pollkey(void);
// 1 when a real keyboard (one that reports held keys and modifiers through the
// shared HID decoder) is present; 0 for a character-only serial terminal.
int  plat_kbd_present(void);

// Mouse. plat_mouse_poll returns 0 when there is no new report, otherwise fills
// *btn (bit0 left, bit1 right, bit2 middle) and either a relative movement in
// *dx/*dy (returns PLAT_MOUSE_REL) or an absolute framebuffer position in
// *dx/*dy (returns PLAT_MOUSE_ABS).
#define PLAT_MOUSE_REL 1
#define PLAT_MOUSE_ABS 2
int  plat_mouse_present(void);
int  plat_mouse_poll(int *btn, int *dx, int *dy);

// Serial mirror of console output (the Pi's UART). May be a no-op.
void plat_serial_putc(char c);
void plat_serial_puts(const char *s);

// Called from the console's input-wait loops: periodic housekeeping (the Pi
// polls for USB hot-plug here) ...
void plat_idle_tick(void);
// ... and, only while genuinely blocked waiting for a key, a chance to yield the
// CPU (the desktop host sleeps briefly; bare metal just keeps spinning).
void plat_idle_wait(void);

#endif
