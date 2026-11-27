#include "inet_int.h"

// ---------------------------------------------------------------------------
// DNS stub resolver (RFC 1035): A records over UDP, recursion desired.
//
// One query at a time (the API blocks anyway). Each try goes to the next
// configured server, 1.5 s apart; CNAME chains in the answer are followed by
// simply taking the first A record. Answers are cached (8 entries) for their
// TTL, capped at an hour; a name that does not exist is not cached.
// ---------------------------------------------------------------------------

#define CACHE_N   8
#define NAME_MAX_ 253
#define TRY_US    1500000ull

typedef struct {
    int       used;
    char      name[NAME_MAX_ + 1];
    inet_ip ip;
    uint64_t  expires;
} dns_entry;

static dns_entry g_cache[CACHE_N];
static int       g_rr;                  // round-robin replacement

static uint16_t  g_qid;
static int       g_port;
static int       g_done;                // 1 = answered, -1 = no such name / failure
static inet_ip g_answer;
static uint32_t  g_ttl;
static uint8_t   g_q[NAME_MAX_ + 2 + 16];

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int name_eq(const char *a, const char *b) {
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

void dns_flush(void) { for (int i = 0; i < CACHE_N; i++) g_cache[i].used = 0; }

// Skip a (possibly compressed) name; returns the offset just past it, or -1.
static int skip_name(const uint8_t *m, int len, int i) {
    for (int guard = 0; guard < 128; guard++) {
        if (i >= len) return -1;
        int c = m[i];
        if (c == 0) return i + 1;
        if ((c & 0xC0) == 0xC0) return i + 2 <= len ? i + 2 : -1;
        i += c + 1;
    }
    return -1;
}

static void on_reply(inet_ip src, int sport, const uint8_t *m, int len) {
    (void)src;
    if (sport != 53 || len < 12 || rd16(m) != g_qid || !(m[2] & 0x80) || g_done) return;
    int rcode = m[3] & 15;
    if (rcode != 0) { g_done = -1; return; }          // NXDOMAIN, SERVFAIL, ...
    int qd = rd16(m + 4), an = rd16(m + 6);
    int i = 12;
    for (int q = 0; q < qd; q++) {
        i = skip_name(m, len, i);
        if (i < 0 || i + 4 > len) return;
        i += 4;
    }
    for (int a = 0; a < an; a++) {
        i = skip_name(m, len, i);
        if (i < 0 || i + 10 > len) return;
        int type = rd16(m + i), cls = rd16(m + i + 2);
        uint32_t ttl = rd32(m + i + 4);
        int rdlen = rd16(m + i + 8);
        i += 10;
        if (i + rdlen > len) return;
        if (type == 1 && cls == 1 && rdlen == 4) {
            g_answer = rd32(m + i);
            g_ttl = ttl;
            g_done = 1;
            return;
        }
        i += rdlen;
    }
    g_done = -1;                                       // answered, but no A record
}

static int build_query(const char *name) {
    uint8_t *q = g_q;
    wr16(q, g_qid);
    wr16(q + 2, 0x0100);                               // standard query, recursion desired
    wr16(q + 4, 1); wr16(q + 6, 0); wr16(q + 8, 0); wr16(q + 10, 0);
    int i = 12;
    const char *s = name;
    while (*s) {
        const char *e = s;
        while (*e && *e != '.') e++;
        int n = (int)(e - s);
        if (n == 0 || n > 63 || i + n + 1 > (int)sizeof g_q - 5) return -1;
        q[i++] = (uint8_t)n;
        for (int k = 0; k < n; k++) q[i++] = (uint8_t)s[k];
        s = *e ? e + 1 : e;
    }
    q[i++] = 0;
    wr16(q + i, 1); wr16(q + i + 2, 1);                // type A, class IN
    return i + 4;
}

static int done_cond(void *arg) { (void)arg; return g_done != 0; }

int dns_resolve(const char *name, inet_ip *out, int timeout_ms) {
    int n = 0;
    while (name[n]) n++;
    if (n == 0 || n > NAME_MAX_) return INET_ERR_BADARG;
    if (name[n - 1] == '.') n--;                       // a trailing root dot is fine

    char nm[NAME_MAX_ + 1];
    for (int i = 0; i < n; i++) nm[i] = lower(name[i]);
    nm[n] = 0;

    for (int i = 0; i < CACHE_N; i++)
        if (g_cache[i].used && name_eq(g_cache[i].name, nm)) {
            if (g_now < g_cache[i].expires) { *out = g_cache[i].ip; return 0; }
            g_cache[i].used = 0;
        }

    if (!g_dns[0] && !g_dns[1]) return INET_ERR_NOHOST;
    if (g_port) udp_unbind_cb(g_port);
    g_port = udp_free_port();
    if (g_port < 0 || udp_bind_cb(g_port, on_reply) < 0) { g_port = 0; return INET_ERR_NOSLOT; }

    g_qid = (uint16_t)net_rand();
    int qlen = build_query(nm);
    if (qlen < 0) { udp_unbind_cb(g_port); g_port = 0; return INET_ERR_BADARG; }

    uint64_t until = timeout_ms < 0 ? ~0ull : g_now + (uint64_t)timeout_ms * 1000;
    int r = INET_ERR_TIMEOUT;
    g_done = 0;
    for (int attempt = 0; g_now < until; attempt++) {
        inet_ip srv = g_dns[attempt & 1] ? g_dns[attempt & 1] : g_dns[0] ? g_dns[0] : g_dns[1];
        udp_output(g_port, srv, 53, g_q, qlen);
        uint64_t left_us = until - g_now;
        int wait = (int)((left_us < TRY_US ? left_us : TRY_US) / 1000);
        r = inet_wait(done_cond, 0, wait);
        if (r == INET_ERR_ABORTED || g_done) break;
        if (attempt >= 5) break;
    }
    udp_unbind_cb(g_port);
    g_port = 0;
    if (r == INET_ERR_ABORTED) return r;
    if (g_done == 1) {
        *out = g_answer;
        dns_entry *e = &g_cache[g_rr];
        g_rr = (g_rr + 1) % CACHE_N;
        e->used = 1;
        net_copy(e->name, nm, n + 1);
        uint32_t ttl = g_ttl > 3600 ? 3600 : g_ttl;
        e->ip = g_answer;
        e->expires = g_now + (uint64_t)ttl * 1000000;
        return 0;
    }
    return g_done == -1 ? INET_ERR_NOHOST : INET_ERR_TIMEOUT;
}
