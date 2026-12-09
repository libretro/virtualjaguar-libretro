#!/usr/bin/env bash
# run_super_burnout_sclk_hooks.sh -- end-to-end check of user enhancement
# hooks (<system_dir>/vj_hooks.txt) on a real cart, using the Super Burnout
# SCLK fix from #1259 as the payload.
#
# Super Burnout never writes SCLK ($F1A150).  The fixtures in
# test/fixtures/super_burnout_sclk{0,255}/ retarget its boot-time RTXD clear
# at $9945A6 to SCLK, which is the community fix.  The I2S word-strobe rate
# then proves the patch reached the running game, with no listening:
#
#   arm                         expected strobes/frame (NTSC)
#   sclk0 fixture, hooks on     ~6918   (SCLK 0)
#   sclk255 fixture, hooks on   ~27     (SCLK 255)
#   sclk0 fixture, hooks off    ~346    (game default; the gate holds)
#
# It also requires the core's own "[hooks] ... applied" log line.
#
# Exits 77 (skip) when the private ROM is missing.
#
# Usage: test/tools/run_super_burnout_sclk_hooks.sh <core built with TEST_EXPORTS=1>
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
CORE=${1:?usage: run_super_burnout_sclk_hooks.sh <core>}
ROM=${ROM:-"$ROOT/test/roms/private/ROMS/Super Burnout (1995).jag"}
PROBE=${PROBE:-"$ROOT/test/tools/sclk_override_probe"}

if [ ! -f "$ROM" ]; then
  echo "SKIP: $ROM not found"
  exit 77
fi
if [ ! -x "$PROBE" ]; then
  cc -O2 -Wall -std=c99 -I"$ROOT" -I"$ROOT/libretro-common/include" -o "$PROBE" \
     "$ROOT/test/tools/sclk_override_probe.c" "$ROOT/test/harness/harness.c" \
     "$ROOT/test/harness/trace_probe.c" -ldl -lm
fi

fail=0
# arm <name> <fixture dir> <hooks option> <min> <max> [log line to require]
arm() {
  local name=$1 dir=$2 gate=$3 lo=$4 hi=$5 want=${6:-}
  local out rate
  out=$(VJ_HARNESS_LOG_INFO=1 "$PROBE" "$CORE" "$ROM" \
          --system-dir "$ROOT/test/fixtures/$dir" \
          --option "virtualjaguar_enhancement_hooks=$gate" \
          --frames 480 --window 240 2>&1)
  # The second window (frames 240-479) is past the boot loop that applies it.
  rate=$(printf '%s\n' "$out" | awk '/^frames  240-/{for(i=1;i<=NF;i++) if($i=="strobes/frame") print $(i+1)}')
  if [ -z "$rate" ]; then
    echo "FAIL $name: no strobe rate in the probe output"
    printf '%s\n' "$out" | tail -5
    fail=1
    return
  fi
  if ! awk -v r="$rate" -v lo="$lo" -v hi="$hi" 'BEGIN{exit !(r >= lo && r <= hi)}'; then
    echo "FAIL $name: $rate strobes/frame, expected $lo..$hi"
    fail=1
    return
  fi
  if [ -n "$want" ] && ! printf '%s\n' "$out" | grep -q -- "$want"; then
    echo "FAIL $name: core never logged '$want'"
    fail=1
    return
  fi
  echo "PASS $name: $rate strobes/frame"
}

arm sclk0-hooks-on    super_burnout_sclk0   enabled  6800 7000 "applied sclk-zero"
arm sclk255-hooks-on  super_burnout_sclk255 enabled  25   30   "applied sclk-slow"
arm sclk0-hooks-off   super_burnout_sclk0   disabled 340  350

exit $fail
