#!/usr/bin/env bash
#
# test/tools/vjbench_test.sh -- smoke test for test/tools/vjbench, the
# headless benchmark (docs/headless-benchmark.md).
#
# Uses only the in-tree test/roms/yarc.j64, so it never skips.  Checks:
#   (a) stdout is one JSON object and nothing else, with every documented
#       key present and of the documented type;
#   (b) the bus profile reached the report: bus.m68k_stalled_pct > 0 with
#       the default DRAM Timing ("measured");
#   (c) DETERMINISM: two runs of the same command are byte-identical once
#       the "host" object (wall-clock numbers) is removed;
#   (d) a ROM the core rejects gives a non-zero exit and no JSON.
#
# Works with a plain `make` core and with a TEST_EXPORTS=1 core.
#
# Usage: test/tools/vjbench_test.sh [core.so|.dylib]
#
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

CORE="${1:-}"
if [ -z "$CORE" ]; then
    case "$(uname -s)" in
        Darwin) CORE="./virtualjaguar_libretro.dylib" ;;
        *)      CORE="./virtualjaguar_libretro.so" ;;
    esac
fi
if [ ! -f "$CORE" ]; then
    echo "vjbench_test: core not found at '$CORE' -- build with 'make' first" >&2
    exit 1
fi

ROM="test/roms/yarc.j64"
if [ ! -f "$ROM" ]; then
    echo "vjbench_test: ROM not found at '$ROM'" >&2
    exit 1
fi

# Honor an already-exported VJ_EXPECT_BUILD (make test sets it); compute it
# for a standalone run so a stale core fails loudly.
export VJ_EXPECT_BUILD="${VJ_EXPECT_BUILD:-$("$ROOT/scripts/build-id.sh")}"

BENCH="test/tools/vjbench"
if [ ! -x "$BENCH" ]; then
    echo "vjbench_test: building $BENCH"
    # ${CC:-cc} deliberately unquoted: CC can be multi-word ("gcc -m32").
    ${CC:-cc} -O2 -Wall -std=c99 -I. -Itest -I./libretro-common/include \
        -o "$BENCH" test/tools/vjbench.c test/harness/harness.c \
        src/core/crc32.c $([ "$(uname -s)" = Linux ] && echo -ldl) -lm
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vjbench_test.XXXXXX")"
cleanup() { command rm -rf "$WORK"; }
trap cleanup EXIT

ARGS=(--warmup 30 --frames 90 --press 40:b:5)

# Run 1 to stdout (proves stdout is clean JSON), run 2 through --out.
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" > "$WORK/a.json" 2> "$WORK/a.err" || {
    echo "FAIL: vjbench exited non-zero" >&2
    cat "$WORK/a.err" >&2
    exit 1
}
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/b.json" \
    > "$WORK/b.stdout" 2> "$WORK/b.err" || {
    echo "FAIL: vjbench --out exited non-zero" >&2
    cat "$WORK/b.err" >&2
    exit 1
}

python3 - "$WORK/a.json" "$WORK/b.json" <<'PY'
import json
import re
import sys

raw = [open(p).read() for p in sys.argv[1:3]]
docs = [json.loads(r) for r in raw]          # (a) each is valid JSON
d = docs[0]

def need(obj, key, kind, where=""):
    if key not in obj:
        sys.exit("FAIL: missing key %s%s" % (where, key))
    if not isinstance(obj[key], kind) or isinstance(obj[key], bool) != (kind is bool):
        sys.exit("FAIL: %s%s is %r, expected %s"
                 % (where, key, obj[key], kind))
    return obj[key]

num = (int, float)
for key, kind in (("schema_version", int), ("rom", str), ("rom_size", int),
                  ("rom_crc32", str), ("core_name", str),
                  ("core_version", str), ("dram_timing", str),
                  ("bios", bool), ("options", dict), ("input", list),
                  ("warmup_frames", int), ("frames", int),
                  ("refresh_hz", num), ("unique_frames", int),
                  ("game_fps", num), ("game_frame_runs", int),
                  ("game_frame_ms_avg", num), ("game_frame_ms_worst", num),
                  ("bus", dict), ("host", dict)):
    need(d, key, kind)
if "load_state" not in d:
    sys.exit("FAIL: missing key load_state")

cats = ("m68k_wait_rom", "m68k_wait_dram", "m68k_wait_io", "gpu_bus",
        "dsp_bus", "op_hold", "refresh_hold", "risc_hold", "blit_hold",
        "blit_gpu_wait", "m68k_stalled")
bus = d["bus"]
for key, kind in (("frames", int), ("frame_clks_avg", num),
                  ("share_pct", dict), ("m68k_stalled_pct", num),
                  ("m68k_stalled_pct_worst", num),
                  ("m68k_stalled_worst_frame", int),
                  ("worst_line", int), ("worst_line_clks", int),
                  ("worst_line_frame", int), ("clks_avg", dict),
                  ("clks_max", dict), ("count", dict)):
    need(bus, key, kind, "bus.")
if "top_holder" not in bus:
    sys.exit("FAIL: missing key bus.top_holder")
for key in ("op", "blitter", "gpu", "dsp", "refresh", "m68k_wait"):
    need(bus["share_pct"], key, num, "bus.share_pct.")
for group in ("clks_avg", "clks_max", "count"):
    for key in cats:
        need(bus[group], key, num, "bus.%s." % group)
host = d["host"]
need(host, "deterministic", bool, "host.")
for key in ("retro_run_ms_avg", "retro_run_ms_p50", "retro_run_ms_p95",
            "retro_run_ms_worst", "host_fps"):
    need(host, key, num, "host.")

def expect(cond, what):
    if not cond:
        sys.exit("FAIL: " + what)

expect(d["schema_version"] == 1, "schema_version != 1")
expect(d["rom"] == "yarc.j64", "rom is %r" % d["rom"])
expect(re.fullmatch(r"[0-9a-f]{8}", d["rom_crc32"]), "rom_crc32 format")
expect(d["dram_timing"] == "measured", "dram_timing default not measured")
expect(d["options"].get("virtualjaguar_dram_timing") == "measured",
       "options lacks the dram_timing default")
expect(d["input"] == ["40:b:5"], "input script not echoed: %r" % d["input"])
expect(d["warmup_frames"] == 30 and d["frames"] == 90, "frame counts")
expect(bus["frames"] == 90, "bus.frames != frames")
expect(d["refresh_hz"] > 0, "refresh_hz")
expect(0 < d["unique_frames"] <= 90, "unique_frames out of range")
expect(d["game_fps"] > 0, "game_fps")
expect(d["game_frame_ms_worst"] >= d["game_frame_ms_avg"] > 0,
       "game frame times")
expect(bus["frame_clks_avg"] > 0, "bus.frame_clks_avg")
expect(bus["m68k_stalled_pct"] > 0, "bus.m68k_stalled_pct is not > 0")   # (b)
expect(bus["m68k_stalled_pct_worst"] >= bus["m68k_stalled_pct"],
       "bus.m68k_stalled_pct_worst < average")
expect(30 < bus["m68k_stalled_worst_frame"] <= 120,
       "bus.m68k_stalled_worst_frame outside the measured window")
expect(host["deterministic"] is False, "host.deterministic")
expect(host["retro_run_ms_avg"] > 0 and host["host_fps"] > 0, "host timing")

# (c) byte-identical once the host object (always the last member) is cut.
host_re = re.compile(r',\s*"host":\{[^{}]*\}\}\s*\Z')
cut = []
for r in raw:
    text, n = host_re.subn("}\n", r)
    expect(n == 1, "host is not the last member of the object")
    cut.append(text)
expect("host" not in json.loads(cut[0]), "host not removed")
if cut[0] != cut[1]:
    sys.exit("FAIL: two runs differ outside \"host\" -- the emulated "
             "numbers are not deterministic:\n%s\n---\n%s" % (cut[0], cut[1]))
print("vjbench_test: schema ok, bus.m68k_stalled_pct=%s, game_fps=%s, "
      "deterministic across 2 runs" % (bus["m68k_stalled_pct"], d["game_fps"]))
PY

if [ -s "$WORK/b.stdout" ]; then
    echo "FAIL: --out run also wrote to stdout" >&2
    exit 1
fi

# (e) --advisor: an "advisor" object for exactly the measured window, and
# every other emulated number unchanged (the adviser only observes).
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --advisor --out "$WORK/c.json" \
    2> "$WORK/c.err" || {
    echo "FAIL: vjbench --advisor exited non-zero" >&2
    cat "$WORK/c.err" >&2
    exit 1
}
python3 - "$WORK/a.json" "$WORK/c.json" <<'PY'
import json
import sys

a, c = (json.load(open(p)) for p in sys.argv[1:3])
def expect(cond, what):
    if not cond:
        sys.exit("FAIL: --advisor: " + what)

expect("advisor" not in a, "advisor present without --advisor")
adv = c.get("advisor")
expect(isinstance(adv, dict), "advisor is %r" % (adv,))
expect(adv.get("partial") is False and adv.get("frames") == 90
       and adv.get("first_frame") == 30, "window is not the measured frames")
for key in ("bus_share_pct", "m68k", "gpu", "dsp", "blitter", "op", "game",
            "ms_per_field", "hints"):
    expect(key in adv, "missing advisor." + key)
expect(adv.get("bus_measured") is True, "bus not measured")
op = adv["op"]
expect(op["lines_per_field"] > 0 and op["objects_per_line"] > 0,
       "OP objects per line not counted: %r" % (op,))
game = adv["game"]
# The adviser's picture signal and vjbench's own frame hash must agree.
expect(game["fps_source"] == "picture" and game["picture_fields"] == 90,
       "fps not from the picture: %r" % (game,))
expect(game["new_pictures"] == c["unique_frames"],
       "adviser new_pictures %r != vjbench unique_frames %r"
       % (game["new_pictures"], c["unique_frames"]))
expect(isinstance(adv["hints"], list), "hints is not a list")
for d in (a, c):
    d.pop("host", None)
    d.pop("advisor", None)
expect(a == c, "the emulated numbers changed with the adviser on")
print("vjbench_test: --advisor ok, %d hint(s), emulation unchanged"
      % len(adv["hints"]))
PY

# (d) a rejected ROM: non-zero exit, a message, no JSON.
head -c 64 "$ROM" > "$WORK/bad.j64"
if "$BENCH" "$CORE" "$WORK/bad.j64" --frames 5 --warmup 0 \
        > "$WORK/bad.json" 2> "$WORK/bad.err"; then
    echo "FAIL: vjbench exited 0 for a ROM the core rejects" >&2
    exit 1
fi
if [ -s "$WORK/bad.json" ]; then
    echo "FAIL: vjbench printed output for a ROM the core rejects" >&2
    exit 1
fi
if ! grep -q "vjbench: the core failed to load ROM" "$WORK/bad.err"; then
    echo "FAIL: no clear load-failure message on stderr" >&2
    cat "$WORK/bad.err" >&2
    exit 1
fi

# A typo in the script must fail, not print a benchmark of something else.
for BAD in "--frames 12abc" "--frames" "--press" "--load-state" \
           "--warmup 4294967295" "--warmup 5x" "--press nope:a:1" \
           "--press 10:a:x" "--press 10:a:0" "--press 10" \
           "--frmaes 10" "extra-positional"; do
    # $BAD deliberately unquoted: it is a flag plus an optional value.
    if "$BENCH" "$CORE" "$ROM" $BAD > "$WORK/arg.json" 2> "$WORK/arg.err"; then
        echo "FAIL: vjbench accepted '$BAD'" >&2
        exit 1
    fi
    if [ -s "$WORK/arg.json" ]; then
        echo "FAIL: vjbench printed output for '$BAD'" >&2
        exit 1
    fi
done

# The core uses the first of a repeated option, so the JSON must name it.
"$BENCH" "$CORE" "$ROM" --warmup 5 --frames 10 \
    --option virtualjaguar_dram_timing=disabled \
    --option virtualjaguar_dram_timing=measured > "$WORK/dup.json" 2> "$WORK/dup.err"
if ! grep -q '"dram_timing":"disabled"' "$WORK/dup.json"; then
    echo "FAIL: dram_timing does not name the value the core used" >&2
    exit 1
fi
if [ "$(grep -o '"virtualjaguar_dram_timing":"[a-z]*"' "$WORK/dup.json")" \
        != '"virtualjaguar_dram_timing":"disabled"' ]; then
    echo "FAIL: options does not list the repeated key once, as used" >&2
    exit 1
fi

# A profile left at VJ_BUS_PROFILE by an earlier run must not survive a run
# that writes none (here: no core to write one).
echo '{"stale":true}' > "$WORK/stale.jsonl"
if VJ_BUS_PROFILE="$WORK/stale.jsonl" "$BENCH" "$WORK/no-such-core.so" "$ROM" \
        --frames 5 > "$WORK/stale.json" 2> "$WORK/stale.err"; then
    echo "FAIL: vjbench exited 0 without a core" >&2
    exit 1
fi
if [ -e "$WORK/stale.jsonl" ]; then
    echo "FAIL: an earlier run's bus profile was left in place" >&2
    exit 1
fi

# A report left at VJ_ADVISOR by an earlier run survives a run that fails
# (here: no core), and no temp file is left beside it.
mkdir "$WORK/adv"
echo '{"earlier":true}' > "$WORK/adv/report.jsonl"
if VJ_ADVISOR="$WORK/adv/report.jsonl" "$BENCH" "$WORK/no-such-core.so" \
        "$ROM" --frames 5 > "$WORK/adv.json" 2> "$WORK/adv.err"; then
    echo "FAIL: vjbench exited 0 without a core (VJ_ADVISOR)" >&2
    exit 1
fi
if [ "$(cat "$WORK/adv/report.jsonl")" != '{"earlier":true}' ]; then
    echo "FAIL: a failed run removed or changed the earlier adviser report" >&2
    exit 1
fi
# A run that succeeds replaces it with this run's report, and the JSON
# carries the same report.
VJ_ADVISOR="$WORK/adv/report.jsonl" "$BENCH" "$CORE" "$ROM" --warmup 5 \
    --frames 10 > "$WORK/adv.json" 2> "$WORK/adv.err" || {
    echo "FAIL: vjbench with VJ_ADVISOR set exited non-zero" >&2
    cat "$WORK/adv.err" >&2
    exit 1
}
if [ "$(ls -A "$WORK/adv")" != "report.jsonl" ]; then
    echo "FAIL: temp files left beside VJ_ADVISOR: $(ls -A "$WORK/adv")" >&2
    exit 1
fi
python3 - "$WORK/adv.json" "$WORK/adv/report.jsonl" <<'PY'
import json
import sys

bench = json.load(open(sys.argv[1]))
lines = [json.loads(l) for l in open(sys.argv[2]) if l.strip()]
if "earlier" in lines[0]:
    sys.exit("FAIL: VJ_ADVISOR still holds the earlier report")
full = [l for l in lines if l.get("partial") is False]
if not full or bench.get("advisor") != full[0]:
    sys.exit("FAIL: VJ_ADVISOR file and \"advisor\" disagree")
PY

# A run whose --out cannot be written fails and keeps the report already
# at VJ_ADVISOR: it is replaced only after the JSON is out.
cp "$WORK/adv/report.jsonl" "$WORK/adv-before.jsonl"
if VJ_ADVISOR="$WORK/adv/report.jsonl" "$BENCH" "$CORE" "$ROM" --warmup 5 \
        --frames 10 --out "$WORK/no-such-dir/out.json" \
        2> "$WORK/adv-out.err"; then
    echo "FAIL: vjbench exited 0 with an unwritable --out (VJ_ADVISOR)" >&2
    exit 1
fi
if ! cmp -s "$WORK/adv/report.jsonl" "$WORK/adv-before.jsonl"; then
    echo "FAIL: a run whose --out failed replaced the adviser report" >&2
    exit 1
fi
if [ "$(ls -A "$WORK/adv")" != "report.jsonl" ]; then
    echo "FAIL: temp files left beside VJ_ADVISOR after a failed --out:" \
        "$(ls -A "$WORK/adv")" >&2
    exit 1
fi

# A VJ_ADVISOR path too long for the temp file beside it is refused
# (exit 2, no JSON), never silently swapped for another destination.
LONGP="$WORK/adv/$(printf 'x%.0s' $(seq 1 1010))"
rc=0
VJ_ADVISOR="$LONGP" "$BENCH" "$CORE" "$ROM" --frames 5 \
    > "$WORK/long.json" 2> "$WORK/long.err" || rc=$?
if [ "$rc" -ne 2 ] || [ -s "$WORK/long.json" ] \
        || ! grep -q "VJ_ADVISOR path is too long" "$WORK/long.err"; then
    echo "FAIL: a too-long VJ_ADVISOR path was not refused (rc=$rc)" >&2
    cat "$WORK/long.err" >&2
    exit 1
fi

echo "vjbench_test: PASS"
