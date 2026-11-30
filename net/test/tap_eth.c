// Host test harness: the Ethernet layer (include/eth.h) over a Linux TAP device,
// plus the stack's platform hooks, so net/*.c runs unchanged against the real
// Linux network stack (see run.sh). Optional frame loss exercises the TCP
// retransmission paths: tap_set_loss(percent).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "eth.h"

const uint8_t ETH_BROADCAST[ETH_ALEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static int        g_fd = -1;
static uint8_t    g_mac[6];
static eth_stats  g_stats;
static int        g_loss;              // percent of frames dropped (each direction)
static struct { uint16_t type; eth_handler fn; } g_h[8];

int tap_verbose;
void tap_set_loss(int pct) { g_loss = pct; }

static int lose(void) { return g_loss && (rand() % 100) < g_loss; }

int eth_init(const uint8_t mac[ETH_ALEN]) {
    memcpy(g_mac, mac, 6);
    g_fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
    if (g_fd < 0) { perror("open /dev/net/tun"); return 0; }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    const char *name = getenv("TAP") ? getenv("TAP") : "tap0";
    strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
    if (ioctl(g_fd, TUNSETIFF, &ifr) < 0) { perror("TUNSETIFF"); close(g_fd); g_fd = -1; return 0; }
    return 1;
}

int eth_present(void)          { return g_fd >= 0; }
int eth_link_up(void)          { return g_fd >= 0; }
int eth_link_speed(void)       { return g_fd >= 0 ? 1000 : 0; }
int eth_link_full_duplex(void) { return 1; }
const uint8_t *eth_mac(void)   { return g_mac; }
void eth_set_promisc(int on)   { (void)on; }
void eth_diag(const char *why) { (void)why; }
const eth_stats *eth_get_stats(void) { return &g_stats; }

void eth_format_mac(const uint8_t *m, char *out) {
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

int eth_register(uint16_t type, eth_handler fn) {
    for (int i = 0; i < 8; i++) if (!g_h[i].fn || g_h[i].type == type) { g_h[i].type = type; g_h[i].fn = fn; return 0; }
    return -1;
}

int eth_send_raw(const void *frame, int len) {
    if (g_fd < 0) return -1;
    if (lose()) return 0;
    if (write(g_fd, frame, (size_t)len) != len) { g_stats.tx_errors++; return -1; }
    g_stats.tx_frames++;
    return 0;
}

int eth_send(const uint8_t *dst, uint16_t type, const void *payload, int len) {
    uint8_t f[ETH_FRAME_MAX];
    if (len < 0 || len > ETH_MTU) return -1;
    memcpy(f, dst, 6); memcpy(f + 6, g_mac, 6);
    f[12] = (uint8_t)(type >> 8); f[13] = (uint8_t)type;
    memcpy(f + 14, payload, (size_t)len);
    int n = 14 + len;
    if (n < 60) { memset(f + n, 0, (size_t)(60 - n)); n = 60; }
    return eth_send_raw(f, n);
}

int eth_poll(void) {
    if (g_fd < 0) return 0;
    uint8_t f[2048];
    int ev = 0;
    for (int k = 0; k < 64; k++) {
        ssize_t n = read(g_fd, f, sizeof f);
        if (n <= 0) break;
        if (n < 14 || lose()) continue;
        if (memcmp(f, g_mac, 6) != 0 && memcmp(f, ETH_BROADCAST, 6) != 0) continue;
        uint16_t type = (uint16_t)((f[12] << 8) | f[13]);
        g_stats.rx_frames++;
        ev |= ETH_EV_RX;
        for (int i = 0; i < 8; i++)
            if (g_h[i].fn && g_h[i].type == type) { g_h[i].fn(f + 6, f, f + 14, (int)n - 14); break; }
    }
    return ev;
}

// --- platform hooks for net/*.c ---
uint64_t inet_plat_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void inet_plat_log(const char *s) { if (tap_verbose) fputs(s, stderr); }

uint32_t inet_plat_seed(void) { return (uint32_t)inet_plat_us() ^ (uint32_t)getpid(); }
