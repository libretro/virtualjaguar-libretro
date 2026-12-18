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
#   (d) a ROM the core rejects gives a non-zero exit and no JSON;
#   (e) --timeline-frame writes the bus timeline as CSV and JSON, and the
#       run is otherwise byte-identical to one without it (same
#       video_hash: the timeline only observes);
#   (f) --dump-hw (docs/hw-state-dump.md) leaves the emulation alone: the
#       report, video_hash included, is byte-identical (host cut) with and
#       without a dump, and the JSON dump parses with every section in it;
#   (g) --out naming the --dump-hw-out file (same string, or a second name
#       for it) is refused and never truncates the dump.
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
                  ("video_hash", str), ("bus", dict), ("host", dict)):
    need(d, key, kind)
for key in ("load_state", "timeline_frame"):
    if key not in d:
        sys.exit("FAIL: missing key %s" % key)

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
expect(re.fullmatch(r"[0-9a-f]{16}", d["video_hash"]), "video_hash format")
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

# (e) --dump-hw: same report with and without a dump, text and JSON.
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --dump-hw 60 --dump-hw-format json \
    --dump-hw-out "$WORK/hw.json" > "$WORK/c.json" 2> "$WORK/c.err" || {
    echo "FAIL: vjbench --dump-hw (json) exited non-zero" >&2
    cat "$WORK/c.err" >&2
    exit 1
}
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --dump-hw 0 \
    > "$WORK/d.json" 2> "$WORK/hw.txt" || {
    echo "FAIL: vjbench --dump-hw (text, stderr) exited non-zero" >&2
    cat "$WORK/hw.txt" >&2
    exit 1
}
python3 - "$WORK/a.json" "$WORK/c.json" "$WORK/d.json" "$WORK/hw.json" \
    "$WORK/hw.txt" <<'PY'
import json
import re
import sys

host_re = re.compile(r',\s*"host":\{[^{}]*\}\}\s*\Z')
cut = [host_re.sub("}\n", open(p).read()) for p in sys.argv[1:4]]
if not (cut[0] == cut[1] == cut[2]):
    sys.exit("FAIL: --dump-hw changed the emulation (report differs):\n%s\n---\n%s"
             % (cut[0], cut[1] if cut[0] != cut[1] else cut[2]))
hw = json.load(open(sys.argv[4]))
for sec in ("meta", "tom", "op_list", "blitter", "jerry", "interrupts",
            "gpu", "dsp", "m68k"):
    if sec not in hw:
        sys.exit("FAIL: hw dump lacks section %s" % sec)
if hw["meta"]["frame"] != 60:
    sys.exit("FAIL: hw dump frame is %r, expected 60" % hw["meta"]["frame"])
if hw["tom"]["timing"]["line_rate_hz"] <= 0 or hw["op_list"]["objects"] < 1:
    sys.exit("FAIL: hw dump timing / op list empty")
if len(hw["gpu"]["bank0"]) != 32 or len(hw["m68k"]["d"]) != 8:
    sys.exit("FAIL: hw dump register arrays")
txt = open(sys.argv[5]).read()
if "[m68k]" not in txt or "[op_list]" not in txt:
    sys.exit("FAIL: text hw dump on stderr lacks sections")
print("vjbench_test: --dump-hw leaves the report (video_hash %s) identical"
      % json.loads(cut[0])["video_hash"])
PY

# (f) --out must never truncate the --dump-hw-out file.  The same string is
# a usage error before the run (exit 2, nothing written); a second name for
# it (here with a "./" in it, the file does not exist yet) is caught once
# the dump exists: exit 1, the dump kept intact, no report.
if "$BENCH" "$CORE" "$ROM" --warmup 0 --frames 2 --dump-hw 1 \
        --dump-hw-out "$WORK/same.out" --out "$WORK/same.out" \
        > "$WORK/same.stdout" 2> "$WORK/same.err"; then
    echo "FAIL: vjbench accepted the same file for --out and --dump-hw-out" >&2
    exit 1
elif [ $? -ne 2 ] || [ -e "$WORK/same.out" ] || [ -s "$WORK/same.stdout" ]; then
    echo "FAIL: same --out/--dump-hw-out: want exit 2 and nothing written" >&2
    exit 1
fi
if "$BENCH" "$CORE" "$ROM" --warmup 0 --frames 2 --dump-hw 1 \
        --dump-hw-format json --dump-hw-out "$WORK/alias.out" \
        --out "$WORK/./alias.out" \
        > "$WORK/alias.stdout" 2> "$WORK/alias.err"; then
    echo "FAIL: vjbench accepted a second name of --dump-hw-out as --out" >&2
    exit 1
fi
python3 - "$WORK/alias.out" <<'PY2'
import json
import sys
d = json.load(open(sys.argv[1]))
if "schema_version" in d or "meta" not in d:
    sys.exit("FAIL: --out overwrote the --dump-hw-out file")
PY2
if [ -s "$WORK/alias.stdout" ]; then
    echo "FAIL: vjbench printed a report after refusing --out" >&2
    exit 1
fi

# A typo in the script must fail, not print a benchmark of something else.
for BAD in "--frames 12abc" "--frames" "--press" "--load-state" \
           "--warmup 4294967295" "--warmup 5x" "--press nope:a:1" \
           "--press 10:a:x" "--press 10:a:0" "--press 10" \
           "--frmaes 10" "extra-positional" "--timeline-frame 0" \
           "--timeline-frame 5" "--timeline-csv $WORK/x.csv" \
           "--timeline-frame 5 --timeline-csv" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 9:3" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 9" \
           "--timeline-frame 5 --timeline-csv $WORK/x.tl --timeline-json $WORK/x.tl" \
           "--timeline-frame 5 --timeline-csv $WORK/x.tl --timeline-json $WORK/./x.tl" \
           "--timeline-frame 5 --timeline-csv $WORK/x.tl --dump-hw 5 --dump-hw-out $WORK/./x.tl" \
           "--dump-hw" "--dump-hw x" \
           "--dump-hw 5 --dump-hw 6" "--dump-hw-format xml" \
           "--dump-hw 100000"; do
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

# The report must not replace a timeline file: refused before either is
# written, however the two paths are spelled.
for TL in "--timeline-csv" "--timeline-json" \
          "--timeline-csv-alias" "--timeline-json-alias"; do
    rm -f "$WORK/same.out"
    OUT="$WORK/same.out"
    case "$TL" in *-alias) TL="${TL%-alias}"; OUT="$WORK/./same.out" ;; esac
    if "$BENCH" "$CORE" "$ROM" --frames 10 --timeline-frame 5 \
            "$TL" "$WORK/same.out" --out "$OUT" \
            > "$WORK/same.json" 2> "$WORK/same.err"; then
        echo "FAIL: vjbench accepted --out naming the $TL file" >&2
        exit 1
    fi
    if [ -e "$WORK/same.out" ] || [ -s "$WORK/same.json" ]; then
        echo "FAIL: vjbench wrote output with --out naming the $TL file" >&2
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

# A run that fails before it records leaves an earlier export alone.
echo 'earlier export' > "$WORK/keep.csv"
if "$BENCH" "$WORK/no-such-core.so" "$ROM" --frames 10 --timeline-frame 5 \
        --timeline-csv "$WORK/keep.csv" > "$WORK/keep.json" 2> "$WORK/keep.err"; then
    echo "FAIL: vjbench exited 0 without a core" >&2
    exit 1
fi
if [ "$(cat "$WORK/keep.csv" 2>/dev/null)" != 'earlier export' ]; then
    echo "FAIL: a failed run removed or changed an earlier timeline export" >&2
    exit 1
fi

# (e) the bus timeline: run frame 60 of the same command, as CSV and JSON.
# Files from an earlier run are replaced by this run's.
echo 'stale' > "$WORK/tl.csv"
echo 'stale' > "$WORK/tl.json"
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --timeline-frame 60 \
    --timeline-csv "$WORK/tl.csv" --timeline-json "$WORK/tl.json" \
    --out "$WORK/tl_run.json" 2> "$WORK/tl.err" || {
    echo "FAIL: vjbench --timeline-frame exited non-zero" >&2
    cat "$WORK/tl.err" >&2
    exit 1
}
# A frame past the end of the run is an error, not a silent no-file, and
# does not count an earlier run's file as this one's or remove it.
echo 'earlier export' > "$WORK/late.csv"
if "$BENCH" "$CORE" "$ROM" --warmup 0 --frames 5 --timeline-frame 6 \
        --timeline-csv "$WORK/late.csv" > "$WORK/late.json" 2> "$WORK/late.err"; then
    echo "FAIL: vjbench accepted a timeline frame past the run" >&2
    exit 1
fi
if [ "$(cat "$WORK/late.csv" 2>/dev/null)" != 'earlier export' ]; then
    echo "FAIL: a failed timeline run removed or changed an earlier export" >&2
    exit 1
fi
# No temporary timeline file is left behind, run passed or failed.
if ls "$WORK" | grep -Eq '\.(csv|json|tl|out)\.[A-Za-z0-9]{6}$'; then
    echo "FAIL: vjbench left a temporary timeline file:" >&2
    ls "$WORK" >&2
    exit 1
fi
python3 - "$WORK/b.json" "$WORK/tl_run.json" "$WORK/tl.csv" "$WORK/tl.json" <<'PY'
import csv
import json
import re
import sys

def expect(cond, what):
    if not cond:
        sys.exit("FAIL: " + what)

host_re = re.compile(r',\s*"host":\{[^{}]*\}\}\s*\Z')
off, on = (host_re.sub("}", open(p).read()) for p in sys.argv[1:3])
off_d, on_d = json.loads(off), json.loads(on)
expect(off_d["timeline_frame"] is None and on_d["timeline_frame"] == 60,
       "timeline_frame not reported")
on_d["timeline_frame"] = None
expect(off_d == on_d, "recording the timeline changed the run (video_hash "
       "%s vs %s)" % (off_d["video_hash"], on_d["video_hash"]))

masters = ["m68k", "gpu", "dsp", "blitter", "op", "refresh", "idle"]
tl = json.load(open(sys.argv[4]))
expect(tl["frame"] == 60, "timeline frame is %r" % tl["frame"])
expect(tl["frame_clks"] > 0 and tl["window_clks"] == tl["frame_clks"],
       "timeline window is not the whole frame")
expect(sorted(tl["busy_clks"]) == sorted(masters), "busy_clks keys")
expect(sorted(tl["share_pct"]) == sorted(masters), "share_pct keys")
expect(tl["span_fields"] == ["master", "start", "len", "busy", "line"],
       "span_fields")
expect(len(tl["spans"]) == tl["spans_kept"] > 0, "spans_kept")
expect(tl["busy_clks"]["op"] > 0 and tl["busy_clks"]["refresh"] > 0,
       "no OP or refresh time in the timeline")
ends = {}
last = -1
for m, start, length, busy, line in tl["spans"]:
    expect(m in masters and 0 < busy <= length and 0 <= line <= 1023,
           "bad span %r" % [m, start, length, busy, line])
    expect(start >= last, "spans not sorted by start")
    expect(start >= ends.get(m, 0), "a master's spans overlap")
    last, ends[m] = start, start + length
rows = list(csv.reader(open(sys.argv[3])))
expect(rows[0] == ["frame", "master", "start", "len", "busy", "line"],
       "csv header %r" % rows[0])
expect([[r[1]] + [int(x) for x in r[2:]] for r in rows[1:]] == tl["spans"],
       "csv rows differ from the JSON spans")
print("vjbench_test: timeline ok, %d spans, video_hash %s identical with it"
      % (len(tl["spans"]), on_d["video_hash"]))
PY

echo "vjbench_test: PASS"
