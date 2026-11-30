#ifndef INET_INT_H
#define INET_INT_H

// ---------------------------------------------------------------------------
// Internals of BerryBasiC's IPv4 stack (net/*.c). Not a public header: the
// interpreter sees include/inet.h only.
//
//   inet.c  - configuration, the poll loop, handles, the blocking API
//   arp.c   - ARP cache + resolution (with a small queue of packets waiting)
//   ip.c    - IPv4 in/out, ICMP (echo), loopback
//   udp.c   - UDP endpoints (queued for the API, or callbacks for DHCP/DNS)
//   tcp.c   - TCP
//   dhcp.c  - DHCP client
//   dns.c   - DNS resolver (A records) with a small cache
//
// Everything is single-threaded and polled: inet_poll() drains received frames
// and runs the timers; blocking calls loop on it. The stack needs only the
// Ethernet layer (include/eth.h) and the three platform hooks below, so the same
// sources also build into the host-side TAP test harness (net/test/).
// ---------------------------------------------------------------------------

#include <stdint.h>
#include "eth.h"
#include "inet.h"

// --- platform hooks (net/plat_pi.c on the Pi; the test harness on Linux) ------
uint64_t inet_plat_us(void);          // monotonic microseconds
void     inet_plat_log(const char *s);// diagnostic log line (no newline added)
uint32_t inet_plat_seed(void);        // some entropy for ISNs / ports / xids

// --- logging --------------------------------------------------------------------
void net_log(const char *s);                       // "[NET] " + s + "\n"
void net_log_ip(const char *s, inet_ip a);       // "[NET] " + s + a.b.c.d
void net_log_num(const char *s, long v);

// --- small helpers ----------------------------------------------------------------
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
void     net_copy(void *dst, const void *src, int n);
void     net_zero(void *dst, int n);
uint32_t net_rand(void);

// Internet checksum: accumulate 16-bit big-endian words, then fold + invert.
uint32_t csum_add(uint32_t sum, const uint8_t *p, int n);
uint16_t csum_fold(uint32_t sum);
uint32_t csum_pseudo(inet_ip src, inet_ip dst, uint8_t proto, int len);

#define IP_PROTO_ICMP  1
#define IP_PROTO_TCP   6
#define IP_PROTO_UDP   17

#define IP_HLEN        20
#define IP_MTU         ETH_MTU                 // 1500
#define TCP_MSS        (IP_MTU - IP_HLEN - 20) // 1460
#define UDP_MAX_DATA   (IP_MTU - IP_HLEN - 8)  // 1472 (no fragmentation)

#define INET_LOOPBACK  0x7F000001u             // 127.0.0.1

// --- configuration (inet.c) --------------------------------------------------------
extern inet_ip g_ip, g_mask, g_gw;
extern inet_ip g_dns[2];
extern uint64_t  g_now;                        // inet_plat_us() at the last poll

void inet_set_addr(inet_ip ip, inet_ip mask, inet_ip gw,
                   inet_ip dns0, inet_ip dns1);   // used by DHCP (ip 0 = drop)
int  inet_is_local(inet_ip a);               // one of our own addresses (or 127/8)
// Loop on inet_poll until cond(arg) is nonzero: 1 = met, or INET_ERR_TIMEOUT /
// INET_ERR_ABORTED. timeout_ms < 0 waits without limit.
int  inet_wait(int (*cond)(void *), void *arg, int timeout_ms);

// --- ARP (arp.c) ----------------------------------------------------------------------
void arp_init(void);
void arp_input(const uint8_t *p, int len);
// Find the MAC for an on-link address. 1 = known (mac filled); 0 = a request is
// on its way (the caller may arp_hold its packet).
int  arp_lookup(inet_ip ip, uint8_t mac[6]);
void arp_hold(inet_ip nexthop, const uint8_t *pkt, int len);   // send once resolved
int  arp_unreachable(inet_ip ip);            // 1 if resolution gave up recently
void arp_announce(void);                       // gratuitous ARP for g_ip
void arp_flush(void);
void arp_tick(void);

// --- IPv4 + ICMP (ip.c) ------------------------------------------------------------------
void ip_input(const uint8_t *p, int len);
// Send `len` bytes of `proto` payload to dst (src = g_ip). 0 = handed to the link
// (or queued for ARP); <0 = INET_ERR_UNREACH / INET_ERR_NONET / INET_ERR_BADARG.
int  ip_output(inet_ip dst, uint8_t proto, const uint8_t *payload, int len);
void ip_loop_drain(void);                      // deliver looped-back packets
int  icmp_echo(inet_ip dst, uint16_t id, uint16_t seq, const uint8_t *data, int len);
// Set when an echo reply with this id arrives (seq of the reply).
extern volatile int g_ping_seen_seq;
extern uint16_t     g_ping_id;

// --- UDP (udp.c) -------------------------------------------------------------------------
typedef void (*udp_cb)(inet_ip src, int sport, const uint8_t *data, int len);
void udp_input(inet_ip src, inet_ip dst, const uint8_t *p, int len);
int  udp_output(int sport, inet_ip dst, int dport, const void *data, int len);
int  udp_bind_cb(int port, udp_cb fn);         // internal users (DHCP, DNS)
void udp_unbind_cb(int port);
int  udp_free_port(void);                      // an unused ephemeral port
// Queued endpoints for the API (index 0..UDP_EP_MAX-1, or an error).
#define UDP_EP_MAX 8
int  udp_ep_open(int port);
void udp_ep_close(int ep);
int  udp_ep_port(int ep);
int  udp_ep_next_len(int ep);                  // size of the next datagram, -1 if none
int  udp_ep_recv(int ep, void *buf, int max, inet_ip *ip, int *port);
void udp_ep_last(int ep, inet_ip *ip, int *port);

// --- TCP (tcp.c) --------------------------------------------------------------------------
#define TCP_MAX 16
void tcp_input(inet_ip src, inet_ip dst, const uint8_t *p, int len);
void tcp_tick(void);                           // timers (retransmit, TIME-WAIT, ...)
void tcp_flush(void);                          // send pending ACKs / data
int  tcp_connect(inet_ip ip, int port);      // -> tcb index or an error
int  tcp_listen(int port);                     // -> tcb index or an error
int  tcp_accept(int listener);                 // -> new tcb index, or -1 if none
int  tcp_pending(int listener);                // connections waiting for accept
int  tcp_established(int t);                   // 1 = data can flow, 0 = still opening, <0 error
int  tcp_write(int t, const uint8_t *data, int len);   // -> bytes queued (0 = full), or error
int  tcp_read(int t, uint8_t *buf, int max);   // -> bytes, 0 = none yet, or INET_ERR_CLOSED/error
int  tcp_readable(int t);                      // bytes buffered (>= 0) or INET_ERR_CLOSED/error
int  tcp_find_byte(int t, uint8_t b);          // offset of b in the RX buffer, -1 if absent
int  tcp_sendable(int t);                      // free TX buffer space, or error
void tcp_close(int t);                         // detach from the app: FIN, linger, free
void tcp_abort(int t);                         // RST and free
void tcp_peer(int t, inet_ip *ip, int *port);
int  tcp_local_port(int t);
int  tcp_port_in_use(int port);

// --- DHCP (dhcp.c) ---------------------------------------------------------------------------
void dhcp_start(void);
void dhcp_stop(void);
void dhcp_link(int up);
void dhcp_tick(void);
int  dhcp_running(void);
int  dhcp_state(void);              // internal state number (diagnostics)

// --- DNS (dns.c) -------------------------------------------------------------------------------
int  dns_resolve(const char *name, inet_ip *out, int timeout_ms);
void dns_flush(void);

#endif
