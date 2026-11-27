/* net.h - networking for PODs (and seeds), the easy way.
 *
 * This is not the Berkeley socket API, on purpose. There are no sockaddr
 * structures, no htons(), no getaddrinfo(), no select(), no setsockopt(): a host
 * is a string ("example.com" or "192.168.1.10"), a connection is a small int,
 * names are looked up for you, writes always send everything, lines come
 * already split, and each connection carries its own timeout.
 *
 *     #include <net.h>
 *     #include <pod.h>
 *     POD_NEEDS(CAP_CONSOLE | CAP_NET, "CONSOLE=output; NET=fetch a page")
 *
 *     int main(void) {
 *         net_t c = net_open("example.com", 80);
 *         if (c < 0) { printf("%s\n", net_error(c)); return 1; }
 *         net_printf(c, "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n");
 *         char line[256];
 *         while (net_read_line(c, line, sizeof line) >= 0) puts(line);
 *         net_close(c);
 *     }
 *
 * or, for the common case, just:   net_http_get("http://example.com/", buf, sizeof buf);
 *
 * Errors are negative NET_* codes (net_error() names them); anything >= 0 is
 * success. Waiting calls give up after the connection's timeout (10 s unless
 * net_timeout() says otherwise) and can always be interrupted with Ctrl+C.
 * Connections a program forgets to close are closed when it exits.
 * The POD needs CAP_NET (linking this library declares it).
 */
#ifndef NET_H
#define NET_H

typedef int net_t;              /* a connection, server or datagram endpoint (> 0) */

/* Error codes (always negative). */
#define NET_NONET     -1        /* no network: no cable / no address yet          */
#define NET_TIMEOUT   -2        /* nothing happened within the timeout            */
#define NET_REFUSED   -3        /* nobody is listening on that port                */
#define NET_RESET     -4        /* the other end aborted the connection            */
#define NET_CLOSED    -5        /* the connection has ended                        */
#define NET_NOHOST    -6        /* the host name could not be found                */
#define NET_BADARG    -7        /* bad handle, port or address                     */
#define NET_NOSLOT    -8        /* too many open connections                       */
#define NET_INUSE     -9        /* that port is already being listened on          */
#define NET_UNREACH   -10       /* no route to that host                           */
#define NET_ABORTED   -11       /* interrupted with Ctrl+C                         */

#define NET_FOREVER   -1        /* net_timeout(c, NET_FOREVER): never give up      */

/* --- the network itself ----------------------------------------------------- */
int         net_online(void);              /* 1 when the machine has an address    */
int         net_wait_online(int ms);       /* wait for that (after boot): 1 / 0     */
const char *net_my_ip(void);               /* "192.168.1.42", or "" when offline    */

/* --- talking to a server (TCP) ----------------------------------------------- */
net_t net_open(const char *host, int port);           /* connect                   */
int   net_write(net_t c, const void *data, int len);  /* send all of it -> len     */
int   net_print(net_t c, const char *text);           /* send a string             */
int   net_printf(net_t c, const char *fmt, ...);      /* send formatted text (2 KB) */
int   net_read(net_t c, void *buf, int max);          /* what has arrived; 0 = end */
int   net_read_line(net_t c, char *line, int max);    /* one line, no CR/LF, NUL-
                                                         terminated -> its length;
                                                         NET_CLOSED at the end     */
int   net_read_all(net_t c, void *buf, int max);      /* until the other end closes
                                                         (or buf is full) -> bytes */
int   net_ready(net_t c);                             /* bytes waiting, no waiting;
                                                         NET_CLOSED once ended     */
void  net_close(net_t c);
void  net_timeout(net_t c, int ms);                   /* this handle's wait limit:
                                                         0 = never wait (poll)     */
const char *net_peer(net_t c);                        /* "a.b.c.d:port"            */

/* --- being a server ----------------------------------------------------------- */
net_t net_listen(int port);                           /* accept connections here   */
net_t net_accept(net_t server);                       /* the next one, waiting up to
                                                         the server's timeout      */

/* --- datagrams (UDP) ---------------------------------------------------------- */
net_t net_udp(int port);                              /* 0 = any free port         */
int   net_send_to(net_t u, const char *host, int port, const void *data, int len);
int   net_recv_from(net_t u, void *buf, int max, char *from, int fromsz);
                                                      /* from = "a.b.c.d:port"     */
int   net_udp_send(const char *host, int port, const void *data, int len);
                                                      /* one-shot, no handle       */

/* --- tools -------------------------------------------------------------------- */
double      net_ping(const char *host);        /* round trip in ms, < 0 = error   */
int         net_lookup(const char *host, char ip[16]);     /* name -> "a.b.c.d"   */
const char *net_error(int code);               /* "Connection refused", ...       */

/* HTTP/1.0 GET of "http://host[:port]/path". The body (headers stripped) goes
 * into buf, NUL-terminated and truncated to max-1 bytes. Returns the HTTP status
 * (200, 404, ...) or a NET_* error. No https. */
int net_http_get(const char *url, char *buf, int max);

#endif
