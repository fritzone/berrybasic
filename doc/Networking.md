# Networking in BerryBasiC

BerryBasiC has its own small IPv4 stack, written for this machine: no
operating system, no threads, no interrupts. Plug in an Ethernet cable and a
few seconds after boot the Pi has an address from DHCP. BASIC programs use the
`NET…` keywords (see the *Networking* chapter of the Language Reference); native
programs (PODs and seeds) use `<net.h>`, described below.

## The layers

```
  BASIC NET* keywords            PODs / seeds: <net.h>  (podlib/src/net.c, NET.PKT)
  (basic/interp_net.c)                    |
          |                      BerryServices net_* (ABI v27, CAP_NET)
          +-------------+-------------+
                        |
               include/inet.h  - the platform contract
          +-------------+--------------------------+
          |                                        |
   Pi: net/*.c                              host: host/inet_host.c
   inet.c  config, poll loop, handles        (the PC's BSD sockets, so the same
   tcp.c   TCP                                BASIC programs run in basic_host /
   udp.c   UDP          dhcp.c  DHCP          basic_sdl)
   ip.c    IPv4, ICMP   dns.c   DNS
   arp.c   ARP
          |
   include/eth.h - drivers/eth.c  Ethernet II frames, EtherType dispatch
          |
   drivers/genet.c  BCM2711 GENET v5 MAC + BCM54213PE PHY (polled DMA rings)
   drivers/usb_net.c  or a USB CDC-ECM adapter on the DWC2 port (QEMU's usb-net)
```

Everything is **polled**. `inet_poll()` drains received frames and runs the
timers (ARP retries, DHCP renewals, TCP retransmission). It is called from the
console's input loop (with link/address toasts), between BASIC statements (every
32nd statement), and inside every waiting network call. So the machine answers
pings and keeps connections alive while a program runs, and every wait can be
interrupted with Ctrl+C.

### What the stack does

| Layer | Implemented | Not implemented |
| ----- | ----------- | --------------- |
| Ethernet | GENET v5 DMA (256-descriptor rings), autonegotiation 10/100/1000, cable hot-plug, 802.1Q tag skipping | interrupts, multicast filtering, jumbo frames |
| ARP | 16-entry cache, request retry, packets queued while resolving, gratuitous ARP on a new address | conflict detection |
| IPv4 | checksums, routing via gateway, subnet/limited broadcast, loopback (127/8 and our own address) | fragmentation (never sent; fragments dropped), options |
| ICMP | echo reply, ping | unreachable messages |
| UDP | 8 queued endpoints (4 KB of datagrams each), checksums | |
| TCP | 16 connections, 16 KB send + receive buffers each, listen/accept (backlog 4), MSS option, adaptive RTO (Jacobson/Karels, Karn), exponential backoff, fast retransmit, slow start, zero-window probes, RST per RFC 5961, TIME-WAIT | window scaling, SACK, timestamps, out-of-order reassembly (the peer resends), urgent data |
| DHCP | DISCOVER/OFFER/REQUEST/ACK, renew (T1), rebind (T2), expiry, re-confirm after a cable replug, NAK | DHCP options beyond mask/router/DNS/lease |
| DNS | A records, CNAME chains, two servers, 8-entry TTL cache | AAAA, TCP fallback |

## The C API: `<net.h>`

`<net.h>` is deliberately **not** the Berkeley socket API. To fetch a page with
sockets you need `getaddrinfo`, `socket`, `connect`, a `sockaddr_in`, `htons`,
a loop around `send` for partial writes, a loop around `recv` plus your own
buffering to split lines, `select` or `setsockopt` for a timeout, and `freeaddrinfo`.
With `<net.h>`:

```c
#include <stdio.h>
#include <net.h>
#include <pod.h>

POD_NEEDS(CAP_CONSOLE | CAP_NET, "CONSOLE=output; NET=talk to the server")

int main(void) {
    net_t c = net_open("example.com", 80);            /* name lookup included */
    if (c < 0) { printf("%s\n", net_error(c)); return 1; }
    net_printf(c, "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n");
    char line[256];
    while (net_read_line(c, line, sizeof line) >= 0)  /* CR/LF already stripped */
        puts(line);
    net_close(c);
    return 0;
}
```

Or, for the commonest job of all:

```c
static char page[8192];
int status = net_http_get("http://example.com/", page, sizeof page);   /* 200 */
```

The design rules:

- **Hosts are strings.** `"example.com"` or `"192.168.1.10"`, everywhere: DNS is
  done for you. There are no address structures and no byte orders.
- **A connection is an `int`.** Negative values are errors (`NET_REFUSED`,
  `NET_TIMEOUT`, …); `net_error(code)` gives the text.
- **Writes send everything.** `net_write` returns `len` or an error, never a
  partial count you have to loop over.
- **Lines come split.** `net_read_line` returns one line without its CR/LF;
  `NET_CLOSED` marks the end of the stream.
- **Timeouts belong to the connection.** Every handle starts with 10 seconds;
  `net_timeout(c, ms)` changes it (`0` = never wait, `NET_FOREVER`), so no call
  needs a timeout argument and no `select` is needed. `net_ready(c)` tells you
  what is waiting without waiting.
- **Cleanup is automatic.** Connections a program forgets to close are closed when
  it exits.

| Function | Does |
| -------- | ---- |
| `net_online()` / `net_wait_online(ms)` / `net_my_ip()` | is there an address yet / wait for one / our address |
| `net_open(host, port)` | connect (TCP) |
| `net_write(c, data, len)` / `net_print(c, s)` / `net_printf(c, fmt, …)` | send bytes / a string / formatted text (up to 2 KB) |
| `net_read(c, buf, max)` | whatever has arrived (`0` = the other end finished) |
| `net_read_line(c, line, max)` | one line, NUL-terminated |
| `net_read_all(c, buf, max)` | everything until the other end closes |
| `net_ready(c)` | bytes waiting now (`NET_CLOSED` once ended) |
| `net_timeout(c, ms)` / `net_peer(c)` / `net_close(c)` | per-handle wait limit / `"a.b.c.d:port"` / close |
| `net_listen(port)` / `net_accept(server)` | be a server |
| `net_udp(port)` / `net_send_to(u, host, port, …)` / `net_recv_from(u, …, from, n)` | datagrams |
| `net_udp_send(host, port, data, len)` | one datagram, no handle |
| `net_ping(host)` / `net_lookup(host, ip)` | round trip in ms / name to address |
| `net_http_get(url, buf, max)` | HTTP/1.0 GET → status code, body in `buf` |

A POD must hold the **`CAP_NET`** capability; linking the library declares it
(`tools/podcc.sh` links `net.c` into programs that include `<net.h>`; on the
machine it is the `NET.PKT` packet, `tcc … -l NET`). Seeds are ungated.

Under the library sit the ABI v27 `net_*` services (`berry_services.h`): the
same model with IPv4 addresses as plain `unsigned` numbers and an explicit
timeout on each call. They map one-to-one onto `include/inet.h`, so a seed can
call them directly if it prefers.

Examples: `programs/wget/wget.c` (the `wget` command), `programs/ping/ping.c` (the
`ping` command: `ping host`, `ping -c 10 host`, `ping -t host` until a key), `examples/pods/netloop.c`
(a server and a client in one program over loopback - it runs under QEMU too).

## Testing

**Against Linux, without a Pi and without root.** `net/test/run.sh` builds the
stack (`net/*.c`, unchanged) with an Ethernet layer over a TAP device and runs it
inside an unprivileged network namespace against the real Linux stack: dnsmasq
serves DHCP and DNS, Python serves TCP echo, a 500 KB download and UDP echo, and
a Linux client connects to a server on our stack. It covers DHCP, ping, DNS (with
CNAME), TCP both ways with integrity checks, simulated packet loss, refused ports,
UDP and loopback. It needs `dnsmasq`, `python3`, `nc` and unprivileged user
namespaces.

```bash
net/test/run.sh                 # 37 checks
NET_VERBOSE=1 net/test/run.sh   # with the stack's [NET] log
```

**The interpreter.** `make test` includes NET keyword tests (they run over the
host's loopback). On the host builds the whole keyword set works against the PC's
network.

**Under QEMU.** `raspi4b` does not model the GENET controller, so `make run`
adds a USB network adapter instead: `-device usb-net` (CDC-ECM, driven by
`drivers/usb_net.c` on the DWC2 USB-C port, next to the keyboard and mouse) on
QEMU's user-mode network. QEMU's DHCP gives the machine 10.0.2.15 (gateway
10.0.2.2, DNS 10.0.2.3) and NATs it to the Internet, so `ping example.com`,
`wget example.com` and `NETCONNECT` work as on a Pi; port 2323 on the PC is
forwarded in (`telnet localhost 2323` reaches `CHATSRV.BAS`). The adapter is a
12 Mbit/s full-speed USB device and does about 1 MB/s of TCP. Without it, the
stack runs loopback-only: `RUN "NETLOOP.POD"` or a BASIC program talking to
itself over `localhost` still exercises the services, the capability gating and
the TCP stack.

**On a Pi.** `NETSTAT` shows the state and `ping 192.168.1.1` checks the path to the router; `BOOTLOG.TXT` holds the `[GENET]`,
`[ETH]` and `[NET]` lines (DHCP lease, gateway, DNS). From a PC: `ping` the Pi,
`telnet <pi> 2323` to `/EXAMPLES/NETWORK/CHATSRV.BAS`, or check the raw Ethernet
path below IP with `sudo tools/ethtest.py eth0` (see `doc/README-realhw.md`).

**Bring-up diagnostics (GENET).** At boot the driver runs a self-test: frames
looped inside the MAC (DMA rings, cache maintenance, receive filter), then
through the PHY at 1000 Mbit/s, which only passes with correct RGMII clock
delays. It tries the delay combinations in turn (MAC TX delay on/off, PHY RX
skew on/off), keeps the first that works, and falls back to advertising
10/100 only if none does. The log also shows the first frames sent and received
(`[ETH] tx/rx #n`), every DHCP message, and - while the link is up but no
address has come - the controller's registers, ring indices, MIB counters and
PHY state every 3 s (then every 30 s). `NETCONFIG DIAG` prints the same dump on
demand. Each dump is saved to `BOOTLOG.TXT` right away.
