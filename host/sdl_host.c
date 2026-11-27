// SDL2 desktop host: BerryBasiC with real text and graphics on Linux.
//
//   make sdl && ./build/basic_sdl [-s] [program.bas]
//
// This is the platform layer under drivers/term.c - the very same console,
// VDU driver and graphics code the Pi kernel runs - so a program looks and
// behaves the same here as on the hardware: same resolution, same font, same
// colours, same MODE 1 / MODE 2 coordinates. Only the bottom layer differs:
//
//   * framebuffer  a plain block of memory (0xAABBGGRR pixels, exactly the Pi's
//                  layout) that the main thread copies to an SDL window ~60
//                  times a second - like the Pi's display controller scanning
//                  out its framebuffer, so a program never has to "present".
//   * keyboard     SDL scancodes ARE USB HID usage codes, so key events are
//                  turned back into 8-byte HID boot reports and fed through the
//                  same decoder (drivers/usb_hid.c) as a USB keyboard on the Pi:
//                  identical layouts (KEYBOARD), auto-repeat and held-key state.
//   * mouse        absolute window position, scaled to framebuffer pixels.
//   * timer        CLOCK_MONOTONIC.
//
// The interpreter runs on its own thread (it is a blocking REPL, like on the
// Pi); the main thread owns the window, pumps events and renders.
//
// Keys handled by the window rather than passed to BASIC: Alt+Enter toggles
// fullscreen. Closing the window quits. -s mirrors console output to stdout
// (the Pi mirrors it to the serial port).
//
// Given a program, basic_sdl makes the program's directory the current one (so
// the files it loads by relative name - images, fonts, data - are found next to
// it) and LOADs and RUNs it after the banner, then leaves you at the prompt.

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "term.h"
#include "console.h"
#include "graphics.h"
#include "usb_hid.h"
#include "basic.h"
#include "buildconfig.h"

#ifndef FB_WIDTH
#define FB_WIDTH  CFG_FB_WIDTH
#endif
#ifndef FB_HEIGHT
#define FB_HEIGHT CFG_FB_HEIGHT
#endif

// ---------------------------------------------------------------------------
// Shared state between the interpreter thread and the main (render) thread.
// ---------------------------------------------------------------------------

// The framebuffer the main thread scans out. The interpreter draws into it
// without locking (as on the Pi, a frame may be shown mid-draw; use BUFFER ON +
// FLIP for tear-free animation); the lock only guards swapping the buffer itself
// when SCREEN changes the resolution.
static SDL_mutex *g_fb_lock;
static uint32_t  *g_fb;
static int        g_fb_w, g_fb_h;
static int        g_fb_gen;          // bumped on every reallocation

// Keyboard: HID boot reports queued by the main thread, consumed by plat_pollkey.
#define KQ_LEN 256
static SDL_mutex *g_kq_lock;
static uint8_t    g_kq[KQ_LEN][8];
static int        g_kq_head, g_kq_tail;

// Mouse, in framebuffer pixels (written by the main thread).
static SDL_atomic_t g_mx, g_my, g_mb;

static int g_serial = 0;             // -s: mirror console output to stdout
static const char *g_program = NULL; // program to LOAD + RUN at startup (its base name)

// ---------------------------------------------------------------------------
// Platform layer for drivers/term.c (see term.h)
// ---------------------------------------------------------------------------

unsigned long long con_micros(void) {
    static struct timespec t0;
    static int init = 0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!init) { t0 = t; init = 1; }
    return (unsigned long long)(t.tv_sec - t0.tv_sec) * 1000000ull +
           (unsigned long long)((t.tv_nsec - t0.tv_nsec) / 1000);
}

int plat_fb_configure(uint32_t w, uint32_t h) {
    uint32_t *nb = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
    if (!nb) return 0;
    for (size_t i = 0; i < (size_t)w * h; i++) nb[i] = COLOR_BLACK;
    term_fb_attach(nb, w, h, w * 4);          // the console draws into the new buffer
    SDL_LockMutex(g_fb_lock);
    uint32_t *old = g_fb;
    g_fb = nb; g_fb_w = (int)w; g_fb_h = (int)h; g_fb_gen++;
    SDL_UnlockMutex(g_fb_lock);
    free(old);                                // nothing can be reading it any more
    return 1;
}

int plat_pollkey(void) {
    uint32_t now = (uint32_t)con_micros();
    static uint8_t prev[8];
    uint8_t rep[8];
    int got = 0;
    SDL_LockMutex(g_kq_lock);
    if (g_kq_tail != g_kq_head) {
        memcpy(rep, g_kq[g_kq_tail], 8);
        g_kq_tail = (g_kq_tail + 1) % KQ_LEN;
        got = 1;
    }
    SDL_UnlockMutex(g_kq_lock);
    // Exactly what the Pi's USB keyboard poll does with a report (or a NAK).
    if (!got) return hid_repeat(now);
    int k = hid_report_key(rep, prev, now);
    if (!k) k = hid_repeat(now);
    return k;
}

int plat_kbd_present(void)   { return 1; }
int plat_mouse_present(void) { return 1; }

int plat_mouse_poll(int *btn, int *dx, int *dy) {
    *btn = SDL_AtomicGet(&g_mb);
    *dx  = SDL_AtomicGet(&g_mx);
    *dy  = SDL_AtomicGet(&g_my);
    return PLAT_MOUSE_ABS;
}

void plat_serial_putc(char c)        { if (g_serial) { putchar(c); if (c == '\n') fflush(stdout); } }
void plat_serial_puts(const char *s) { if (g_serial) { fputs(s, stdout); fflush(stdout); } }
void plat_idle_tick(void)            { }
void plat_idle_wait(void)            { SDL_Delay(1); }   // blocked on input: don't burn a core

// ---------------------------------------------------------------------------
// Keyboard: SDL key events -> HID boot reports
// ---------------------------------------------------------------------------

static uint8_t g_mods;               // HID modifier byte (bit n = scancode 0xE0+n)
static uint8_t g_held[6];            // held non-modifier usages, in press order
static int     g_nheld;

static void kq_push_report(void) {
    uint8_t rep[8] = { g_mods, 0 };
    for (int i = 0; i < g_nheld; i++) rep[2 + i] = g_held[i];
    SDL_LockMutex(g_kq_lock);
    int next = (g_kq_head + 1) % KQ_LEN;
    if (next != g_kq_tail) {                  // full: drop (the program isn't reading)
        memcpy(g_kq[g_kq_head], rep, 8);
        g_kq_head = next;
    }
    SDL_UnlockMutex(g_kq_lock);
}

static void key_event(SDL_Scancode sc, int down) {
    if (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI) {    // 0xE0..0xE7
        uint8_t bit = (uint8_t)(1u << (sc - SDL_SCANCODE_LCTRL));
        uint8_t m = down ? (uint8_t)(g_mods | bit) : (uint8_t)(g_mods & ~bit);
        if (m == g_mods) return;
        g_mods = m;
    } else {
        if (sc <= 0 || sc > 0xFF) return;     // not representable in a boot report
        int at = -1;
        for (int i = 0; i < g_nheld; i++) if (g_held[i] == sc) at = i;
        if (down) {
            if (at >= 0) return;              // already held (SDL repeat filtered anyway)
            if (g_nheld == 6) {               // rollover: forget the oldest
                memmove(g_held, g_held + 1, 5); g_nheld = 5;
            }
            g_held[g_nheld++] = (uint8_t)sc;
        } else {
            if (at < 0) return;
            memmove(g_held + at, g_held + at + 1, (size_t)(g_nheld - at - 1));
            g_nheld--;
        }
    }
    kq_push_report();
}

static void keys_release_all(void) {          // focus lost: nothing stays stuck down
    if (!g_mods && !g_nheld) return;
    g_mods = 0; g_nheld = 0;
    kq_push_report();
}

// ---------------------------------------------------------------------------
// The interpreter thread
// ---------------------------------------------------------------------------

static int interp_main(void *arg) {
    (void)arg;
    if (!term_init_display(FB_WIDTH, FB_HEIGHT)) {
        fprintf(stderr, "basic_sdl: cannot allocate a %dx%d framebuffer\n", FB_WIDTH, FB_HEIGHT);
    } else {
        cleardevice();
    }
    hid_set_layout(CFG_KBD_LAYOUT);           // same default layout as the Pi build
    term_show_logo(1);                        // boot splash, as on the Pi
    basic_init();
    if (g_program) basic_autorun(g_program);
    basic_repl();
    SDL_Event q; q.type = SDL_QUIT;           // the REPL only returns at end of input
    SDL_PushEvent(&q);
    return 0;
}

// ---------------------------------------------------------------------------
// Main thread: window, events, scan-out
// ---------------------------------------------------------------------------

static void usage(const char *argv0) {
    fprintf(stderr,
        "usage: %s [-s] [program.bas]\n"
        "  -s            mirror console output to stdout (like the Pi's serial port)\n"
        "  program.bas   LOAD and RUN this program at startup; its directory becomes\n"
        "                the current one, so files it uses are found next to it\n"
        "Files are loaded from and saved to the current directory.\n"
        "Alt+Enter toggles fullscreen.\n", argv0);
}

int main(int argc, char **argv) {
    const char *prog = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s")) g_serial = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else if (argv[i][0] == '-' || prog) { usage(argv[0]); return 2; }
        else prog = argv[i];
    }
    if (prog) {
        FILE *f = fopen(prog, "rb");
        if (!f) { perror(prog); return 1; }
        fclose(f);
        // Run it from its own directory: split "dir/name.bas" into a chdir + name.
        static char dir[4096];
        snprintf(dir, sizeof dir, "%s", prog);
        char *slash = strrchr(dir, '/');
        const char *base = prog;
        if (slash) {
            base = prog + (slash - dir) + 1;
            if (slash == dir) slash[1] = 0; else *slash = 0;   // "/x.bas" -> "/"
            if (chdir(dir) != 0) { perror(dir); return 1; }
        }
        if (strlen(base) > 63 || strchr(base, '"')) {
            fprintf(stderr, "basic_sdl: %s: file name too long for BASIC (max 63 characters, no quotes)\n", base);
            return 1;
        }
        g_program = base;
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "basic_sdl: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");          // crisp pixels when scaled
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");

    // Open the window at the Pi's resolution, shrunk by whole steps if the
    // desktop is smaller (it is resizable; the picture keeps its aspect ratio).
    int ww = FB_WIDTH, wh = FB_HEIGHT;
    SDL_Rect ub;
    if (SDL_GetDisplayUsableBounds(0, &ub) == 0)
        while ((ww > ub.w || wh > ub.h) && ww > 320) { ww = ww * 3 / 4; wh = wh * 3 / 4; }
    SDL_Window *win = SDL_CreateWindow("BerryBasiC", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       ww, wh, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) { fprintf(stderr, "basic_sdl: SDL_CreateWindow failed: %s\n", SDL_GetError()); return 1; }
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    if (!ren) { fprintf(stderr, "basic_sdl: SDL_CreateRenderer failed: %s\n", SDL_GetError()); return 1; }
    SDL_ShowCursor(SDL_DISABLE);              // BerryBasiC draws its own pointer, as on the Pi
    SDL_StopTextInput();                      // raw keys only: the HID decoder does layouts

    g_fb_lock = SDL_CreateMutex();
    g_kq_lock = SDL_CreateMutex();
    SDL_AtomicSet(&g_mx, FB_WIDTH / 2);
    SDL_AtomicSet(&g_my, FB_HEIGHT / 2);

    SDL_Thread *th = SDL_CreateThread(interp_main, "basic", NULL);
    if (!th) { fprintf(stderr, "basic_sdl: cannot start the interpreter: %s\n", SDL_GetError()); return 1; }
    SDL_DetachThread(th);

    SDL_Texture *tex = NULL;
    int tex_gen = -1, tex_w = 0;
    int fullscreen = 0;
    // A copy of the last frame shown: an unchanged framebuffer (the usual case at
    // the prompt) is not re-uploaded or re-presented at all.
    uint32_t *shown = NULL;
    size_t    shown_n = 0;
    int       redraw = 1;                     // window exposed/resized: present anyway

    for (;;) {
        Uint32 frame_t0 = SDL_GetTicks();
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT:
                SDL_Quit();
                exit(0);
            case SDL_KEYDOWN:
                if (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT)) {
                    if (!e.key.repeat) {
                        fullscreen = !fullscreen;
                        SDL_SetWindowFullscreen(win, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                    }
                    break;                    // the window's key, not BASIC's
                }
                if (!e.key.repeat) key_event(e.key.keysym.scancode, 1);   // HID does its own repeat
                break;
            case SDL_KEYUP:
                key_event(e.key.keysym.scancode, 0);
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) keys_release_all();
                else redraw = 1;              // exposed, resized, restored, ...
                break;
            case SDL_MOUSEMOTION:             // coordinates are already in framebuffer
                SDL_AtomicSet(&g_mx, e.motion.x);   // pixels (SDL_RenderSetLogicalSize)
                SDL_AtomicSet(&g_my, e.motion.y);
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                int bit = e.button.button == SDL_BUTTON_LEFT   ? 1 :
                          e.button.button == SDL_BUTTON_RIGHT  ? 2 :
                          e.button.button == SDL_BUTTON_MIDDLE ? 4 : 0;
                int b = SDL_AtomicGet(&g_mb);
                SDL_AtomicSet(&g_mb, e.type == SDL_MOUSEBUTTONDOWN ? (b | bit) : (b & ~bit));
                SDL_AtomicSet(&g_mx, e.button.x);
                SDL_AtomicSet(&g_my, e.button.y);
                break;
            }
            }
        }

        // Scan out the framebuffer, if it changed since the last frame.
        int changed = 0;
        SDL_LockMutex(g_fb_lock);
        if (g_fb) {
            if (g_fb_gen != tex_gen) {        // first frame, or SCREEN changed resolution
                if (tex) SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                        g_fb_w, g_fb_h);
                SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);   // alpha byte is not coverage
                SDL_RenderSetLogicalSize(ren, g_fb_w, g_fb_h);
                if (tex_gen >= 0 && !fullscreen &&
                    !(SDL_GetWindowFlags(win) & SDL_WINDOW_MAXIMIZED))
                    SDL_SetWindowSize(win, g_fb_w, g_fb_h);
                tex_gen = g_fb_gen; tex_w = g_fb_w;
                shown_n = (size_t)g_fb_w * (size_t)g_fb_h;
                free(shown);
                shown = (uint32_t *)malloc(shown_n * sizeof(uint32_t));
                changed = 1;
            }
            if (changed || !shown || memcmp(shown, g_fb, shown_n * sizeof(uint32_t)) != 0) {
                if (shown) memcpy(shown, g_fb, shown_n * sizeof(uint32_t));
                if (tex) SDL_UpdateTexture(tex, NULL, shown ? shown : g_fb, tex_w * 4);
                changed = 1;
            }
        }
        SDL_UnlockMutex(g_fb_lock);

        if (changed || redraw) {
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            if (tex) SDL_RenderCopy(ren, tex, NULL, NULL);
            SDL_RenderPresent(ren);
            redraw = 0;
        }

        // Without vsync, cap at ~60 frames a second.
        Uint32 dt = SDL_GetTicks() - frame_t0;
        if (dt < 16) SDL_Delay(16 - dt);
    }
}
