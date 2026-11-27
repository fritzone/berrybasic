#!/usr/bin/env python3
"""Phase-1 Ethernet test for BerryBasiC (run on a Linux PC on the same LAN).

The Pi's Ethernet layer answers raw frames of EtherType 0x88B5:
  "BBPING<data>"  ->  "BBPONG<data>" back to the sender
and broadcasts one "BBHELLO <mac> <speed>" frame each time its link comes up.

Usage (raw sockets need root):
  sudo tools/ethtest.py eth0                  # broadcast pings, learn the Pi's MAC
  sudo tools/ethtest.py eth0 dc:a6:32:xx:xx:xx -n 100 -s 1400
  sudo tools/ethtest.py eth0 --listen         # just print BBHELLO frames (replug the Pi's cable)
"""
import argparse
import os
import select
import socket
import struct
import sys
import time

ETH_P_TEST = 0x88B5


def mac_bytes(s):
    b = bytes(int(x, 16) for x in s.split(":"))
    if len(b) != 6:
        raise argparse.ArgumentTypeError("MAC must be aa:bb:cc:dd:ee:ff")
    return b


def mac_str(b):
    return ":".join(f"{x:02x}" for x in b)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iface")
    ap.add_argument("mac", nargs="?", type=mac_bytes, help="Pi MAC (default: broadcast)")
    ap.add_argument("-n", "--count", type=int, default=10)
    ap.add_argument("-s", "--size", type=int, default=64, help="ping payload bytes (8..1500)")
    ap.add_argument("-i", "--interval", type=float, default=0.2)
    ap.add_argument("-t", "--timeout", type=float, default=1.0)
    ap.add_argument("--listen", action="store_true", help="only print BBHELLO/other 0x88B5 frames")
    a = ap.parse_args()

    sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_TEST))
    sock.bind((a.iface, 0))
    me = sock.getsockname()[4]
    dst = a.mac or b"\xff" * 6

    def recv(deadline):
        while True:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([sock], [], [], left)[0]:
                return None
            f = sock.recv(2048)
            if len(f) < 14 or f[0:6] not in (me, b"\xff" * 6):
                continue
            src, payload = f[6:12], f[14:]
            if payload.startswith(b"BBHELLO"):
                print(f"hello from {mac_str(src)}: {payload.rstrip(bytes(1)).decode(errors='replace')}")
                continue
            return src, payload

    if a.listen:
        print(f"listening on {a.iface} for EtherType 0x{ETH_P_TEST:04x} ... (Ctrl+C to stop)")
        try:
            while True:
                r = recv(time.monotonic() + 3600)
                if r:
                    print(f"{mac_str(r[0])}: {r[1][:40]!r}")
        except KeyboardInterrupt:
            return 0

    size = max(8, min(1500, a.size))
    ok, rtts, pi = 0, [], None
    for seq in range(a.count):
        body = struct.pack(">I", seq) + os.urandom(size - 10)
        frame = dst + me + struct.pack(">H", ETH_P_TEST) + b"BBPING" + body
        t0 = time.monotonic()
        sock.send(frame)
        deadline = t0 + a.timeout
        while True:
            r = recv(deadline)
            if r is None:
                print(f"seq {seq}: timeout")
                break
            src, payload = r
            # The Pi pads short frames to 60 bytes; compare only what we sent.
            if payload.startswith(b"BBPONG") and payload[6:6 + len(body)] == body:
                dt = (time.monotonic() - t0) * 1000
                pi = src
                ok += 1
                rtts.append(dt)
                print(f"seq {seq}: pong from {mac_str(src)}  {len(body) + 6} bytes  {dt:.3f} ms")
                break
        time.sleep(a.interval)

    print(f"--- {ok}/{a.count} replies", end="")
    if rtts:
        print(f", rtt min/avg/max {min(rtts):.3f}/{sum(rtts) / len(rtts):.3f}/{max(rtts):.3f} ms", end="")
    print(f", Pi MAC {mac_str(pi)}" if pi else "")
    return 0 if ok == a.count else 1


if __name__ == "__main__":
    sys.exit(main())
