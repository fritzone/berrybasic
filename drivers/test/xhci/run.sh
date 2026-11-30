#!/usr/bin/env bash
# Tests of the USB-A host driver (drivers/xhci.c, drivers/usb_hid.c,
# drivers/hid_parse.c) on QEMU's `virt` machine, whose qemu-xhci controller
# stands in for the Pi 4's VL805. QEMU's raspi4b has no PCIe, so this is the
# only way to run the hub enumeration, hot-plug and HID code off real hardware.
#
#   drivers/test/xhci/run.sh            run every scenario
#   drivers/test/xhci/run.sh -v         also print each scenario's serial log
#   drivers/test/xhci/run.sh nested     run one scenario (see the list at the end)
#
# Each scenario boots the harness (harness.c) with a USB topology, drives QEMU's
# monitor (keys, pointer events, device_add/device_del) and checks the log.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
HERE="$ROOT/drivers/test/xhci"
OUT="${TMPDIR:-/tmp}/berry-xhcitest.$$"
mkdir -p "$OUT"
QPID=""
cleanup() { [ -n "$QPID" ] && kill "$QPID" 2>/dev/null || true; rm -rf "$OUT"; }
trap cleanup EXIT

VERBOSE=0
if [ "${1:-}" = "-v" ]; then VERBOSE=1; shift; fi
ONLY="${1:-}"

# --- build ----------------------------------------------------------------------
CC=aarch64-linux-gnu-gcc
CFLAGS=(-O2 -ffreestanding -nostdlib -nostartfiles -mcpu=cortex-a72 -mstrict-align
        -mgeneral-regs-only -Wall -Wextra -Wno-unused-parameter
        -I"$ROOT/include" -I"$ROOT/kernel" -I"$ROOT/drivers")
SRCS=("$HERE/harness.c" "$ROOT/drivers/xhci.c" "$ROOT/drivers/usb_hid.c")
[ -f "$ROOT/drivers/hid_parse.c" ] && SRCS+=("$ROOT/drivers/hid_parse.c")
[ -f "$ROOT/drivers/hub_port.c" ] && SRCS+=("$ROOT/drivers/hub_port.c")
$CC "${CFLAGS[@]}" -c "$HERE/start.S" -o "$OUT/start.o"
OBJS=("$OUT/start.o")
for s in "${SRCS[@]}"; do
    o="$OUT/$(basename "$s" .c).o"
    $CC "${CFLAGS[@]}" -include "$HERE/harness_cfg.h" -c "$s" -o "$o"
    OBJS+=("$o")
done
aarch64-linux-gnu-ld -T "$HERE/link.ld" -o "$OUT/harness.elf" "${OBJS[@]}"

# --- QEMU session helpers ---------------------------------------------------------
LOG="$OUT/serial.txt"
PASS=0; FAIL=0

boot() {        # boot(devices...): start QEMU with this USB topology
    rm -f "$LOG" "$OUT/mon.sock" "$OUT/qmp.sock"
    qemu-system-aarch64 -M virt,highmem=off -cpu cortex-a72 -m 256M -nic none \
        -display none -serial "file:$LOG" \
        -monitor "unix:$OUT/mon.sock,server,nowait" -qmp "unix:$OUT/qmp.sock,server,nowait" \
        -kernel "$OUT/harness.elf" -device qemu-xhci,id=xhci "$@" &
    QPID=$!
    for _ in $(seq 50); do [ -S "$OUT/mon.sock" ] && break; sleep 0.1; done
}

halt() {
    [ -n "$QPID" ] && kill "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
    QPID=""
    if [ "$VERBOSE" = 1 ]; then echo "----- serial log -----"; tr -d '\r' < "$LOG"; echo "----------------------"; fi
}

mon() { printf '%s\n' "$*" | socat - "unix-connect:$OUT/mon.sock" >/dev/null; }

qmp() {         # one QMP command (JSON), after the capabilities handshake
    printf '{"execute":"qmp_capabilities"}\n%s\n' "$1" |
        socat -t 1 - "unix-connect:$OUT/qmp.sock" >/dev/null
}

count() { tr -d '\r' < "$LOG" 2>/dev/null | grep -c -- "$1" || true; }

wait_for() {    # wait_for(pattern, seconds[, n]): until the log has >= n matches
    local n="${3:-1}"
    for _ in $(seq $(( $2 * 10 ))); do
        [ "$(count "$1")" -ge "$n" ] && return 0
        sleep 0.1
    done
    return 1
}

ok()  { echo "  ok   $1"; PASS=$((PASS + 1)); }
bad() { echo "  FAIL $1"; FAIL=$((FAIL + 1)); }

expect() {      # expect(description, pattern, seconds[, n])
    if wait_for "$2" "$3" "${4:-1}"; then ok "$1"; else bad "$1 (no '$2')"; fi
}

expect_none() { # expect_none(description, pattern): the log never shows it
    if [ "$(count "$2")" -eq 0 ]; then ok "$1"; else bad "$1 (log has '$2')"; fi
}

ticks() {       # ticks(n): let n more hot-plug rescans run
    local t; t=$(count "\[HARNESS\] tick ")
    wait_for "\[HARNESS\] tick " $(( $1 * 2 + 5 )) $(( t + $1 )) || true
}

key()   { mon "sendkey $1"; }

typed() {       # typed(description, key, code): key must arrive exactly once
                # (a lost key-release report shows up as auto-repeat)
    local before; before=$(count "\[HARNESS\] key $3")
    key "$2"
    if ! wait_for "\[HARNESS\] key $3" 5 $(( before + 1 )); then bad "$1 (no '$3')"; return; fi
    sleep 1.2                                   # past the 400 ms repeat delay
    local n; n=$(( $(count "\[HARNESS\] key $3") - before ))
    if [ "$n" -eq 1 ]; then ok "$1"; else bad "$1 (arrived $n times: key release lost?)"; fi
}
abs()   { qmp "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":$1}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":$2}}]}}"; }

run() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ]; }

# --- scenarios ----------------------------------------------------------------------
# The Pi 4's USB-A ports sit behind an onboard hub; a CrowView-style laptop shell
# adds its own hub behind that, with the keyboard and the touchpad on it.
if run nested; then
    echo "== nested: keyboard + tablet behind a second hub, mouse on the first"
    boot -device usb-hub,bus=xhci.0,port=1,id=h0 \
         -device usb-mouse,bus=xhci.0,port=1.1,id=mouse \
         -device usb-hub,bus=xhci.0,port=1.3,id=h1 \
         -device usb-kbd,bus=xhci.0,port=1.3.2,id=kbd \
         -device usb-tablet,bus=xhci.0,port=1.3.4,id=tab
    expect "boots and enumerates" "\[HARNESS\] init done" 60
    ticks 3
    expect_none "rescan keeps every device" "REMOVED"
    typed "keyboard behind the second hub types" h 00000068
    typed "shifted key" shift-a 00000041
    mon "mouse_move 7 -3"; expect "relative mouse on the first hub moves" "mouse btn=0 dx=7 dy=-3" 5
    abs 16384 8192; expect "absolute tablet behind the second hub reports" "pointer abs" 5
    mon "device_del kbd"
    expect "keyboard unplug is noticed" "REMOVED.*port 2" 10
    ticks 2
    expect_none "nothing else is removed" "REMOVED.*port [134]"
    mon "device_add usb-kbd,bus=xhci.0,port=1.3.2,id=kbd2"
    expect "keyboard re-plug is enumerated" "keyboard found" 15 2
    ticks 1
    typed "re-plugged keyboard types" x 00000078
    mon "sendkey y 5000"                         # hold y ...
    expect "a held key auto-repeats" "\[HARNESS\] key 00000079" 5 3
    mon "device_del kbd2"                        # ... and unplug the keyboard mid-hold
    expect "unplug while a key is held is noticed" "REMOVED" 10 2
    ticks 1
    n1=$(count "\[HARNESS\] key 00000079"); sleep 1.5; n2=$(count "\[HARNESS\] key 00000079")
    if [ "$n1" = "$n2" ]; then ok "auto-repeat stops when the keyboard is unplugged"; else bad "auto-repeat continues after unplug ($n1 -> $n2)"; fi
    mon "device_del h1"
    expect "unplugging the second hub removes it and its devices" "REMOVED" 10 4
    ticks 2
    mon "mouse_move 2 2"; expect "mouse on the first hub still works" "mouse btn=0 dx=2 dy=2" 5
    expect "EP0 recovers after a STALL" "\[HARNESS\] stall recovery ok" 1
    halt
fi

# A boot keyboard and mouse straight on root ports (no hubs at all).
if run direct; then
    echo "== direct: keyboard and mouse on root ports"
    boot -device usb-kbd,bus=xhci.0,port=1,id=kbd -device usb-mouse,bus=xhci.0,port=2,id=mouse
    expect "boots and enumerates" "\[HARNESS\] init done" 60
    ticks 1
    typed "keyboard types" z 0000007A
    mon "mouse_move 5 5"; expect "mouse moves" "mouse btn=0 dx=5 dy=5" 5
    mon "mouse_button 1"; expect "mouse button" "mouse btn=1" 5
    mon "mouse_button 0"
    halt
fi

# Four hubs deep (route string nibbles 1..4), keyboard at the bottom.
if run deep; then
    echo "== deep: keyboard behind four hubs"
    boot -device usb-hub,bus=xhci.0,port=1 -device usb-hub,bus=xhci.0,port=1.2 \
         -device usb-hub,bus=xhci.0,port=1.2.3 -device usb-hub,bus=xhci.0,port=1.2.3.4 \
         -device usb-kbd,bus=xhci.0,port=1.2.3.4.5
    expect "boots and enumerates" "\[HARNESS\] init done" 90
    ticks 2
    expect_none "rescan keeps every device" "REMOVED"
    typed "deep keyboard types" q 00000071
    halt
fi

# A device that drops off the bus and is straight back, between two rescans:
# its port reports a connect change while still connected. The driver must
# enumerate it again (what it now does for a hub port error too).
if run bounce; then
    echo "== bounce: keyboard drops off the bus and comes straight back"
    boot -device usb-hub,bus=xhci.0,port=1,id=h0 -device usb-kbd,bus=xhci.0,port=1.2,id=kbd
    expect "boots and enumerates" "\[HARNESS\] init done" 60
    ticks 1
    typed "keyboard types" g 00000067
    mon "device_del kbd"; mon "device_add usb-kbd,bus=xhci.0,port=1.2,id=kbd2"
    expect "the bounce is noticed and the keyboard enumerated again" "keyboard found" 20 2
    ticks 2
    typed "keyboard types after the bounce" b 00000062
    halt
fi

# Nothing at boot; a hub with a keyboard and a tablet is plugged in later.
if run hotplug; then
    echo "== hotplug: hub + keyboard + tablet plugged in after boot"
    boot -device usb-hub,bus=xhci.0,port=1,id=h0
    expect "boots with an empty hub" "\[HARNESS\] init done" 60
    ticks 1
    mon "device_add usb-hub,bus=xhci.0,port=1.2,id=h1"
    mon "device_add usb-kbd,bus=xhci.0,port=1.2.1,id=kbd"
    mon "device_add usb-tablet,bus=xhci.0,port=1.2.3,id=tab"
    expect "late keyboard is enumerated" "keyboard found" 20
    expect "late tablet is enumerated" "pointer found" 20
    ticks 2
    typed "late keyboard types" k 0000006B
    abs 100 200; expect "late tablet reports" "pointer abs" 5
    halt
fi

echo "== $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
