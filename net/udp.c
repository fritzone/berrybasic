#include "inet_int.h"

// ---------------------------------------------------------------------------
// UDP (RFC 768).
//
// Two kinds of endpoint share the port space:
//   - callback endpoints for the stack's own clients (DHCP on 68, DNS on an
//     ephemeral port): the datagram is handed over while it is still in the
//     receive buffer;
//   - queued endpoints for the API: each keeps a 4 KiB ring of whole datagrams
//     (a 10-byte record header - length, sender address, sender port - then the
//     data); a datagram that does not fit is dropped, as UDP allows.
// ---------------------------------------------------------------------------

#define UDP_CB_MAX   4
#define UDP_RING     4096
#define REC_HDR      10

static struct { int port; udp_cb fn; } g_cb[UDP_CB_MAX];

typedef struct {
    int       used;
    int       port;
    int       head, len;        // ring read position, bytes stored
    int       count;            // datagrams stored
    inet_ip last_ip;          // sender of the datagram last read
    int       last_port;
    uint8_t   ring[UDP_RING];
} udp_ep;

static udp_ep   g_ep[UDP_EP_MAX];
static uint16_t g_next_port;
static uint8_t  g_dgram[IP_MTU];

static int port_taken(int port) {
    for (int i = 0; i < UDP_CB_MAX; i++) if (g_cb[i].fn && g_cb[i].port == port) return 1;
    for (int i = 0; i < UDP_EP_MAX; i++) if (g_ep[i].used && g_ep[i].port == port) return 1;
    return 0;
}

int udp_free_port(void) {
    if (!g_next_port) g_next_port = (uint16_t)(49152 + net_rand() % 16384);
    for (int n = 0; n < 16384; n++) {
        int p = g_next_port;
        g_next_port = (uint16_t)(g_next_port >= 65535 ? 49152 : g_next_port + 1);
        if (!port_taken(p)) return p;
    }
    return INET_ERR_NOSLOT;
}

int udp_bind_cb(int port, udp_cb fn) {
    if (port_taken(port)) return INET_ERR_INUSE;
    for (int i = 0; i < UDP_CB_MAX; i++)
        if (!g_cb[i].fn) { g_cb[i].port = port; g_cb[i].fn = fn; return 0; }
    return INET_ERR_NOSLOT;
}

void udp_unbind_cb(int port) {
    for (int i = 0; i < UDP_CB_MAX; i++)
        if (g_cb[i].fn && g_cb[i].port == port) g_cb[i].fn = 0;
}

int udp_output(int sport, inet_ip dst, int dport, const void *data, int len) {
    if (len < 0 || len > UDP_MAX_DATA || dport <= 0 || dport > 65535) return INET_ERR_BADARG;
    uint8_t *u = g_dgram;
    wr16(u + 0, (uint32_t)sport);
    wr16(u + 2, (uint32_t)dport);
    wr16(u + 4, (uint32_t)(8 + len));
    wr16(u + 6, 0);
    net_copy(u + 8, data, len);
    inet_ip src = (inet_is_local(dst) && (dst >> 24) == 127) ? dst : g_ip;
    uint16_t c = csum_fold(csum_add(csum_pseudo(src, dst, IP_PROTO_UDP, 8 + len), u, 8 + len));
    wr16(u + 6, c ? c : 0xFFFF);                    // 0 means "no checksum"
    return ip_output(dst, IP_PROTO_UDP, u, 8 + len);
}

static void ring_put(udp_ep *e, const uint8_t *p, int n) {
    int pos = (e->head + e->len) % UDP_RING;
    for (int i = 0; i < n; i++) { e->ring[pos] = p[i]; pos = (pos + 1) % UDP_RING; }
    e->len += n;
}

static void ring_get(udp_ep *e, uint8_t *p, int n) {     // p may be 0: skip
    for (int i = 0; i < n; i++) {
        if (p) p[i] = e->ring[e->head];
        e->head = (e->head + 1) % UDP_RING;
    }
    e->len -= n;
}

void udp_input(inet_ip src, inet_ip dst, const uint8_t *p, int len) {
    if (len < 8) return;
    int ulen = rd16(p + 4);
    if (ulen < 8 || ulen > len) return;
    if (rd16(p + 6) != 0 &&
        csum_fold(csum_add(csum_pseudo(src, dst, IP_PROTO_UDP, ulen), p, ulen)) != 0) {
        static int logged;
        if (logged < 8) { logged++; net_log_num("UDP: bad checksum, dropped; port ", (long)rd16(p + 2)); }
        return;
    }
    int sport = rd16(p), dport = rd16(p + 2);
    const uint8_t *d = p + 8;
    int dn = ulen - 8;

    for (int i = 0; i < UDP_CB_MAX; i++)
        if (g_cb[i].fn && g_cb[i].port == dport) { g_cb[i].fn(src, sport, d, dn); return; }

    if (!g_ip && (src >> 24) != 127) return;        // no API traffic before we have an address
    for (int i = 0; i < UDP_EP_MAX; i++) {
        udp_ep *e = &g_ep[i];
        if (!e->used || e->port != dport) continue;
        if (e->len + REC_HDR + dn > UDP_RING) return;      // full: drop
        uint8_t h[REC_HDR];
        wr16(h, (uint32_t)dn);
        wr32(h + 2, src);
        wr16(h + 6, (uint32_t)sport);
        wr16(h + 8, 0);
        ring_put(e, h, REC_HDR);
        ring_put(e, d, dn);
        e->count++;
        return;
    }
}

int udp_ep_open(int port) {
    if (port < 0 || port > 65535) return INET_ERR_BADARG;
    if (port == 0) { port = udp_free_port(); if (port < 0) return port; }
    else if (port_taken(port)) return INET_ERR_INUSE;
    for (int i = 0; i < UDP_EP_MAX; i++)
        if (!g_ep[i].used) {
            udp_ep *e = &g_ep[i];
            e->used = 1; e->port = port;
            e->head = e->len = e->count = 0;
            e->last_ip = 0; e->last_port = 0;
            return i;
        }
    return INET_ERR_NOSLOT;
}

void udp_ep_close(int ep) { if (ep >= 0 && ep < UDP_EP_MAX) g_ep[ep].used = 0; }
int  udp_ep_port(int ep)  { return g_ep[ep].port; }

int udp_ep_next_len(int ep) {
    udp_ep *e = &g_ep[ep];
    if (!e->count) return -1;
    return (e->ring[e->head] << 8) | e->ring[(e->head + 1) % UDP_RING];
}

int udp_ep_recv(int ep, void *buf, int max, inet_ip *ip, int *port) {
    udp_ep *e = &g_ep[ep];
    if (!e->count) return -1;
    uint8_t h[REC_HDR];
    ring_get(e, h, REC_HDR);
    int n = rd16(h);
    e->last_ip = rd32(h + 2);
    e->last_port = rd16(h + 6);
    int take = n < max ? n : max;
    ring_get(e, (uint8_t *)buf, take);
    ring_get(e, 0, n - take);                          // truncated remainder
    e->count--;
    if (ip) *ip = e->last_ip;
    if (port) *port = e->last_port;
    return take;
}

void udp_ep_last(int ep, inet_ip *ip, int *port) {
    if (ip) *ip = g_ep[ep].last_ip;
    if (port) *port = g_ep[ep].last_port;
}
