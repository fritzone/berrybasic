// Host backend for include/inet.h: the BerryBasiC network contract over the
// host's own BSD sockets, so networked BASIC programs (and the interpreter's
// NET* keywords under test) run unchanged in basic_host / basic_sdl. The host OS
// owns the configuration: DHCP/static calls are no-ops and the address shown is
// the first non-loopback IPv4 interface. Waits are poll()ed in 20 ms slices so
// the abort predicate (Ctrl+C in the interpreter) is honoured, as on the Pi.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "inet.h"

#define H_MAX 32
enum { H_FREE, H_TCP, H_LISTEN, H_UDP };

static struct {
    int       type, fd, eof;
    inet_ip peer_ip;
    int       peer_port;
    unsigned  seq;
} g_h[H_MAX + 1];
static unsigned g_hseq;
static int    (*g_abort)(void);

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int h_ok(int h, int type) { return h >= 1 && h <= H_MAX && g_h[h].type != H_FREE && (!type || g_h[h].type == type); }

static int h_new(int type, int fd) {
    for (int h = 1; h <= H_MAX; h++)
        if (g_h[h].type == H_FREE) {
            g_h[h].type = type; g_h[h].fd = fd; g_h[h].eof = 0;
            g_h[h].peer_ip = 0; g_h[h].peer_port = 0; g_h[h].seq = ++g_hseq;
            return h;
        }
    close(fd);
    return INET_ERR_NOSLOT;
}

static int map_errno(int e) {
    switch (e) {
        case ECONNREFUSED: return INET_ERR_REFUSED;
        case ECONNRESET: case EPIPE: return INET_ERR_RESET;
        case ETIMEDOUT: return INET_ERR_TIMEOUT;
        case EADDRINUSE: return INET_ERR_INUSE;
        case EHOSTUNREACH: case ENETUNREACH: return INET_ERR_UNREACH;
        case ENETDOWN: return INET_ERR_NONET;
        case EMFILE: case ENFILE: case ENOBUFS: return INET_ERR_NOSLOT;
    }
    return INET_ERR_BADARG;
}

// Wait for `ev` on fd: 1 ready, INET_ERR_TIMEOUT, or INET_ERR_ABORTED.
static int wait_fd(int fd, short ev, int timeout_ms) {
    long long until = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    for (;;) {
        int slice = 20;
        if (until >= 0) {
            long long left = until - now_ms();
            if (left <= 0) slice = 0; else if (left < slice) slice = (int)left;
        }
        struct pollfd p = { fd, ev, 0 };
        int r = poll(&p, 1, slice);
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return INET_ERR_BADARG;
        if (g_abort && g_abort()) return INET_ERR_ABORTED;
        if (until >= 0 && now_ms() >= until) return INET_ERR_TIMEOUT;
    }
}

static struct sockaddr_in sa(inet_ip ip, int port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(ip);
    return a;
}

static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

// --- lifecycle / configuration ------------------------------------------------------
int  inet_init(const unsigned char mac[6]) { (void)mac; return 1; }
void inet_poll(void) { }
int  inet_events(void) { return 0; }
void inet_set_abort(int (*fn)(void)) { g_abort = fn; }
int  inet_dhcp_active(void) { return 1; }
void inet_set_static(inet_ip ip, inet_ip mask, inet_ip gw, inet_ip dns) { (void)ip; (void)mask; (void)gw; (void)dns; }
void inet_use_dhcp(void) { }
const unsigned char *inet_mac(void) { return 0; }
int  inet_link_speed(void) { return 0; }
void inet_diag(void) { }

static inet_ip read_gw(void) {
    FILE *f = fopen("/proc/net/route", "r");
    if (!f) return 0;
    char line[256]; unsigned dst, gw, flags; char ifn[64];
    inet_ip r = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %x %x %x", ifn, &dst, &gw, &flags) == 4 && dst == 0 && (flags & 2)) {
            r = ntohl(gw); break;
        }
    fclose(f);
    return r;
}

static inet_ip read_dns(void) {
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) return 0;
    char line[256], ip[64]; inet_ip r = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "nameserver %63s", ip) == 1 && inet_parse(ip, &r)) break;
    fclose(f);
    return r;
}

int inet_config(inet_ip *ip, inet_ip *mask, inet_ip *gw, inet_ip *dns) {
    inet_ip a = 0, m = 0;
    struct ifaddrs *ifa = 0;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *i = ifa; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK)) continue;
            if (!(i->ifa_flags & IFF_UP)) continue;
            a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
            if (i->ifa_netmask) m = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
            break;
        }
        freeifaddrs(ifa);
    }
    if (ip) *ip = a;
    if (mask) *mask = m;
    if (gw) *gw = read_gw();
    if (dns) *dns = read_dns();
    return a ? INET_ST_UP : INET_ST_NOADDR;   // loopback still works either way
}

int inet_state(void) { return inet_config(0, 0, 0, 0); }
int inet_wait_up(int timeout_ms) { (void)timeout_ms; return 0; }

// --- names ---------------------------------------------------------------------------------
int inet_parse(const char *s, inet_ip *out) {
    inet_ip a = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return 0;
        unsigned v = 0; int d = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s++ - '0'); if (++d > 3) return 0; }
        if (v > 255) return 0;
        a = (a << 8) | v;
        if (part < 3) { if (*s != '.') return 0; s++; }
    }
    if (*s) return 0;
    *out = a;
    return 1;
}

int inet_format(inet_ip a, char *out) {
    return sprintf(out, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
}

int inet_resolve(const char *host, inet_ip *out, int timeout_ms) {
    (void)timeout_ms;
    if (!host || !*host || !out) return INET_ERR_BADARG;
    if (inet_parse(host, out)) return 0;
    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, 0, &hints, &res) != 0 || !res) return INET_ERR_NOHOST;
    *out = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(res);
    return 0;
}

// Unprivileged ICMP ("ping socket"); refused when net.ipv4.ping_group_range excludes us.
int inet_ping(inet_ip ip, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) return INET_ERR_NONET;
    unsigned char pkt[40] = { 8, 0 };
    pkt[7] = 1;                                         // seq 1; the kernel sets id + checksum
    struct sockaddr_in to = sa(ip, 0);
    long long t0 = now_ms();
    struct timespec ts0; clock_gettime(CLOCK_MONOTONIC, &ts0);
    if (sendto(fd, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to) < 0) { int e = errno; close(fd); return map_errno(e); }
    for (;;) {
        int left = timeout_ms < 0 ? -1 : (int)(timeout_ms - (now_ms() - t0));
        if (timeout_ms >= 0 && left <= 0) { close(fd); return INET_ERR_TIMEOUT; }
        int r = wait_fd(fd, POLLIN, left);
        if (r != 1) { close(fd); return r; }
        unsigned char in[256];
        if (recv(fd, in, sizeof in, 0) >= 8 && in[0] == 0) {
            struct timespec ts1; clock_gettime(CLOCK_MONOTONIC, &ts1);
            close(fd);
            return (int)((ts1.tv_sec - ts0.tv_sec) * 1000000 + (ts1.tv_nsec - ts0.tv_nsec) / 1000);
        }
    }
}

// --- TCP ------------------------------------------------------------------------------------
int inet_tcp_connect(inet_ip ip, int port, int timeout_ms) {
    if (port <= 0 || port > 65535 || ip == 0) return INET_ERR_BADARG;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return map_errno(errno);
    nonblock(fd);
    struct sockaddr_in a = sa(ip, port);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) {
        int e = errno; close(fd); return map_errno(e);
    }
    int r = wait_fd(fd, POLLOUT, timeout_ms);
    if (r != 1) { close(fd); return r; }
    int err = 0; socklen_t el = sizeof err;
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
    if (err) { close(fd); return map_errno(err); }
    int h = h_new(H_TCP, fd);
    if (h > 0) { g_h[h].peer_ip = ip; g_h[h].peer_port = port; }
    return h;
}

int inet_tcp_listen(int port) {
    if (port <= 0 || port > 65535) return INET_ERR_BADARG;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return map_errno(errno);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = sa(0, port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 4) < 0) {
        int e = errno; close(fd); return map_errno(e);
    }
    nonblock(fd);
    return h_new(H_LISTEN, fd);
}

int inet_tcp_accept(int lh, int timeout_ms) {
    if (!h_ok(lh, H_LISTEN)) return INET_ERR_BADARG;
    int r = wait_fd(g_h[lh].fd, POLLIN, timeout_ms);
    if (r != 1) return r;
    struct sockaddr_in a; socklen_t al = sizeof a;
    int fd = accept(g_h[lh].fd, (struct sockaddr *)&a, &al);
    if (fd < 0) return errno == EAGAIN ? INET_ERR_TIMEOUT : map_errno(errno);
    nonblock(fd);
    int h = h_new(H_TCP, fd);
    if (h > 0) { g_h[h].peer_ip = ntohl(a.sin_addr.s_addr); g_h[h].peer_port = ntohs(a.sin_port); }
    return h;
}

int inet_send(int h, const void *buf, int len, int timeout_ms) {
    if (!h_ok(h, H_TCP) || len < 0) return INET_ERR_BADARG;
    long long until = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    int done = 0;
    while (done < len) {
        ssize_t n = send(g_h[h].fd, (const char *)buf + done, (size_t)(len - done), MSG_NOSIGNAL);
        if (n > 0) { done += (int)n; continue; }
        if (n < 0 && errno != EAGAIN && errno != EINTR) return done ? done : map_errno(errno);
        int left = until < 0 ? -1 : (int)(until - now_ms());
        if (until >= 0 && left <= 0) return done ? done : INET_ERR_TIMEOUT;
        int r = wait_fd(g_h[h].fd, POLLOUT, left);
        if (r != 1) return done ? done : r;
    }
    return done;
}

int inet_recv(int h, void *buf, int max, int timeout_ms) {
    if (h_ok(h, H_UDP)) return inet_udp_recv(h, buf, max, 0, 0, timeout_ms);
    if (!h_ok(h, H_TCP) || max < 0) return INET_ERR_BADARG;
    if (g_h[h].eof) return 0;
    int r = wait_fd(g_h[h].fd, POLLIN, timeout_ms);
    if (r != 1) return r;
    ssize_t n = recv(g_h[h].fd, buf, (size_t)max, 0);
    if (n == 0) { g_h[h].eof = 1; return 0; }
    if (n < 0) return errno == EAGAIN ? INET_ERR_TIMEOUT : map_errno(errno);
    return (int)n;
}

int inet_recv_line(int h, char *buf, int max, int timeout_ms) {
    if (!h_ok(h, H_TCP) || max < 2) return INET_ERR_BADARG;
    long long until = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    for (;;) {
        ssize_t n = g_h[h].eof ? 0 : recv(g_h[h].fd, buf, (size_t)(max - 1), MSG_PEEK | MSG_DONTWAIT);
        if (n < 0 && errno != EAGAIN) return map_errno(errno);
        int take = -1;
        if (n > 0) {
            char *nl = memchr(buf, '\n', (size_t)n);
            if (nl) take = (int)(nl - buf) + 1;
            else if (n == max - 1) take = (int)n;
        }
        if (n == 0) {                                      // peer closed
            g_h[h].eof = 1;
            return INET_ERR_CLOSED;
        }
        if (take < 0) {                                    // incomplete: wait for more
            // A final unterminated line: deliver it once the peer has closed.
            struct pollfd p = { g_h[h].fd, POLLIN | POLLRDHUP, 0 };
            if (n > 0 && poll(&p, 1, 0) > 0 && (p.revents & POLLRDHUP)) take = (int)n;
        }
        if (take > 0) {
            n = recv(g_h[h].fd, buf, (size_t)take, 0);
            if (n < 0) return map_errno(errno);
            int len = (int)n;
            if (len > 0 && buf[len - 1] == '\n') len--;
            if (len > 0 && buf[len - 1] == '\r') len--;
            buf[len] = 0;
            return len;
        }
        int left = until < 0 ? -1 : (int)(until - now_ms());
        if (until >= 0 && left <= 0) return INET_ERR_TIMEOUT;
        int slice = left > 5 || left < 0 ? 5 : left;
        if (n > 0) {                                   // part of a line is here: POLLIN
            poll(0, 0, slice);                         // would fire at once, so just nap
            if (g_abort && g_abort()) return INET_ERR_ABORTED;
        } else if (wait_fd(g_h[h].fd, POLLIN, slice) == INET_ERR_ABORTED) {
            return INET_ERR_ABORTED;
        }
    }
}

// --- UDP ---------------------------------------------------------------------------------------
int inet_udp_open(int port) {
    if (port < 0 || port > 65535) return INET_ERR_BADARG;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return map_errno(errno);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    struct sockaddr_in a = sa(0, port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { int e = errno; close(fd); return map_errno(e); }
    nonblock(fd);
    return h_new(H_UDP, fd);
}

int inet_udp_send(int h, inet_ip ip, int port, const void *buf, int len) {
    if (!h_ok(h, H_UDP) || len < 0 || len > 65507 || port <= 0 || port > 65535) return INET_ERR_BADARG;
    struct sockaddr_in a = sa(ip, port);
    ssize_t n = sendto(g_h[h].fd, buf, (size_t)len, 0, (struct sockaddr *)&a, sizeof a);
    return n < 0 ? map_errno(errno) : (int)n;
}

int inet_udp_recv(int h, void *buf, int max, inet_ip *ip, int *port, int timeout_ms) {
    if (!h_ok(h, H_UDP) || max < 0) return INET_ERR_BADARG;
    int r = wait_fd(g_h[h].fd, POLLIN, timeout_ms);
    if (r != 1) return r;
    struct sockaddr_in a; socklen_t al = sizeof a;
    ssize_t n = recvfrom(g_h[h].fd, buf, (size_t)max, MSG_TRUNC, (struct sockaddr *)&a, &al);
    if (n < 0) return errno == EAGAIN ? INET_ERR_TIMEOUT : map_errno(errno);
    g_h[h].peer_ip = ntohl(a.sin_addr.s_addr);
    g_h[h].peer_port = ntohs(a.sin_port);
    if (ip) *ip = g_h[h].peer_ip;
    if (port) *port = g_h[h].peer_port;
    return n > max ? max : (int)n;
}

// --- status -------------------------------------------------------------------------------------
int inet_avail(int h) {
    if (!h_ok(h, 0)) return INET_ERR_BADARG;
    int fd = g_h[h].fd;
    if (g_h[h].type == H_LISTEN) {
        struct pollfd p = { fd, POLLIN, 0 };
        return poll(&p, 1, 0) > 0 ? 1 : 0;
    }
    if (g_h[h].type == H_UDP) {
        char c;
        ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT | MSG_TRUNC);
        return n < 0 ? 0 : (int)n;
    }
    int n = 0;
    ioctl(fd, FIONREAD, &n);
    if (n > 0) return n;
    if (g_h[h].eof) return INET_ERR_CLOSED;
    char c;
    ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) { g_h[h].eof = 1; return INET_ERR_CLOSED; }
    if (r < 0 && errno != EAGAIN) return map_errno(errno);
    return 0;
}

int inet_peer(int h, inet_ip *ip, int *port) {
    if (!h_ok(h, 0)) return INET_ERR_BADARG;
    if (ip) *ip = g_h[h].peer_ip;
    if (port) *port = g_h[h].peer_port;
    return 0;
}

int inet_local_port(int h) {
    if (!h_ok(h, 0)) return INET_ERR_BADARG;
    struct sockaddr_in a; socklen_t al = sizeof a;
    if (getsockname(g_h[h].fd, (struct sockaddr *)&a, &al) < 0) return map_errno(errno);
    return ntohs(a.sin_port);
}

int inet_close(int h) {
    if (!h_ok(h, 0)) return INET_ERR_BADARG;
    close(g_h[h].fd);
    g_h[h].type = H_FREE;
    return 0;
}

unsigned inet_mark(void) { return g_hseq; }
void inet_close_since(unsigned mark) {
    for (int h = 1; h <= H_MAX; h++) if (g_h[h].type != H_FREE && g_h[h].seq > mark) inet_close(h);
}
void inet_close_all(void) { inet_close_since(0); }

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
