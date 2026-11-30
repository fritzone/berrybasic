// Test harness: runs the real USB-A driver (drivers/xhci.c + drivers/usb_hid.c)
// on QEMU's `virt` machine, whose qemu-xhci controller stands in for the Pi 4's
// VL805. QEMU's raspi4b models no PCIe, so this is the only way to exercise the
// hub enumeration, hot-plug rescan and HID decoding off real hardware.
//
// The harness brings the controller up, then loops: it polls the keyboard and
// the pointer, prints what they deliver, and re-scans the hubs once a second
// (like the kernel's hot-plug tick). run.sh drives QEMU's monitor (keys, mouse
// moves, device_add/device_del) and checks the serial output.
//
// Environment: EL1, MMU off (all memory is Device-nGnRnE, so DMA is coherent and
// the build uses -mstrict-align -mgeneral-regs-only), PL011 UART at 0x09000000,
// PCIe ECAM at 0x3F000000 (virt,highmem=off), PCI memory window at 0x10000000.

#include <stdint.h>
#include <stddef.h>
#include "xhci.h"
#include "uart.h"
#include "mmu.h"

// --- UART (PL011) ---------------------------------------------------------------
#define UART0      0x09000000UL
#define UART_DR    (*(volatile uint32_t *)(UART0 + 0x00))
#define UART_FR    (*(volatile uint32_t *)(UART0 + 0x18))

static void raw_putc(char c) {
    while (UART_FR & (1u << 5)) { }                 // TX FIFO full
    UART_DR = (uint32_t)(unsigned char)c;
}
void uart_init(void) { }
void uart_putc(char c) { if (c == '\n') raw_putc('\r'); raw_putc(c); }
void uart_puts(const char *s) { while (*s) uart_putc(*s++); }
char uart_getc(void) { return (UART_FR & (1u << 4)) ? 0 : (char)(UART_DR & 0xFF); }
void uart_hex(const char *label, uint32_t v) {
    uart_puts(label);
    for (int i = 28; i >= 0; i -= 4) uart_putc("0123456789ABCDEF"[(v >> i) & 0xF]);
    uart_putc('\n');
}
void uart_hex64(const char *label, uint64_t v) {
    uart_puts(label);
    for (int i = 60; i >= 0; i -= 4) uart_putc("0123456789ABCDEF"[(v >> i) & 0xF]);
    uart_putc('\n');
}
static void put_dec(int32_t v) {
    char b[12]; int n = 0;
    uint32_t u = v < 0 ? (uint32_t)-v : (uint32_t)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) uart_putc('-');
    while (n) uart_putc(b[--n]);
}
void uart_dec(const char *label, uint32_t v) {
    uart_puts(label);
    char b[12]; int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) uart_putc(b[--n]);
    uart_putc('\n');
}
void uart_log_get(const char **buf, int *len) { *buf = ""; *len = 0; }

// --- the rest of the kernel environment the driver links against ----------------
void mmu_set_noncached(uint64_t addr, uint64_t size) { (void)addr; (void)size; }   // MMU off
void dcache_clean_inval(const void *addr, uint64_t size) { (void)addr; (void)size; }

void *memset(void *d, int c, size_t n) {
    uint8_t *p = (uint8_t *)d; while (n--) *p++ = (uint8_t)c; return d;
}
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *p = (uint8_t *)d; const uint8_t *q = (const uint8_t *)s;
    while (n--) *p++ = *q++;
    return d;
}

// Microsecond clock from the ARM generic timer.
uint32_t harness_now_us(void) {
    static uint64_t freq;
    uint64_t c;
    if (!freq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(c));
    return (uint32_t)((c / freq) * 1000000ull + (c % freq) * 1000000ull / freq);
}

void harness_fault(uint64_t esr, uint64_t elr, uint64_t far) {
    uart_puts("\n[HARNESS] FAULT\n");
    uart_hex64("[HARNESS]   ESR ", esr);
    uart_hex64("[HARNESS]   ELR ", elr);
    uart_hex64("[HARNESS]   FAR ", far);
}

// --- PCI: find the xHCI controller and give it a memory window ------------------
#define ECAM      0x3F000000UL
#define PCI_MEM   0x10000000UL

static volatile uint32_t *cfg(int dev, int off) {
    return (volatile uint32_t *)(ECAM + ((uintptr_t)dev << 15) + (uintptr_t)off);
}

static uintptr_t pci_find_xhci(void) {
    for (int dev = 0; dev < 32; dev++) {
        uint32_t id = *cfg(dev, 0x00);
        if (id == 0xFFFFFFFFu) continue;
        uint32_t cls = *cfg(dev, 0x08) >> 8;          // class / subclass / prog-if
        if (cls != 0x0C0330) continue;                // xHCI
        uart_hex("[HARNESS] xHCI at PCI device ", (uint32_t)dev);
        *cfg(dev, 0x10) = (uint32_t)PCI_MEM;          // BAR0 (64-bit) -> the memory window
        *cfg(dev, 0x14) = 0;
        *cfg(dev, 0x04) |= (1u << 1) | (1u << 2);     // memory space + bus master
        return PCI_MEM;
    }
    return 0;
}

static void say(const char *s) { uart_puts("[HARNESS] "); uart_puts(s); uart_putc('\n'); }

// A request the device must refuse (a STALL halts its control endpoint in the
// controller), then a normal one, which only works if the driver recovered it.
static void stall_check(void) {
    for (int i = 0; i < xhci_dev_count(); i++) {
        xhci_dev *d = xhci_dev_get(i);
        if (!d || !d->valid || !d->is_hub) continue;
        uint8_t *b = (uint8_t *)xhci_dma_alloc(8, 64);
        int r1 = xhci_control(d->slot, 0xC0, 0x5A, 0, 0, 1, b);    // vendor request: STALL
        int r2 = xhci_control(d->slot, 0x80, 0x00, 0, 0, 2, b);    // GET_STATUS
        if (r1 < 0 && r2 == 0) say("stall recovery ok");
        else { uart_dec("[HARNESS] stall recovery FAILED r1=", (uint32_t)r1); uart_dec("[HARNESS]   r2=", (uint32_t)r2); }
        return;
    }
}

int main(void) {
    say("start");
    uintptr_t bar = pci_find_xhci();
    if (!bar) { say("no xHCI controller"); return 0; }
    int ok = xhci_kbd_init(bar);
    xhci_selftest();
    stall_check();
    uart_dec("[HARNESS] init done, controller=", (uint32_t)ok);

    uint32_t last = harness_now_us(), tick = 0;
    for (;;) {
        int k = xhci_kbd_getchar();
        if (k) uart_hex("[HARNESS] key ", (uint32_t)k);

        int b = 0, dx = 0, dy = 0, w = 0;
        int kind = xhci_mouse_poll(&b, &dx, &dy, &w);
        if (kind == XHCI_PTR_ABS) {
            uart_puts("[HARNESS] pointer abs x="); put_dec(dx);
            uart_puts(" y="); put_dec(dy);
            uart_puts(" btn="); put_dec(b);
            uart_putc('\n');
        } else if (kind == XHCI_PTR_REL) {
            uart_puts("[HARNESS] mouse btn="); put_dec(b);
            uart_puts(" dx="); put_dec(dx);
            uart_puts(" dy="); put_dec(dy);
            uart_puts(" wheel="); put_dec(w);
            uart_putc('\n');
        }

        uint32_t now = harness_now_us();
        if (now - last >= 1000000) {                  // the kernel's hot-plug tick
            last = now;
            int ch = xhci_rescan();
            if (ch) uart_hex("[HARNESS] rescan changes ", (uint32_t)ch);
            uart_dec("[HARNESS] tick ", ++tick);
        }
    }
}
