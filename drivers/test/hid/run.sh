#!/usr/bin/env bash
# Host unit test of the HID report descriptor parser (drivers/hid_parse.c).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
OUT="${TMPDIR:-/tmp}/berry-hidtest.$$"
trap 'rm -f "$OUT"' EXIT
cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$ROOT/drivers" \
   "$ROOT/drivers/hid_parse.c" "$ROOT/drivers/test/hid/hidtest.c" -o "$OUT"
"$OUT"
