#!/usr/bin/env bash
# Host unit test of the hub port bring-up (drivers/hub_port.c) against
# simulated hubs.   drivers/test/hub/run.sh [-v]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
OUT="${TMPDIR:-/tmp}/berry-hubtest.$$"
trap 'rm -f "$OUT"' EXIT
cc -O1 -g -Wall -Wextra -fsanitize=address,undefined -I"$ROOT/drivers" \
   "$ROOT/drivers/hub_port.c" "$ROOT/drivers/test/hub/hubtest.c" -o "$OUT"
"$OUT" "$@"
