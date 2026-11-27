/* wget - fetch a web page over HTTP and print it or save it.
 *
 *   wget example.com                    print the page
 *   wget http://10.0.0.2:8000/a.txt A.TXT   save it to a file
 *
 * A demonstration of <net.h>: the whole download is one net_open, one
 * net_printf and a read loop - no sockets, address structures or byte orders.
 */
#include <stdio.h>
#include <string.h>
#include <net.h>
#include <pod.h>

POD_NEEDS(CAP_CONSOLE | CAP_FILES | CAP_HEAP | CAP_NET,
          "CONSOLE=progress and output; FILES=save the download; HEAP=fopen's FILE; NET=HTTP")

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: wget URL [FILE]\n");
        return 1;
    }
    const char *url = argv[1];
    if (strncmp(url, "http://", 7) == 0) url += 7;
    else if (strstr(url, "://")) { printf("wget: only http:// is supported\n"); return 1; }

    char host[128];
    int n = 0, port = 80;
    while (*url && *url != '/' && *url != ':' && n < (int)sizeof host - 1) host[n++] = *url++;
    host[n] = 0;
    if (*url == ':') { url++; port = 0; while (*url >= '0' && *url <= '9') port = port * 10 + (*url++ - '0'); }
    const char *path = *url ? url : "/";

    if (!net_online()) net_wait_online(5000);        /* just after boot: give DHCP a moment */

    net_t c = net_open(host, port);
    if (c < 0) {
        printf("wget: %s: %s%s\n", host, net_error(c),
               c == NET_NONET ? " (see NETSTAT)" : "");
        return 1;
    }
    net_printf(c, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: BerryBasiC-wget\r\n"
                  "Connection: close\r\n\r\n", path, host);

    char line[512];
    if (net_read_line(c, line, sizeof line) < 0) { printf("wget: no reply\n"); net_close(c); return 1; }
    if (!strstr(line, " 200")) printf("wget: %s\n", line);        // not OK: say what it was
    long size = -1;
    while (net_read_line(c, line, sizeof line) > 0)                // headers until the blank line
        if (strncmp(line, "Content-Length:", 15) == 0 || strncmp(line, "content-length:", 15) == 0)
            size = 0, sscanf(line + 15, "%ld", &size);

    FILE *out = stdout;
    if (argc > 2 && !(out = fopen(argv[2], "w"))) { printf("wget: cannot create %s\n", argv[2]); return 1; }

    static char buf[8192];
    long total = 0, shown = 0;
    int r;
    while ((r = net_read(c, buf, sizeof buf)) > 0) {
        fwrite(buf, 1, (size_t)r, out);
        total += r;
        // Redraw the progress line every 32 KB: drawing it per read costs more
        // than the download itself.
        if (out != stdout && (total - shown >= 32768 || total == size)) {
            shown = total;
            if (size > 0) printf("\r%ld / %ld bytes", total, size);
            else          printf("\r%ld bytes", total);
        }
    }
    if (out != stdout && total != shown) printf("\r%ld bytes", total);
    net_close(c);
    if (out != stdout) { fclose(out); printf("\nsaved %s\n", argv[2]); }
    if (r < 0) { printf("wget: %s\n", net_error(r)); return 1; }
    return 0;
}
