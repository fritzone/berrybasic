/* ping - is that host there, and how far away is it?
 *
 *   ping 192.168.1.1          four echo requests, one a second, then a summary
 *   ping -c 10 example.com    ten of them
 *   ping -t router            keep going until a key is pressed
 *
 * Any key stops it early (the summary is still printed). Built on <net.h>: one
 * net_lookup, then net_ping in a loop.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <net.h>
#include <pod.h>

POD_NAME("ping")
POD_DESCRIPTION("send ICMP echo requests to a host")
POD_NEEDS(CAP_CONSOLE | CAP_NET, "CONSOLE=report and stop on a key; NET=ICMP echo")

static void usage(void) {
    printf("usage: ping [-c count | -t] host\n"
           "  -c N   send N requests (default 4)\n"
           "  -t     keep pinging until a key is pressed\n");
}

int main(int argc, char **argv) {
    int count = 4;
    const char *host = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t")) count = 0;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) count = atoi(argv[++i]);
        else if (argv[i][0] == '-') { usage(); return 1; }
        else host = argv[i];
    }
    if (!host || count < 0) { usage(); return 1; }

    if (!net_online() && strcmp(host, "localhost") && strncmp(host, "127.", 4))
        net_wait_online(5000);                       /* just after boot: let DHCP finish */

    char ip[16];
    int r = net_lookup(host, ip);
    if (r < 0) {
        printf("ping: %s: %s%s\n", host, net_error(r), r == NET_NONET ? " (see NETSTAT)" : "");
        return 1;
    }
    if (strcmp(host, ip)) printf("PING %s (%s)\n", host, ip);
    else                  printf("PING %s\n", ip);

    int sent = 0, got = 0;
    double min = 0, max = 0, sum = 0;
    for (int seq = 1; count == 0 || seq <= count; seq++) {
        double ms = net_ping(ip);
        sent++;
        if (ms >= 0) {
            got++;
            sum += ms;
            if (got == 1 || ms < min) min = ms;
            if (ms > max) max = ms;
            printf("reply from %s: seq=%d time=%.3f ms\n", ip, seq, ms);
        } else if ((int)ms == NET_ABORTED) {
            sent--;
            break;
        } else {
            printf("seq=%d: %s\n", seq, (int)ms == NET_TIMEOUT ? "no reply" : net_error((int)ms));
            if ((int)ms == NET_NONET) break;
        }
        if (count && seq == count) break;
        /* One second between requests; a key press ends the run. */
        if (berry_svc->inkey(100) >= 0) break;
    }

    printf("--- %s: %d sent, %d received, %d%% lost", host, sent, got,
           sent ? (sent - got) * 100 / sent : 0);
    if (got) printf(", time min/avg/max %.3f/%.3f/%.3f ms", min, sum / got, max);
    printf("\n");
    return got ? 0 : 1;
}
