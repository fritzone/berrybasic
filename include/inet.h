#ifndef INET_H
#define INET_H

// ---------------------------------------------------------------------------
// Internet layer: the platform contract the interpreter (BASIC NET* keywords,
// the POD/seed CAP_NET services) is written against.
//
//   Pi    : net/*.c - BerryBasiC's own IPv4 stack (ARP, ICMP, UDP, TCP, DHCP,
//           DNS) over the Ethernet layer (include/eth.h).
//   host  : host/inet_host.c - the same contract over the host's BSD sockets, so
//           networked BASIC programs run unchanged in basic_host / basic_sdl.
//
// Deliberately NOT the Berkeley socket API: there are no sockaddr structures,
// byte orders, address families or option calls. An address is one 32-bit
// number in ordinary (host) order, a connection is one small integer handle,
// and every call that can wait takes its timeout directly. Uses builtin types
// only, so it is shared unchanged with the services table (berry_services.h).
//
// Timeouts are in milliseconds: 0 = don't wait (poll), < 0 = wait without limit
// (a BASIC program can still be stopped with Ctrl+C, see inet_set_abort).
// ---------------------------------------------------------------------------

typedef unsigned int inet_ip;     // a.b.c.d == (a<<24)|(b<<16)|(c<<8)|d

// Error results (all negative). inet_strerror() turns one into text.
#define INET_ERR_NONET    -1        // no network (no interface / link / address)
#define INET_ERR_TIMEOUT  -2        // nothing happened within the timeout
#define INET_ERR_REFUSED  -3        // the remote end refused the connection
#define INET_ERR_RESET    -4        // the connection was reset / aborted
#define INET_ERR_CLOSED   -5        // the connection is closed (or not connected)
#define INET_ERR_NOHOST   -6        // the name could not be resolved
#define INET_ERR_BADARG   -7        // bad handle, port, address or length
#define INET_ERR_NOSLOT   -8        // too many open connections / endpoints
#define INET_ERR_INUSE    -9        // the local port is already taken
#define INET_ERR_UNREACH  -10       // no route to the host (ARP got no answer)
#define INET_ERR_ABORTED  -11       // the wait was interrupted (Ctrl+C)

// inet_state() values: how far the network has come up.
#define INET_ST_NONIC     0         // no network interface at all
#define INET_ST_NOLINK    1         // interface present, cable unplugged
#define INET_ST_NOADDR    2         // link up, waiting for an address (DHCP)
#define INET_ST_UP        3         // configured: ready to talk

// inet_events() bits, for the console to show notifications.
#define INET_EV_LINK      0x1       // link went up or down
#define INET_EV_ADDR      0x2       // an address was acquired (or lost)
#define INET_EV_DIAG      0x4       // diagnostics were logged (worth persisting)

// --- lifecycle / configuration ----------------------------------------------
int  inet_init(const unsigned char mac[6]);   // Pi: bring the stack up; 1 = NIC present
void inet_poll(void);                // pump the stack (RX, timers); cheap, call often
int  inet_events(void);              // INET_EV_* since the last call (then cleared)
int  inet_state(void);               // INET_ST_*
// Current configuration; any pointer may be 0. Returns inet_state().
int  inet_config(inet_ip *ip, inet_ip *mask, inet_ip *gw, inet_ip *dns);
int  inet_dhcp_active(void);         // 1 = address from DHCP, 0 = static
void inet_set_static(inet_ip ip, inet_ip mask, inet_ip gw, inet_ip dns);
void inet_use_dhcp(void);            // (re)start DHCP
int  inet_wait_up(int timeout_ms);   // wait for INET_ST_UP; 0 ok or an error
const unsigned char *inet_mac(void); // the interface MAC (6 bytes), or 0
int  inet_link_speed(void);          // Mbit/s, 0 while down
void inet_diag(void);                // log NIC registers/counters + stack state

// A predicate polled during every wait; nonzero aborts it with INET_ERR_ABORTED.
// The interpreter installs one that watches for Ctrl+C.
void inet_set_abort(int (*fn)(void));

// --- names and addresses --------------------------------------------------------
// Parse "a.b.c.d" (the whole string). 1 = ok.
int  inet_parse(const char *s, inet_ip *out);
// Format as "a.b.c.d" into out (>= 16 bytes); returns the length.
int  inet_format(inet_ip a, char *out);
// Resolve a host name - dotted quad, "localhost", or a DNS name. 0 = ok.
int  inet_resolve(const char *host, inet_ip *out, int timeout_ms);
// ICMP echo: round-trip time in microseconds (>= 0), or an error.
int  inet_ping(inet_ip ip, int timeout_ms);

// --- connections ----------------------------------------------------------------
// All endpoints share one handle space (small positive ints).
int  inet_tcp_connect(inet_ip ip, int port, int timeout_ms);   // -> handle
int  inet_tcp_listen(int port);                    // -> listening handle
int  inet_tcp_accept(int listener, int timeout_ms);// -> new connection handle
int  inet_udp_open(int port);                      // 0 = any free port -> handle

// TCP: queue all `len` bytes, waiting for buffer space as needed. Returns len, or
// the count queued before the timeout/error (an error if none were).
// UDP: not used (see inet_udp_send).
int  inet_send(int h, const void *buf, int len, int timeout_ms);
// TCP: whatever has arrived (up to max), waiting up to the timeout for the first
// byte. Returns >0 bytes, 0 = the peer closed (end of stream), or an error.
// UDP: one datagram (truncated to max), as inet_udp_recv without the sender.
int  inet_recv(int h, void *buf, int max, int timeout_ms);
// TCP: one line, without its CR/LF terminator, NUL-terminated (max includes the
// NUL; a longer line is returned in max-1 pieces). Returns the length, or
// INET_ERR_CLOSED at the end of the stream, or an error. A final unterminated
// line is returned when the peer closes.
int  inet_recv_line(int h, char *buf, int max, int timeout_ms);
// UDP datagrams to / from any host. ip/port out-pointers may be 0.
int  inet_udp_send(int h, inet_ip ip, int port, const void *buf, int len);
int  inet_udp_recv(int h, void *buf, int max, inet_ip *ip, int *port, int timeout_ms);

// Bytes ready to read now (TCP), size of the next datagram (UDP), pending
// connections (listener). INET_ERR_CLOSED when a TCP stream has ended and
// nothing is left to read; other errors as usual. Never waits.
int  inet_avail(int h);
// The remote end of a connection (or last datagram's sender). 0 = ok.
int  inet_peer(int h, inet_ip *ip, int *port);
int  inet_local_port(int h);         // the local port, or an error
int  inet_close(int h);              // TCP: graceful close (FIN) in the background
void inet_close_all(void);

// Handles are created with a rising sequence number. inet_mark() returns the
// current one; inet_close_since(mark) closes every handle created after it (the
// POD loader uses this to clean up after a program that forgot to close).
unsigned inet_mark(void);
void inet_close_since(unsigned mark);

const char *inet_strerror(int err);

#endif
