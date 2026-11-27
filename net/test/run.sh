#!/usr/bin/env bash
# Interop test of BerryBasiC's IP stack (net/*.c) against the Linux network
# stack - no root needed. Builds net/test/nettest (the stack + a TAP-backed
# Ethernet layer), then inside an unprivileged user+network namespace:
#   tap0 = 10.0.2.1/24, dnsmasq (DHCP 10.0.2.50-99, DNS: test.berry, alias.berry),
#   Python servers: TCP echo :7777, TCP 500000-byte blob :7778, UDP echo :7779.
#   net/test/run.sh            run the tests
#   NET_VERBOSE=1 net/test/run.sh   also print the stack's [NET] log
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/berry-nettest.$$"
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT

cc -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$ROOT/include" -I"$ROOT/net" \
   "$ROOT"/net/{inet,arp,ip,udp,tcp,dhcp,dns}.c "$ROOT/net/test/tap_eth.c" "$ROOT/net/test/nettest.c" \
   -o "$OUT/nettest"

cat > "$OUT/servers.py" <<'EOF'
import socket, threading
def echo(c):
    with c:
        while True:
            d = c.recv(65536)
            if not d: break
            c.sendall(d)
def blob(c):
    with c:
        c.sendall(bytes(((i * 7 + (i >> 8)) & 0xFF) for i in range(500000)))
def serve(port, fn):
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("10.0.2.1", port)); s.listen(8)
    while True:
        c, _ = s.accept(); threading.Thread(target=fn, args=(c,), daemon=True).start()
def udp():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("10.0.2.1", 7779))
    while True:
        d, a = s.recvfrom(2048); s.sendto(d, a)
threading.Thread(target=serve, args=(7777, echo), daemon=True).start()
threading.Thread(target=serve, args=(7778, blob), daemon=True).start()
threading.Thread(target=udp, daemon=True).start()
threading.Event().wait()
EOF

cat > "$OUT/inner.sh" <<EOF
set -e
trap 'kill \$(jobs -p) 2>/dev/null' EXIT
ip link set lo up
ip tuntap add dev tap0 mode tap
ip addr add 10.0.2.1/24 dev tap0
ip link set tap0 up
dnsmasq --no-daemon --conf-file=/dev/null --no-resolv --no-hosts -u root \
    --interface=tap0 --bind-interfaces --listen-address=10.0.2.1 \
    --dhcp-range=10.0.2.50,10.0.2.99,255.255.255.0,1h --dhcp-option=3,10.0.2.1 \
    --dhcp-option=6,10.0.2.1 --host-record=test.berry,10.0.2.1 --cname=alias.berry,test.berry \
    --dhcp-leasefile="$OUT/leases" --pid-file="$OUT/dnsmasq.pid" 2>"$OUT/dnsmasq.log" &
python3 "$OUT/servers.py" &
sleep 0.5
"$OUT/nettest"
EOF
unshare -rn bash "$OUT/inner.sh"
