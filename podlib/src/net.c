// <net.h> - the easy networking library for PODs and seeds, a thin layer over
// the ABI v27 net_* services. It adds what makes the raw services pleasant:
// host names everywhere (resolved here), a per-handle timeout so calls need no
// timeout argument, formatted output, whole-response reads and an HTTP GET.
#include "pod_rt.h"
#include <net.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef BERRY_SEED   /* the capability manifest is a POD concept; seeds get ungated services */
POD_NEEDS(CAP_NET, "NET=TCP/UDP networking")
#endif

#define DEFAULT_MS  10000
#define MAX_H       64

// Per-handle timeouts, stored as ms + 1 so the zero-initialised table means
// "default".
static int g_tmo[MAX_H];

static int tmo(net_t h) {
    if (h <= 0 || h >= MAX_H || g_tmo[h] == 0) return DEFAULT_MS;
    return g_tmo[h] - 1;
}

void net_timeout(net_t h, int ms) {
    if (h > 0 && h < MAX_H) g_tmo[h] = (ms < 0 ? -1 : ms) + 1;
}

static int fmt_ip(unsigned a, char *out) {
    return sprintf(out, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
}

// --- the network ------------------------------------------------------------------
int net_online(void) { return berry_svc->net_state(0, 0, 0, 0) == 3; }

int net_wait_online(int ms) { return berry_svc->net_wait_up(ms) == 0; }

const char *net_my_ip(void) {
    static char b[16];
    unsigned ip = 0;
    if (berry_svc->net_state(&ip, 0, 0, 0) != 3 || !ip) { b[0] = 0; return b; }
    fmt_ip(ip, b);
    return b;
}

static int resolve(const char *host, unsigned *ip) {
    if (!host || !*host) return NET_BADARG;
    return berry_svc->net_resolve(host, ip, 5000);
}

int net_lookup(const char *host, char ip[16]) {
    unsigned a;
    int r = resolve(host, &a);
    if (r < 0) { if (ip) ip[0] = 0; return r; }
    if (ip) fmt_ip(a, ip);
    return 0;
}

// --- TCP -----------------------------------------------------------------------------
net_t net_open(const char *host, int port) {
    unsigned ip;
    int r = resolve(host, &ip);
    if (r < 0) return r;
    return berry_svc->net_connect(ip, port, DEFAULT_MS);
}

int net_write(net_t c, const void *data, int len) {
    int r = berry_svc->net_send(c, data, len, tmo(c));
    return (r >= 0 && r < len) ? NET_TIMEOUT : r;
}

int net_print(net_t c, const char *text) { return net_write(c, text, (int)strlen(text)); }

// Formatted output of up to 2 KB per call (longer text: net_write it yourself).
int net_printf(net_t c, const char *fmt, ...) {
    static char b[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) return NET_BADARG;
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    return net_write(c, b, n);
}

int net_read(net_t c, void *buf, int max) { return berry_svc->net_recv(c, buf, max, tmo(c)); }

int net_read_line(net_t c, char *line, int max) {
    return berry_svc->net_recv_line(c, line, max, tmo(c));
}

int net_read_all(net_t c, void *buf, int max) {
    int got = 0;
    while (got < max) {
        int r = berry_svc->net_recv(c, (char *)buf + got, max - got, tmo(c));
        if (r == 0) break;                         // the other end finished
        if (r < 0) return got ? got : r;
        got += r;
    }
    return got;
}

int  net_ready(net_t c) { return berry_svc->net_avail(c); }

void net_close(net_t c) {
    berry_svc->net_close(c);
    if (c > 0 && c < MAX_H) g_tmo[c] = 0;
}

const char *net_peer(net_t c) {
    static char b[24];
    unsigned ip = 0; int port = 0;
    if (berry_svc->net_peer(c, &ip, &port) < 0) { b[0] = 0; return b; }
    sprintf(b + fmt_ip(ip, b), ":%d", port);
    return b;
}

net_t net_listen(int port) { return berry_svc->net_listen(port); }

net_t net_accept(net_t server) {
    net_t c = berry_svc->net_accept(server, tmo(server));
    return c;
}

// --- UDP ---------------------------------------------------------------------------------
net_t net_udp(int port) { return berry_svc->net_udp_open(port); }

int net_send_to(net_t u, const char *host, int port, const void *data, int len) {
    unsigned ip;
    int r = resolve(host, &ip);
    if (r < 0) return r;
    return berry_svc->net_udp_send(u, ip, port, data, len);
}

int net_recv_from(net_t u, void *buf, int max, char *from, int fromsz) {
    unsigned ip = 0; int port = 0;
    int r = berry_svc->net_udp_recv(u, buf, max, &ip, &port, tmo(u));
    if (from && fromsz > 0) {
        if (r >= 0) { char b[24]; sprintf(b + fmt_ip(ip, b), ":%d", port); snprintf(from, (size_t)fromsz, "%s", b); }
        else from[0] = 0;
    }
    return r;
}

int net_udp_send(const char *host, int port, const void *data, int len) {
    net_t u = net_udp(0);
    if (u < 0) return u;
    int r = net_send_to(u, host, port, data, len);
    net_close(u);
    return r;
}

// --- tools ---------------------------------------------------------------------------------
double net_ping(const char *host) {
    unsigned ip;
    int r = resolve(host, &ip);
    if (r < 0) return r;
    int us = berry_svc->net_ping(ip, 3000);
    return us < 0 ? (double)us : us / 1000.0;
}

const char *net_error(int code) {
    switch (code) {
        case NET_NONET:   return "No network";
        case NET_TIMEOUT: return "Timed out";
        case NET_REFUSED: return "Connection refused";
        case NET_RESET:   return "Connection reset";
        case NET_CLOSED:  return "Connection closed";
        case NET_NOHOST:  return "Unknown host";
        case NET_BADARG:  return "Bad network argument";
        case NET_NOSLOT:  return "Too many connections";
        case NET_INUSE:   return "Port in use";
        case NET_UNREACH: return "Host unreachable";
        case NET_ABORTED: return "Interrupted";
    }
    return code >= 0 ? "OK" : "Network error";
}

int net_http_get(const char *url, char *buf, int max) {
    if (!url || !buf || max < 1) return NET_BADARG;
    buf[0] = 0;
    if (strncmp(url, "http://", 7) == 0) url += 7;
    else if (strstr(url, "://")) return NET_BADARG;        // https & co: not supported

    char host[256];
    int port = 80, n = 0;
    while (*url && *url != '/' && *url != ':' && n < (int)sizeof host - 1) host[n++] = *url++;
    host[n] = 0;
    if (*url == ':') { port = 0; url++; while (*url >= '0' && *url <= '9') port = port * 10 + (*url++ - '0'); }
    const char *path = *url ? url : "/";

    net_t c = net_open(host, port);
    if (c < 0) return c;
    int r = net_printf(c, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: BerryBasiC\r\n"
                          "Connection: close\r\n\r\n", path, host);
    if (r < 0) { net_close(c); return r; }

    char line[512];
    r = net_read_line(c, line, sizeof line);              // "HTTP/1.x 200 OK"
    if (r < 0) { net_close(c); return r == NET_CLOSED ? NET_RESET : r; }
    int status = 0;
    const char *sp = strchr(line, ' ');
    if (sp) while (*++sp >= '0' && *sp <= '9') status = status * 10 + (*sp - '0');
    while ((r = net_read_line(c, line, sizeof line)) > 0) { }   // headers, up to the blank line
    int got = r < 0 ? 0 : net_read_all(c, buf, max - 1);
    buf[got < 0 ? 0 : got] = 0;
    net_close(c);
    return status ? status : NET_BADARG;
}
