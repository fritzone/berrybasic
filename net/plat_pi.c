#include "inet_int.h"
#include "uart.h"

// Pi platform hooks for the IP stack: the 1 MHz system timer, the UART/boot
// log, and a little entropy (the timer's low bits at first use + the MAC).

#define TIMER_CLO (*(volatile uint32_t *)0xFE003004UL)
#define TIMER_CHI (*(volatile uint32_t *)0xFE003008UL)

uint64_t inet_plat_us(void) {
    uint32_t hi, lo;
    do { hi = TIMER_CHI; lo = TIMER_CLO; } while (hi != TIMER_CHI);
    return ((uint64_t)hi << 32) | lo;
}

void inet_plat_log(const char *s) { uart_puts(s); }

uint32_t inet_plat_seed(void) {
    uint32_t s = TIMER_CLO * 2654435761u;
    const uint8_t *m = eth_mac();
    if (m) for (int i = 0; i < 6; i++) s = (s ^ m[i]) * 16777619u;
    return s;
}
