#include "inet_int.h"

// ---------------------------------------------------------------------------
// ARP (RFC 826) for IPv4 over Ethernet.
//
// A 16-entry cache. Resolution is asynchronous: arp_lookup() starts a request
// and returns 0; the packet that needed the address can be parked with
// arp_hold() and goes out as soon as the reply arrives (so the first SYN or
// ping is not lost). Requests are retried every second, three times, after which
// the address is marked unreachable for a few seconds.
// ---------------------------------------------------------------------------

#define ARP_ENTRIES     16
#define ARP_HOLD_SLOTS  4
#define ARP_TTL_US      (600ull * 1000000)     // forget after 10 minutes
#define ARP_RETRY_US    1000000ull
#define ARP_TRIES       3
#define ARP_FAIL_US     (5ull * 1000000)       // "unreachable" sticks this long

enum { AE_FREE, AE_PENDING, AE_OK, AE_FAILED };

typedef struct {
    int       state;
    inet_ip ip;
    uint8_t   mac[6];
    uint64_t  stamp;     // OK: learned at; PENDING: last request; FAILED: gave up at
    int       tries;
} arp_entry;

typedef struct {
    int       used;
    inet_ip nexthop;
    int       len;
    uint64_t  stamp;
    uint8_t   pkt[IP_MTU];
} arp_held;

static arp_entry g_arp[ARP_ENTRIES];
static arp_held  g_hold[ARP_HOLD_SLOTS];

void arp_init(void) { arp_flush(); }

void arp_flush(void) {
    for (int i = 0; i < ARP_ENTRIES; i++) g_arp[i].state = AE_FREE;
    for (int i = 0; i < ARP_HOLD_SLOTS; i++) g_hold[i].used = 0;
}

static arp_entry *find(inet_ip ip) {
    for (int i = 0; i < ARP_ENTRIES; i++)
        if (g_arp[i].state != AE_FREE && g_arp[i].ip == ip) return &g_arp[i];
    return 0;
}

// A slot for a new entry: a free one, else the oldest.
static arp_entry *alloc_entry(void) {
    arp_entry *old = &g_arp[0];
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (g_arp[i].state == AE_FREE) return &g_arp[i];
        if (g_arp[i].stamp < old->stamp) old = &g_arp[i];
    }
    return old;
}

static void send_arp(int op, const uint8_t *tha, inet_ip tpa, const uint8_t *dst) {
    uint8_t p[28];
    wr16(p + 0, 1);                  // hardware: Ethernet
    wr16(p + 2, ETHERTYPE_IPV4);     // protocol: IPv4
    p[4] = 6; p[5] = 4;
    wr16(p + 6, (uint32_t)op);       // 1 = request, 2 = reply
    net_copy(p + 8, eth_mac(), 6);
    wr32(p + 14, g_ip);
    if (tha) net_copy(p + 18, tha, 6); else net_zero(p + 18, 6);
    wr32(p + 24, tpa);
    eth_send(dst, ETHERTYPE_ARP, p, 28);
}

static void release_held(inet_ip ip, const uint8_t *mac) {
    for (int i = 0; i < ARP_HOLD_SLOTS; i++)
        if (g_hold[i].used && g_hold[i].nexthop == ip) {
            eth_send(mac, ETHERTYPE_IPV4, g_hold[i].pkt, g_hold[i].len);
            g_hold[i].used = 0;
        }
}

static void learn(inet_ip ip, const uint8_t *mac, int create) {
    arp_entry *e = find(ip);
    if (!e) {
        if (!create) return;
        e = alloc_entry();
    }
    e->state = AE_OK;
    e->ip = ip;
    net_copy(e->mac, mac, 6);
    e->stamp = g_now;
    e->tries = 0;
    release_held(ip, mac);
}

void arp_input(const uint8_t *p, int len) {
    if (len < 28 || rd16(p) != 1 || rd16(p + 2) != ETHERTYPE_IPV4 || p[4] != 6 || p[5] != 4)
        return;
    int op = rd16(p + 6);
    const uint8_t *sha = p + 8;
    inet_ip spa = rd32(p + 14), tpa = rd32(p + 24);
    if (spa == 0) return;                          // ARP probe from an unconfigured host
    int for_us = g_ip && tpa == g_ip;
    // RFC 826: update an existing entry from any ARP; create one only when the
    // packet is addressed to us (the sender will surely talk to us next).
    learn(spa, sha, for_us);
    if (op == 1 && for_us) send_arp(2, sha, spa, sha);
}

int arp_lookup(inet_ip ip, uint8_t mac[6]) {
    arp_entry *e = find(ip);
    if (e && e->state == AE_OK) { net_copy(mac, e->mac, 6); return 1; }
    if (e && e->state == AE_PENDING) return 0;      // already asking
    if (e && e->state == AE_FAILED && g_now - e->stamp < ARP_FAIL_US) return 0;
    if (!e) e = alloc_entry();
    e->state = AE_PENDING;
    e->ip = ip;
    e->tries = 1;
    e->stamp = g_now;
    send_arp(1, 0, ip, ETH_BROADCAST);
    return 0;
}

int arp_unreachable(inet_ip ip) {
    arp_entry *e = find(ip);
    return e && e->state == AE_FAILED && g_now - e->stamp < ARP_FAIL_US;
}

void arp_hold(inet_ip nexthop, const uint8_t *pkt, int len) {
    if (len > IP_MTU) return;
    arp_held *h = &g_hold[0];
    for (int i = 0; i < ARP_HOLD_SLOTS; i++) {        // a free slot, else the oldest
        if (!g_hold[i].used) { h = &g_hold[i]; break; }
        if (g_hold[i].stamp < h->stamp) h = &g_hold[i];
    }
    h->used = 1;
    h->nexthop = nexthop;
    h->len = len;
    h->stamp = g_now;
    net_copy(h->pkt, pkt, len);
}

void arp_announce(void) {
    if (g_ip) send_arp(1, 0, g_ip, ETH_BROADCAST);    // gratuitous: sender = target = us
}

void arp_tick(void) {
    for (int i = 0; i < ARP_ENTRIES; i++) {
        arp_entry *e = &g_arp[i];
        if (e->state == AE_OK && g_now - e->stamp > ARP_TTL_US) e->state = AE_FREE;
        else if (e->state == AE_PENDING && g_now - e->stamp >= ARP_RETRY_US) {
            if (e->tries >= ARP_TRIES) {
                e->state = AE_FAILED;
                e->stamp = g_now;
                for (int k = 0; k < ARP_HOLD_SLOTS; k++)    // drop what waited for it
                    if (g_hold[k].used && g_hold[k].nexthop == e->ip) g_hold[k].used = 0;
            } else {
                e->tries++;
                e->stamp = g_now;
                send_arp(1, 0, e->ip, ETH_BROADCAST);
            }
        } else if (e->state == AE_FAILED && g_now - e->stamp >= ARP_FAIL_US) {
            e->state = AE_FREE;
        }
    }
}
