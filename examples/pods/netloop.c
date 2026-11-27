/* netloop - the <net.h> API talking to itself over 127.0.0.1.
 *
 * A server and a client in one program, no network cable needed (it runs under
 * QEMU too): listen, connect, accept, then lines and bulk data both ways, a
 * datagram, and the error a closed port gives. Build: tools/podcc.sh netloop.c
 * NETLOOP.POD, then RUN "NETLOOP.POD".
 */
#include <stdio.h>
#include <string.h>
#include <net.h>
#include <pod.h>

POD_NEEDS(CAP_CONSOLE | CAP_NET, "CONSOLE=report; NET=loopback TCP and UDP")

static int fails;
static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) fails++;
}

int main(void) {
    net_t server = net_listen(7000);
    check(server > 0, "listen on port 7000");

    net_t client = net_open("localhost", 7000);
    check(client > 0, "connect to localhost:7000");
    net_t conn = net_accept(server);
    check(conn > 0, "accept the connection");

    net_printf(client, "hello %s, %d\r\n", "server", 42);
    char line[64];
    check(net_read_line(conn, line, sizeof line) > 0 && !strcmp(line, "hello server, 42"),
          "a line from client to server");

    static char big[40000], back[40000];
    for (int i = 0; i < (int)sizeof big; i++) big[i] = (char)(i * 13);
    // Larger than the socket buffers: the writer has to wait for the reader, so
    // send in slices and drain in between.
    int sent = 0, got = 0;
    net_timeout(conn, 0);                                   // poll the reading side
    while (got < (int)sizeof big) {
        if (sent < (int)sizeof big) {
            int chunk = (int)sizeof big - sent < 8000 ? (int)sizeof big - sent : 8000;
            if (net_write(client, big + sent, chunk) == chunk) sent += chunk;
        }
        int r = net_read(conn, back + got, (int)sizeof back - got);
        if (r > 0) got += r;
        else if (r != NET_TIMEOUT) break;
    }
    check(got == (int)sizeof big && !memcmp(big, back, sizeof big), "40000 bytes intact");
    net_timeout(conn, 10000);

    net_print(conn, "bye\n");
    net_close(conn);
    check(net_read_line(client, line, sizeof line) == 3 && !strcmp(line, "bye"), "reply before close");
    check(net_read_line(client, line, sizeof line) == NET_CLOSED, "end of stream after close");
    net_close(client);
    net_close(server);

    net_t u = net_udp(7001);
    check(net_udp_send("127.0.0.1", 7001, "datagram", 8) == 8, "send a datagram");
    char from[24], d[16];
    int n = net_recv_from(u, d, sizeof d, from, sizeof from);
    check(n == 8 && !memcmp(d, "datagram", 8), "receive it");
    printf("      from %s\n", from);
    net_close(u);

    int r = net_open("127.0.0.1", 7999);
    check(r == NET_REFUSED, "closed port is refused");
    printf("      (%s)\n", net_error(r));
    printf("ping localhost: %.3f ms\n", net_ping("localhost"));
    printf("%s\n", fails ? "SOME CHECKS FAILED" : "all checks passed");
    return fails;
}
