#include "inet_int.h"

// ---------------------------------------------------------------------------
// IPv4 (RFC 791) + ICMP echo (RFC 792).
//
// No fragmentation in either direction: we never send more than the 1500-byte
// MTU (TCP's MSS and UDP's limit see to that) and fragmented arrivals are
// dropped. No options are sent; received ones are skipped. Packets addressed to
// one of our own addresses (or 127/8) are looped back: queued here and delivered
// by the next inet_poll, never recursively.
// ---------------------------------------------------------------------------

#define LOOP_SLOTS 8

static uint16_t g_ip_id;
static uint8_t  g_pkt[IP_MTU];                   // the datagram being sent

static struct { int len; uint8_t pkt[IP_MTU]; } g_loop[LOOP_SLOTS];
static int g_loop_head, g_loop_n;

volatile int g_ping_seen_seq = -1;
uint16_t     g_ping_id;

static void icmp_input(inet_ip src, const uint8_t *p, int len);

void ip_input(const uint8_t *p, int len) {
    if (len < IP_HLEN || (p[0] >> 4) != 4) return;
    int hl = (p[0] & 15) * 4;
    int tot = rd16(p + 2);
    if (hl < IP_HLEN || tot < hl || tot > len) return;
    if (csum_fold(csum_add(0, p, hl)) != 0) return;            // bad header checksum
    if (rd16(p + 6) & 0x3FFF) return;                           // MF or offset: a fragment
    inet_ip src = rd32(p + 12), dst = rd32(p + 16);

    // Ours, broadcast, or - while we have no address yet (DHCP) - anything.
    int ok = g_ip == 0 || dst == g_ip || dst == 0xFFFFFFFFu ||
             (g_mask && dst == (g_ip | ~g_mask)) || (dst >> 24) == 127;
    if (!ok) return;

    const uint8_t *pl = p + hl;
    int pn = tot - hl;
    switch (p[9]) {
        case IP_PROTO_ICMP: icmp_input(src, pl, pn);      break;
        case IP_PROTO_UDP:  udp_input(src, dst, pl, pn);  break;
        case IP_PROTO_TCP:  tcp_input(src, dst, pl, pn);  break;
    }
}

void ip_loop_drain(void) {
    // Bounded: a looped packet may produce a reply that is looped again; that one
    // waits for the next poll.
    for (int n = g_loop_n; n > 0 && g_loop_n > 0; n--) {
        int i = g_loop_head;
        g_loop_head = (g_loop_head + 1) % LOOP_SLOTS;
        g_loop_n--;
        static uint8_t tmp[IP_MTU];                 // the slot may be reused while we run
        int len = g_loop[i].len;
        net_copy(tmp, g_loop[i].pkt, len);
        ip_input(tmp, len);
    }
}

int ip_output(inet_ip dst, uint8_t proto, const uint8_t *payload, int len) {
    if (len < 0 || len + IP_HLEN > IP_MTU) return INET_ERR_BADARG;
    int loop = inet_is_local(dst);
    inet_ip src = g_ip;
    if (loop && (dst >> 24) == 127) src = dst;      // 127.x talks to itself
    if (!loop && !eth_link_up()) return INET_ERR_NONET;

    uint8_t *h = g_pkt;
    h[0] = 0x45; h[1] = 0;
    wr16(h + 2, (uint32_t)(IP_HLEN + len));
    wr16(h + 4, g_ip_id++);
    wr16(h + 6, 0x4000);                             // DF: we never fragment
    h[8] = 64;                                       // TTL
    h[9] = proto;
    wr16(h + 10, 0);
    wr32(h + 12, src);
    wr32(h + 16, dst);
    wr16(h + 10, csum_fold(csum_add(0, h, IP_HLEN)));
    net_copy(h + IP_HLEN, payload, len);
    int tot = IP_HLEN + len;

    if (loop) {
        if (g_loop_n >= LOOP_SLOTS) return 0;        // dropped, like a full queue
        int i = (g_loop_head + g_loop_n) % LOOP_SLOTS;
        g_loop[i].len = tot;
        net_copy(g_loop[i].pkt, h, tot);
        g_loop_n++;
        return 0;
    }

    // Broadcast (limited, or the subnet's) goes to every station.
    if (dst == 0xFFFFFFFFu || (g_mask && g_ip && dst == (g_ip | ~g_mask))) {
        eth_send(ETH_BROADCAST, ETHERTYPE_IPV4, h, tot);
        return 0;
    }
    if (!g_ip) return INET_ERR_NONET;

    // On-link hosts directly, the rest through the gateway.
    inet_ip hop = dst;
    if ((dst & g_mask) != (g_ip & g_mask)) {
        if (!g_gw) return INET_ERR_UNREACH;
        hop = g_gw;
    }
    if (arp_unreachable(hop)) return INET_ERR_UNREACH;
    uint8_t mac[6];
    if (arp_lookup(hop, mac)) eth_send(mac, ETHERTYPE_IPV4, h, tot);
    else                      arp_hold(hop, h, tot);
    return 0;
}

// --- ICMP --------------------------------------------------------------------------
static uint8_t g_icmp[IP_MTU];

int icmp_echo(inet_ip dst, uint16_t id, uint16_t seq, const uint8_t *data, int len) {
    if (len < 0 || len > IP_MTU - IP_HLEN - 8) return INET_ERR_BADARG;
    g_icmp[0] = 8; g_icmp[1] = 0;                    // echo request
    wr16(g_icmp + 2, 0);
    wr16(g_icmp + 4, id);
    wr16(g_icmp + 6, seq);
    net_copy(g_icmp + 8, data, len);
    wr16(g_icmp + 2, csum_fold(csum_add(0, g_icmp, 8 + len)));
    return ip_output(dst, IP_PROTO_ICMP, g_icmp, 8 + len);
}

static void icmp_input(inet_ip src, const uint8_t *p, int len) {
    if (len < 8 || csum_fold(csum_add(0, p, len)) != 0) return;
    if (p[0] == 8 && p[1] == 0) {                    // echo request -> reply
        if (len > (int)sizeof g_icmp) return;
        net_copy(g_icmp, p, len);
        g_icmp[0] = 0;
        wr16(g_icmp + 2, 0);
        wr16(g_icmp + 2, csum_fold(csum_add(0, g_icmp, len)));
        ip_output(src, IP_PROTO_ICMP, g_icmp, len);
    } else if (p[0] == 0 && p[1] == 0) {             // echo reply
        if (rd16(p + 4) == g_ping_id) g_ping_seen_seq = rd16(p + 6);
    }
}
