// Interop tests for BerryBasiC's IP stack against Linux, run by net/test/run.sh
// inside an unprivileged network namespace (tap0 = 10.0.2.1, dnsmasq for DHCP and
// DNS, Python echo/blob servers). Exercises exactly the include/inet.h API the
// interpreter uses.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "inet.h"

extern int tap_verbose;
void tap_set_loss(int pct);
uint64_t inet_plat_us(void);

static int g_fail, g_pass;

#define CHECK(cond, ...) do { if (cond) { g_pass++; printf("  ok   "); } \
    else { g_fail++; printf("  FAIL "); } printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static const inet_ip HOST = (10u << 24) | (0u << 16) | (2u << 8) | 1u;   // 10.0.2.1

static void ipstr(inet_ip a, char *b) { inet_format(a, b); }

static unsigned char pattern(long i) { return (unsigned char)((i * 7 + (i >> 8)) & 0xFF); }

static void test_echo_bulk(int loss, int size) {
    tap_set_loss(loss);
    int h = inet_tcp_connect(HOST, 7777, 10000);
    CHECK(h > 0, "connect echo server (loss %d%%) -> %d", loss, h);
    if (h <= 0) { tap_set_loss(0); return; }
    unsigned char *out = malloc((size_t)size), *in = malloc((size_t)size);
    for (int i = 0; i < size; i++) out[i] = (unsigned char)rand();
    uint64_t t0 = inet_plat_us();
    // Interleave sending and receiving so neither side's window stalls the other.
    int sent = 0, got = 0;
    while (got < size) {
        if (sent < size) {
            int chunk = size - sent < 4000 ? size - sent : 4000;
            int r = inet_send(h, out + sent, chunk, 0);
            if (r > 0) sent += r;
            else if (r < 0 && r != INET_ERR_TIMEOUT) { printf("    send error %s\n", inet_strerror(r)); break; }
        }
        int r = inet_recv(h, in + got, size - got, sent < size ? 0 : 15000);
        if (r > 0) got += r;
        else if (r != INET_ERR_TIMEOUT) { printf("    recv %d (%s)\n", r, inet_strerror(r)); break; }
        else if (sent == size) break;
    }
    double s = (double)(inet_plat_us() - t0) / 1e6;
    CHECK(got == size && memcmp(in, out, (size_t)size) == 0,
          "echo %d bytes intact (got %d) in %.2fs = %.0f KB/s", size, got, s, size / 1024.0 / (s > 0 ? s : 1));
    extern unsigned g_tcp_rto, g_tcp_fastrx, g_tcp_ooo;
    printf("    retransmit timeouts %u, fast retransmits %u, out-of-order drops %u\n",
           g_tcp_rto, g_tcp_fastrx, g_tcp_ooo);
    inet_close(h);
    free(out); free(in);
    tap_set_loss(0);
}

int main(int argc, char **argv) {
    tap_verbose = getenv("NET_VERBOSE") != 0;
    (void)argc; (void)argv;
    char b[32];
    const unsigned char mac[6] = { 0x02, 0x42, 0x42, 0x00, 0x00, 0x01 };

    printf("== bring-up\n");
    CHECK(inet_init(mac) == 1, "inet_init");
    int r = inet_wait_up(15000);
    inet_ip ip, mask, gw, dns;
    inet_config(&ip, &mask, &gw, &dns);
    ipstr(ip, b);
    CHECK(r == 0 && (ip >> 8) == (HOST >> 8), "DHCP lease: %s", b);
    ipstr(gw, b);  CHECK(gw == HOST, "gateway %s", b);
    ipstr(dns, b); CHECK(dns == HOST, "dns %s", b);
    CHECK(mask == 0xFFFFFF00u, "mask");

    printf("== ICMP\n");
    r = inet_ping(HOST, 3000);
    CHECK(r >= 0, "ping 10.0.2.1: %d us", r);
    r = inet_ping((10u << 24) | (2u << 8) | 99u, 2500);
    CHECK(r == INET_ERR_UNREACH || r == INET_ERR_TIMEOUT, "ping absent host -> %s", inet_strerror(r));
    r = inet_ping(0x7F000001u, 1000);
    CHECK(r >= 0, "ping 127.0.0.1: %d us", r);

    printf("== DNS\n");
    inet_ip a = 0;
    r = inet_resolve("test.berry", &a, 5000);
    ipstr(a, b);
    CHECK(r == 0 && a == HOST, "resolve test.berry -> %s", b);
    r = inet_resolve("alias.berry", &a, 5000);
    ipstr(a, b);
    CHECK(r == 0 && a == HOST, "resolve CNAME alias.berry -> %s", b);
    r = inet_resolve("nope.berry", &a, 5000);
    CHECK(r == INET_ERR_NOHOST, "resolve nope.berry -> %s", inet_strerror(r));
    r = inet_resolve("1.2.3.4", &a, 0);
    CHECK(r == 0 && a == 0x01020304u, "dotted quad needs no DNS");

    printf("== TCP client\n");
    int h = inet_tcp_connect(HOST, 7777, 5000);
    CHECK(h > 0, "connect 10.0.2.1:7777 -> %d", h);
    r = inet_send(h, "hello berry\r\n", 13, 5000);
    CHECK(r == 13, "send line");
    char line[64];
    r = inet_recv_line(h, line, sizeof line, 5000);
    CHECK(r == 11 && strcmp(line, "hello berry") == 0, "recv_line -> \"%s\"", r >= 0 ? line : "?");
    int lp = inet_local_port(h);
    inet_ip pip; int pport;
    inet_peer(h, &pip, &pport);
    CHECK(lp >= 49152 && pip == HOST && pport == 7777, "peer/local port (%d -> %d)", lp, pport);
    inet_close(h);

    test_echo_bulk(0, 300000);
    test_echo_bulk(3, 120000);   // correctness under loss (both directions)

    h = inet_tcp_connect(HOST, 7778, 5000);
    CHECK(h > 0, "connect blob server");
    if (h > 0) {
        static unsigned char blob[1 << 20];
        uint64_t t0 = inet_plat_us();
        int got = 0;
        for (;;) {
            int n = inet_recv(h, blob + got, (int)sizeof blob - got, 10000);
            if (n <= 0) { r = n; break; }
            got += n;
        }
        double s = (double)(inet_plat_us() - t0) / 1e6;
        int okp = 1;
        for (int i = 0; i < got; i++) if (blob[i] != pattern(i)) { okp = 0; break; }
        CHECK(r == 0 && got == 500000 && okp, "download 500000 bytes to EOF (got %d, %.0f KB/s)",
              got, got / 1024.0 / (s > 0 ? s : 1));
        r = inet_recv(h, blob, 10, 100);
        CHECK(r == 0, "recv after EOF -> 0");
        CHECK(inet_avail(h) == INET_ERR_CLOSED, "avail after EOF -> closed");
        inet_close(h);
    }

    r = inet_tcp_connect(HOST, 7999, 5000);
    CHECK(r == INET_ERR_REFUSED, "connect closed port -> %s", inet_strerror(r));

    printf("== UDP\n");
    int u = inet_udp_open(0);
    CHECK(u > 0, "udp open");
    r = inet_udp_send(u, HOST, 7779, "datagram!", 9);
    CHECK(r == 9, "udp send");
    char ub[64]; inet_ip from; int fport;
    r = inet_udp_recv(u, ub, sizeof ub, &from, &fport, 3000);
    CHECK(r == 9 && memcmp(ub, "datagram!", 9) == 0 && from == HOST && fport == 7779, "udp echo back");
    inet_close(u);

    printf("== TCP server\n");
    int l = inet_tcp_listen(8888);
    CHECK(l > 0, "listen 8888");
    ipstr(ip, b);
    if (fork() == 0) {
        execlp("python3", "python3", "-c",
               "import socket,sys\n"
               "s=socket.create_connection((sys.argv[1],8888),5)\n"
               "s.sendall(b'from-linux\\n')\n"
               "d=s.recv(100)\n"
               "sys.exit(0 if d==b'ack\\n' else 1)\n", b, (char *)0);
        _exit(127);
    }
    int c = inet_tcp_accept(l, 8000);
    CHECK(c > 0, "accept -> %d", c);
    if (c > 0) {
        r = inet_recv_line(c, line, sizeof line, 5000);
        CHECK(r > 0 && strcmp(line, "from-linux") == 0, "server got \"%s\"", r > 0 ? line : "?");
        inet_send(c, "ack\n", 4, 2000);
        inet_close(c);
    }
    for (int i = 0; i < 100; i++) inet_poll(), usleep(10000);   // let the FIN go
    int st = 0;
    wait(&st);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "Linux client saw the reply");
    inet_close(l);

    printf("== loopback\n");
    l = inet_tcp_listen(9999);
    h = inet_tcp_connect(0x7F000001u, 9999, 3000);
    CHECK(h > 0, "connect 127.0.0.1:9999");
    c = inet_tcp_accept(l, 3000);
    CHECK(c > 0, "accept loopback");
    inet_send(h, "ping\n", 5, 1000);
    r = inet_recv_line(c, line, sizeof line, 2000);
    CHECK(r == 4 && strcmp(line, "ping") == 0, "loopback data");
    inet_close(h);
    r = inet_recv(c, line, sizeof line, 3000);
    CHECK(r == 0, "loopback EOF after close");
    inet_close(c);
    inet_close(l);
    h = inet_tcp_connect(ip, 9999, 3000);
    CHECK(h == INET_ERR_REFUSED, "connect own address, closed port -> %s", inet_strerror(h));

    printf("== %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
