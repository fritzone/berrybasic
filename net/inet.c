#include "inet_int.h"

// ---------------------------------------------------------------------------
// The stack's core: configuration, the poll loop, the handle table, and the
// blocking API of include/inet.h built on the protocol modules.
//
// Every waiting call is a loop around inet_poll() with a deadline and the
// abort predicate (the interpreter's Ctrl+C check), so a program can always be
// stopped and nothing ever needs threads or interrupts.
// ---------------------------------------------------------------------------

inet_ip g_ip, g_mask, g_gw;
inet_ip g_dns[2];
uint64_t  g_now;

static int      g_present;          // the Ethernet layer found a NIC
static int      g_dhcp_mode = 1;    // 1 = DHCP, 0 = static
static int      g_events;
static int      g_link_was;
static int      g_in_poll;
static uint64_t g_last_tick;
static uint64_t g_diag_next;        // next periodic diagnostics dump (no address yet)
static int      g_diag_count;
static uint32_t g_rand;
static int    (*g_abort)(void);

// --- helpers ----------------------------------------------------------------------
void net_copy(void *dst, const void *src, int n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    while (n-- > 0) *d++ = *s++;
}
void net_zero(void *dst, int n) { uint8_t *d = (uint8_t *)dst; while (n-- > 0) *d++ = 0; }

uint32_t net_rand(void) {               // xorshift32, reseeded from the clock
    if (!g_rand) g_rand = inet_plat_seed() | 1;
    g_rand ^= g_rand << 13; g_rand ^= g_rand >> 17; g_rand ^= g_rand << 5;
    return g_rand ^ (uint32_t)inet_plat_us();
}

uint32_t csum_add(uint32_t sum, const uint8_t *p, int n) {
    for (; n > 1; n -= 2, p += 2) sum += (uint32_t)((p[0] << 8) | p[1]);
    if (n) sum += (uint32_t)(p[0] << 8);
    return sum;
}

uint16_t csum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

uint32_t csum_pseudo(inet_ip src, inet_ip dst, uint8_t proto, int len) {
    return (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + (uint32_t)len;
}

static void log_cat(char *b, int *n, const char *s) { while (*s && *n < 95) b[(*n)++] = *s++; }

void net_log(const char *s) {
    char b[100]; int n = 0;
    log_cat(b, &n, "[NET] "); log_cat(b, &n, s); b[n++] = '\n'; b[n] = 0;
    inet_plat_log(b);
}

void net_log_ip(const char *s, inet_ip a) {
    char b[100], ip[16]; int n = 0;
    inet_format(a, ip);
    log_cat(b, &n, "[NET] "); log_cat(b, &n, s); log_cat(b, &n, ip); b[n++] = '\n'; b[n] = 0;
    inet_plat_log(b);
}

void net_log_num(const char *s, long v) {
    char d[24]; int k = 0, neg = v < 0;
    unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
    do { d[k++] = (char)('0' + u % 10); u /= 10; } while (u);
    char b[100]; int n = 0;
    log_cat(b, &n, "[NET] "); log_cat(b, &n, s);
    if (neg) b[n++] = '-';
    while (k && n < 95) b[n++] = d[--k];
    b[n++] = '\n'; b[n] = 0;
    inet_plat_log(b);
}

// --- addresses --------------------------------------------------------------------
int inet_parse(const char *s, inet_ip *out) {
    inet_ip a = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return 0;
        unsigned v = 0; int digits = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s++ - '0'); if (++digits > 3) return 0; }
        if (v > 255) return 0;
        a = (a << 8) | v;
        if (part < 3) { if (*s != '.') return 0; s++; }
    }
    if (*s) return 0;
    *out = a;
    return 1;
}

int inet_format(inet_ip a, char *out) {
    int n = 0;
    for (int part = 3; part >= 0; part--) {
        unsigned v = (a >> (part * 8)) & 255;
        if (v >= 100) out[n++] = (char)('0' + v / 100);
        if (v >= 10)  out[n++] = (char)('0' + v / 10 % 10);
        out[n++] = (char)('0' + v % 10);
        if (part) out[n++] = '.';
    }
    out[n] = 0;
    return n;
}

int inet_is_local(inet_ip a) { return (a >> 24) == 127 || (g_ip && a == g_ip); }

// --- configuration -------------------------------------------------------------------
void inet_set_addr(inet_ip ip, inet_ip mask, inet_ip gw, inet_ip dns0, inet_ip dns1) {
    int had = g_ip != 0;
    g_ip = ip; g_mask = ip ? mask : 0; g_gw = ip ? gw : 0;
    g_dns[0] = ip ? dns0 : 0; g_dns[1] = ip ? dns1 : 0;
    if (had != (ip != 0)) {
        g_events |= INET_EV_ADDR;
        if (ip) eth_diag("address acquired");
    }
    dns_flush();
}

int inet_state(void) {
    if (!g_present) return INET_ST_NONIC;
    if (!eth_link_up()) return INET_ST_NOLINK;
    return g_ip ? INET_ST_UP : INET_ST_NOADDR;
}

int inet_config(inet_ip *ip, inet_ip *mask, inet_ip *gw, inet_ip *dns) {
    if (ip) *ip = g_ip;
    if (mask) *mask = g_mask;
    if (gw) *gw = g_gw;
    if (dns) *dns = g_dns[0] ? g_dns[0] : g_dns[1];
    return inet_state();
}

int inet_dhcp_active(void) { return g_dhcp_mode; }

void inet_set_static(inet_ip ip, inet_ip mask, inet_ip gw, inet_ip dns) {
    dhcp_stop();
    g_dhcp_mode = 0;
    arp_flush();
    inet_set_addr(ip, mask, gw, dns, 0);
    if (ip && eth_link_up()) arp_announce();
    net_log_ip("static address ", ip);
}

void inet_use_dhcp(void) {
    g_dhcp_mode = 1;
    inet_set_addr(0, 0, 0, 0, 0);
    arp_flush();
    if (g_present) dhcp_start();
}

const unsigned char *inet_mac(void) { return g_present ? eth_mac() : 0; }
int  inet_link_speed(void) { return g_present ? eth_link_speed() : 0; }
void inet_set_abort(int (*fn)(void)) { g_abort = fn; }

int inet_events(void) { int e = g_events; g_events = 0; return e; }

// --- the poll loop --------------------------------------------------------------------
static void rx_arp(const uint8_t *src, const uint8_t *dst, const uint8_t *p, int len) {
    (void)src; (void)dst; arp_input(p, len);
}
static void rx_ipv4(const uint8_t *src, const uint8_t *dst, const uint8_t *p, int len) {
    (void)src; (void)dst; ip_input(p, len);
}

// mac == 0: no network interface (QEMU) - only loopback (127.0.0.1) works, which
// is still enough to run TCP/UDP programs against themselves.
int inet_init(const unsigned char mac[6]) {
    g_now = inet_plat_us();
    arp_init();
    g_present = mac ? eth_init(mac) : 0;
    if (!g_present) return 0;
    eth_register(ETHERTYPE_ARP, rx_arp);
    eth_register(ETHERTYPE_IPV4, rx_ipv4);
    g_link_was = eth_link_up();
    if (g_dhcp_mode) dhcp_start();
    return 1;
}

void inet_poll(void) {
    if (g_in_poll) return;                     // a handler that waits must not recurse
    g_in_poll = 1;
    g_now = inet_plat_us();
    if (g_present) {
        int ev = eth_poll();
        int up = eth_link_up();
        if ((ev & ETH_EV_LINK) || up != g_link_was) {
            g_link_was = up;
            g_events |= INET_EV_LINK;
            if (!up) arp_flush();
            dhcp_link(up);
            if (up && !g_dhcp_mode && g_ip) arp_announce();
        }
    }
    ip_loop_drain();
    if (g_now - g_last_tick >= 10000) {        // 10 ms timer tick
        g_last_tick = g_now;
        arp_tick();
        dhcp_tick();
        tcp_tick();
    }
    tcp_flush();
    // While the link is up but no address has come, log the NIC's counters
    // every 3 s (10 times), then every 30 s: shows where frames get lost.
    if (g_present && eth_link_up() && !g_ip && g_now >= g_diag_next) {
        if (g_diag_next) {
            g_diag_count++;
            net_log_num("no address yet - diagnostics #", (long)g_diag_count);
            eth_diag("waiting for DHCP");
            g_events |= INET_EV_DIAG;
        }
        g_diag_next = g_now + (g_diag_count < 10 ? 3000000ull : 30000000ull);
    }
    g_in_poll = 0;
}

void inet_diag(void) {
    if (!g_present) { net_log("diag: no network interface"); return; }
    net_log_ip("diag: address ", g_ip);
    net_log_num("diag: DHCP state (0 off,1 init,2 selecting,3 requesting,4 bound) ", (long)dhcp_state());
    eth_diag("on request");
    g_events |= INET_EV_DIAG;
}

int inet_wait(int (*cond)(void *), void *arg, int timeout_ms) {
    g_now = inet_plat_us();
    uint64_t until = timeout_ms < 0 ? ~0ull : g_now + (uint64_t)timeout_ms * 1000;
    uint64_t next_abort = 0;
    for (;;) {
        inet_poll();
        if (cond(arg)) return 1;
        if (g_now >= until) return INET_ERR_TIMEOUT;
        if (g_abort && g_now >= next_abort) {   // keyboard check: ~50 times a second
            next_abort = g_now + 20000;
            if (g_abort()) return INET_ERR_ABORTED;
        }
    }
}

static int up_cond(void *a) { (void)a; return inet_state() == INET_ST_UP; }

int inet_wait_up(int timeout_ms) {
    if (!g_present) return INET_ERR_NONET;
    int r = inet_wait(up_cond, 0, timeout_ms);
    return r == 1 ? 0 : (r == INET_ERR_TIMEOUT ? INET_ERR_NONET : r);
}

// --- handles ------------------------------------------------------------------------------
#define H_MAX 32
enum { H_FREE, H_TCP, H_LISTEN, H_UDP };

static struct { int type; int idx; unsigned seq; } g_h[H_MAX + 1];   // [0] unused
static unsigned g_hseq;

static int h_new(int type, int idx) {
    for (int h = 1; h <= H_MAX; h++)
        if (g_h[h].type == H_FREE) { g_h[h].type = type; g_h[h].idx = idx; g_h[h].seq = ++g_hseq; return h; }
    return INET_ERR_NOSLOT;
}

static int h_ok(int h) { return h >= 1 && h <= H_MAX && g_h[h].type != H_FREE; }

static void touch(void) { g_now = inet_plat_us(); }

unsigned inet_mark(void) { return g_hseq; }

void inet_close_since(unsigned mark) {
    for (int h = 1; h <= H_MAX; h++)
        if (g_h[h].type != H_FREE && g_h[h].seq > mark) inet_close(h);
}

void inet_close_all(void) { inet_close_since(0); }

int inet_close(int h) {
    if (!h_ok(h)) return INET_ERR_BADARG;
    touch();
    switch (g_h[h].type) {
        case H_TCP: case H_LISTEN: tcp_close(g_h[h].idx); break;
        case H_UDP: udp_ep_close(g_h[h].idx); break;
    }
    g_h[h].type = H_FREE;
    return 0;
}

// --- names, ping -----------------------------------------------------------------------------
static int is_localhost(const char *s) {
    const char *l = "localhost";
    while (*l && (*s == *l || *s == *l - 32)) { s++; l++; }
    return *l == 0 && *s == 0;
}

int inet_resolve(const char *host, inet_ip *out, int timeout_ms) {
    if (!host || !*host || !out) return INET_ERR_BADARG;
    if (inet_parse(host, out)) return 0;
    if (is_localhost(host)) { *out = INET_LOOPBACK; return 0; }
    touch();
    if (inet_state() != INET_ST_UP) {
        int r = inet_wait_up(timeout_ms < 0 ? 10000 : timeout_ms);
        if (r < 0) return r;
    }
    return dns_resolve(host, out, timeout_ms);
}

static uint16_t g_ping_seq;
static int ping_cond(void *a) { return g_ping_seen_seq == *(int *)a; }

int inet_ping(inet_ip ip, int timeout_ms) {
    touch();
    if (!inet_is_local(ip) && inet_state() != INET_ST_UP) return INET_ERR_NONET;
    if (!g_ping_id) g_ping_id = (uint16_t)(net_rand() | 1);
    int seq = ++g_ping_seq;
    uint8_t data[32];
    for (int i = 0; i < 32; i++) data[i] = (uint8_t)('a' + i % 23);
    g_ping_seen_seq = -1;
    uint64_t t0 = inet_plat_us();
    // The first echo may sit in the ARP queue; send another each second.
    uint64_t until = timeout_ms < 0 ? ~0ull : t0 + (uint64_t)timeout_ms * 1000;
    for (;;) {
        int r = icmp_echo(ip, g_ping_id, (uint16_t)seq, data, 32);
        if (r < 0) return r;
        uint64_t left = until - inet_plat_us();
        int w = left > 1000000 ? 1000 : (int)(left / 1000);
        r = inet_wait(ping_cond, &seq, w);
        if (r == 1) return (int)(inet_plat_us() - t0);
        if (r == INET_ERR_ABORTED) return r;
        if (inet_plat_us() >= until) return INET_ERR_TIMEOUT;
        if (arp_unreachable(ip)) return INET_ERR_UNREACH;
    }
}

// --- TCP ----------------------------------------------------------------------------------------
static int need_net(inet_ip ip) {
    if (inet_is_local(ip)) return 0;
    if (inet_state() == INET_ST_UP) return 0;
    return INET_ERR_NONET;
}

static int estab_cond(void *a) { return tcp_established(*(int *)a) != 0; }

int inet_tcp_connect(inet_ip ip, int port, int timeout_ms) {
    touch();
    int r = need_net(ip);
    if (r < 0) return r;
    if (ip == 0 || ip == 0xFFFFFFFFu) return INET_ERR_BADARG;
    int t = tcp_connect(ip, port);
    if (t < 0) return t;
    r = inet_wait(estab_cond, &t, timeout_ms);
    int st = tcp_established(t);
    if (r == 1 && st == 1) {
        int h = h_new(H_TCP, t);
        if (h < 0) tcp_abort(t);
        return h;
    }
    tcp_abort(t);
    if (st < 0) return st;
    if (r == INET_ERR_TIMEOUT && arp_unreachable(ip)) return INET_ERR_UNREACH;
    return r < 0 ? r : INET_ERR_TIMEOUT;
}

int inet_tcp_listen(int port) {
    touch();                                    // (no NIC needed: loopback still works)
    int t = tcp_listen(port);
    if (t < 0) return t;
    int h = h_new(H_LISTEN, t);
    if (h < 0) tcp_close(t);
    return h;
}

static int pending_cond(void *a) { return tcp_pending(*(int *)a) > 0; }

int inet_tcp_accept(int lh, int timeout_ms) {
    if (!h_ok(lh) || g_h[lh].type != H_LISTEN) return INET_ERR_BADARG;
    int li = g_h[lh].idx;
    int r = inet_wait(pending_cond, &li, timeout_ms);
    if (r != 1) return r;
    int t = tcp_accept(li);
    if (t < 0) return INET_ERR_TIMEOUT;
    int h = h_new(H_TCP, t);
    if (h < 0) tcp_abort(t);
    return h;
}

static int sendable_cond(void *a) { return tcp_sendable(*(int *)a) != 0; }

int inet_send(int h, const void *buf, int len, int timeout_ms) {
    if (!h_ok(h) || len < 0) return INET_ERR_BADARG;
    if (g_h[h].type != H_TCP) return INET_ERR_BADARG;
    touch();
    int t = g_h[h].idx;
    const uint8_t *p = (const uint8_t *)buf;
    int done = 0;
    uint64_t until = timeout_ms < 0 ? ~0ull : g_now + (uint64_t)timeout_ms * 1000;
    while (done < len) {
        int n = tcp_write(t, p + done, len - done);
        if (n < 0) return done ? done : n;
        done += n;
        if (done == len) break;
        int left = until == ~0ull ? -1 : (g_now >= until ? 0 : (int)((until - g_now) / 1000));
        int r = inet_wait(sendable_cond, &t, left);
        if (r != 1) return done ? done : r;
    }
    inet_poll();                                // get the first segments moving
    return done;
}

static int readable_cond(void *a) { return tcp_readable(*(int *)a) != 0; }

static int udp_cond(void *a) { return udp_ep_next_len(*(int *)a) >= 0; }

int inet_recv(int h, void *buf, int max, int timeout_ms) {
    if (!h_ok(h) || max < 0) return INET_ERR_BADARG;
    if (g_h[h].type == H_UDP) return inet_udp_recv(h, buf, max, 0, 0, timeout_ms);
    if (g_h[h].type != H_TCP) return INET_ERR_BADARG;
    int t = g_h[h].idx;
    int r = inet_wait(readable_cond, &t, timeout_ms);
    if (r != 1) return r;
    r = tcp_read(t, (uint8_t *)buf, max);
    return r == INET_ERR_CLOSED ? 0 : r;        // end of stream reads as 0
}

typedef struct { int t; int max; } line_arg;
static int line_cond(void *a) {
    line_arg *l = (line_arg *)a;
    int r = tcp_readable(l->t);
    return r < 0 || r >= l->max - 1 || tcp_find_byte(l->t, '\n') >= 0;
}

int inet_recv_line(int h, char *buf, int max, int timeout_ms) {
    if (!h_ok(h) || g_h[h].type != H_TCP || max < 2) return INET_ERR_BADARG;
    int t = g_h[h].idx;
    line_arg la = { t, max };
    int r = inet_wait(line_cond, &la, timeout_ms);
    if (r != 1) return r;
    int nl = tcp_find_byte(t, '\n');
    int avail = tcp_readable(t);
    if (avail < 0) return avail;                 // ended with nothing left
    int take = nl >= 0 ? nl + 1 : avail;         // through the LF, or what is there
    if (take > max - 1) take = max - 1;
    int n = tcp_read(t, (uint8_t *)buf, take);
    if (n < 0) return n;
    if (n > 0 && buf[n - 1] == '\n') n--;
    if (n > 0 && buf[n - 1] == '\r') n--;
    buf[n] = 0;
    return n;
}

// --- UDP ------------------------------------------------------------------------------------------
int inet_udp_open(int port) {
    touch();
    int ep = udp_ep_open(port);
    if (ep < 0) return ep;
    int h = h_new(H_UDP, ep);
    if (h < 0) udp_ep_close(ep);
    return h;
}

int inet_udp_send(int h, inet_ip ip, int port, const void *buf, int len) {
    if (!h_ok(h) || g_h[h].type != H_UDP) return INET_ERR_BADARG;
    touch();
    int r = need_net(ip);
    if (r < 0 && ip != 0xFFFFFFFFu) return r;
    r = udp_output(udp_ep_port(g_h[h].idx), ip, port, buf, len);
    inet_poll();
    return r < 0 ? r : len;
}

int inet_udp_recv(int h, void *buf, int max, inet_ip *ip, int *port, int timeout_ms) {
    if (!h_ok(h) || g_h[h].type != H_UDP || max < 0) return INET_ERR_BADARG;
    int ep = g_h[h].idx;
    int r = inet_wait(udp_cond, &ep, timeout_ms);
    if (r != 1) return r;
    return udp_ep_recv(ep, buf, max, ip, port);
}

// --- status ---------------------------------------------------------------------------------------
int inet_avail(int h) {
    if (!h_ok(h)) return INET_ERR_BADARG;
    inet_poll();
    switch (g_h[h].type) {
        case H_TCP:    return tcp_readable(g_h[h].idx);
        case H_LISTEN: return tcp_pending(g_h[h].idx);
        case H_UDP:    { int n = udp_ep_next_len(g_h[h].idx); return n < 0 ? 0 : n; }
    }
    return INET_ERR_BADARG;
}

int inet_peer(int h, inet_ip *ip, int *port) {
    if (!h_ok(h)) return INET_ERR_BADARG;
    if (g_h[h].type == H_UDP) udp_ep_last(g_h[h].idx, ip, port);
    else tcp_peer(g_h[h].idx, ip, port);
    return 0;
}

int inet_local_port(int h) {
    if (!h_ok(h)) return INET_ERR_BADARG;
    return g_h[h].type == H_UDP ? udp_ep_port(g_h[h].idx) : tcp_local_port(g_h[h].idx);
}

const char *inet_strerror(int e) {
    switch (e) {
        case 0:                 return "OK";
        case INET_ERR_NONET:    return "No network";
        case INET_ERR_TIMEOUT:  return "Timed out";
        case INET_ERR_REFUSED:  return "Connection refused";
        case INET_ERR_RESET:    return "Connection reset";
        case INET_ERR_CLOSED:   return "Connection closed";
        case INET_ERR_NOHOST:   return "Unknown host";
        case INET_ERR_BADARG:   return "Bad network argument";
        case INET_ERR_NOSLOT:   return "Too many connections";
        case INET_ERR_INUSE:    return "Port in use";
        case INET_ERR_UNREACH:  return "Host unreachable";
        case INET_ERR_ABORTED:  return "Interrupted";
    }
    return "Network error";
}
