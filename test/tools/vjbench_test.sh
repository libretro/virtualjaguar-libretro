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
#   (e) --instr-trace writes a CSV for the first measured frame and reports
#       its row count under "instr_trace" (docs/instruction-trace.md); a
#       path the core cannot take, one that is not a plain file, one that
#       (or whose .part file) is an input or another output of the run, and
#       a window that ends after the run's last frame are refused without
#       touching anything, and a trace the core could not write,
#       or could not finish writing (a file that fills up), fails the run.
#       A VJ_INSTR_TRACE (or _MAX) inherited from the caller never reaches
#       the core, and the trace's core option is refused without the flag.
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

# (f) --dump-hw: same report with and without a dump, text and JSON.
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

# (g) --out must never truncate the --dump-hw-out file.  The same string is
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
           "--frmaes 10" "extra-positional" "--instr-trace" \
           "--instr-trace-cpu 68k" "--instr-trace-frames 5" \
           "--instr-trace-frames 0:1" "--instr-trace-frames 3:0" \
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

# (e) the instruction trace: default window = first measured frame.
"$BENCH" "$CORE" "$ROM" --warmup 5 --frames 3 --instr-trace "$WORK/t.csv" \
    --instr-trace-cpu gpu > "$WORK/t.json" 2> "$WORK/t.err" || {
    echo "FAIL: vjbench --instr-trace exited non-zero" >&2
    cat "$WORK/t.err" >&2
    exit 1
}
python3 - "$WORK/t.json" "$WORK/t.csv" <<'PY'
import csv
import json
import sys

d = json.load(open(sys.argv[1]))
t = d.get("instr_trace")
if not isinstance(t, dict):
    sys.exit("FAIL: no instr_trace object")
rows = list(csv.DictReader(open(sys.argv[2])))
if t.get("cpu") != "gpu" or t.get("frames") != "6:1":
    sys.exit("FAIL: instr_trace echoes %r" % t)
if t.get("rows") != len(rows) or not rows:
    sys.exit("FAIL: instr_trace.rows=%r, file has %d" % (t.get("rows"),
                                                        len(rows)))
for r in rows:
    if r["cpu"] != "gpu" or r["frame"] != "6":
        sys.exit("FAIL: row outside the window: %r" % r)
    parts = sum(int(r[k]) for k in ("score", "raw", "port", "flags",
                                    "extra", "mem", "branch", "other"))
    if parts != int(r["wait"]):
        sys.exit("FAIL: wait column does not add up: %r" % r)
print("vjbench_test: instr_trace ok, %d GPU rows in frame 6" % len(rows))
PY

# A trace path that names one of the run's inputs or outputs (itself, or
# through its .part file, in any spelling) is refused before anything is
# removed.  Copies only: a regression must not eat the repo's ROM.
cp "$ROM" "$WORK/rom.j64"
cp "$ROM" "$WORK/rp.part"
ROMSUM="$(cksum < "$ROM")"
echo keep > "$WORK/o.json"
for CASE in "rom:$WORK/rom.j64:$WORK/rom.j64" \
            "spelled:$WORK/rom.j64:$WORK/./rom.j64" \
            "part:$WORK/rp.part:$WORK/rp" \
            "out:$WORK/rom.j64:$WORK/o.json"; do
    IFS=: read -r NAME CROM TPATH <<< "$CASE"
    if "$BENCH" "$CORE" "$CROM" --frames 3 --out "$WORK/o.json" \
            --instr-trace "$TPATH" > "$WORK/coll.json" 2> "$WORK/coll.err"; then
        echo "FAIL: vjbench accepted a trace path that collides ($NAME)" >&2
        exit 1
    fi
    if ! grep -q "is the same file as" "$WORK/coll.err" \
            || [ "$(cksum < "$WORK/rom.j64")" != "$ROMSUM" ] \
            || [ "$(cksum < "$WORK/rp.part")" != "$ROMSUM" ] \
            || [ "$(cat "$WORK/o.json")" != keep ] || [ -s "$WORK/coll.json" ]; then
        echo "FAIL: a colliding trace path ($NAME) was not refused cleanly" >&2
        cat "$WORK/coll.err" >&2
        exit 1
    fi
done

# vjbench controls the trace only through its own flags: a VJ_INSTR_TRACE
# (and companions) inherited from the caller is cleared, not handed to the
# core unchecked.  Here it names the ROM, which must come through intact.
cp "$ROM" "$WORK/rom.j64"
if ! VJ_INSTR_TRACE="$WORK/rom.j64" VJ_INSTR_TRACE_CPU=gpu \
        VJ_INSTR_TRACE_FRAMES=1:1 "$BENCH" "$CORE" "$WORK/rom.j64" \
        --warmup 2 --frames 3 > "$WORK/inh.json" 2> "$WORK/inh.err"; then
    echo "FAIL: vjbench failed with an inherited VJ_INSTR_TRACE" >&2
    cat "$WORK/inh.err" >&2
    exit 1
fi
if [ "$(cksum < "$WORK/rom.j64")" != "$ROMSUM" ] \
        || [ -e "$WORK/rom.j64.part" ] || grep -q instr_trace "$WORK/inh.json"; then
    echo "FAIL: an inherited VJ_INSTR_TRACE reached the core" >&2
    exit 1
fi

# An inherited VJ_INSTR_TRACE_MAX is cleared too: a low cap from the caller
# must not silently cut a --instr-trace short.
if ! VJ_INSTR_TRACE_MAX=1 "$BENCH" "$CORE" "$ROM" --warmup 5 --frames 3 \
        --instr-trace "$WORK/max.csv" --instr-trace-cpu gpu \
        > "$WORK/max.json" 2> "$WORK/max.err"; then
    echo "FAIL: vjbench failed with an inherited VJ_INSTR_TRACE_MAX" >&2
    cat "$WORK/max.err" >&2
    exit 1
fi
if ! cmp -s "$WORK/max.csv" "$WORK/t.csv"; then
    echo "FAIL: an inherited VJ_INSTR_TRACE_MAX reached the core" >&2
    exit 1
fi

# The core option turns the trace on too, at a fixed path in the save
# directory that vjbench never checks: refused unless --instr-trace gives
# the path (which then takes over).
for CPU in gpu dsp both; do
    if "$BENCH" "$CORE" "$ROM" --frames 3 \
            --option "virtualjaguar_instr_trace=$CPU" \
            > "$WORK/opt.json" 2> "$WORK/opt.err"; then
        echo "FAIL: vjbench accepted virtualjaguar_instr_trace=$CPU" \
             "without --instr-trace" >&2
        exit 1
    fi
    if ! grep -q "virtualjaguar_instr_trace" "$WORK/opt.err" \
            || [ -s "$WORK/opt.json" ]; then
        echo "FAIL: virtualjaguar_instr_trace=$CPU not refused cleanly" >&2
        cat "$WORK/opt.err" >&2
        exit 1
    fi
done

# The option's own off value ("disabled") leaves the trace off and is fine.
if ! "$BENCH" "$CORE" "$ROM" --frames 3 \
        --option "virtualjaguar_instr_trace=disabled" \
        > "$WORK/optoff.json" 2> "$WORK/optoff.err"; then
    echo "FAIL: vjbench refused virtualjaguar_instr_trace=disabled" >&2
    cat "$WORK/optoff.err" >&2
    exit 1
fi

# The same for a trace path that names the caller's VJ_BUS_PROFILE (itself
# or through its .part file): refused, and the profile already there is
# kept, not removed as a stale one first.
for CASE in "$WORK/keep.jsonl:$WORK/keep.jsonl" "$WORK/kp.part:$WORK/kp"; do
    IFS=: read -r PROF TPATH <<< "$CASE"
    echo '{"keep":true}' > "$PROF"
    if VJ_BUS_PROFILE="$PROF" "$BENCH" "$CORE" "$ROM" --frames 3 \
            --instr-trace "$TPATH" > "$WORK/coll.json" 2> "$WORK/coll.err"; then
        echo "FAIL: vjbench accepted a trace path that is the bus profile" >&2
        exit 1
    fi
    if ! grep -q "is the same file as the bus profile" "$WORK/coll.err" \
            || [ "$(cat "$PROF")" != '{"keep":true}' ]; then
        echo "FAIL: a trace path naming the bus profile ($TPATH) removed it" >&2
        cat "$WORK/coll.err" >&2
        exit 1
    fi
done

# A window that ends after the run's last frame (warmup + frames) is
# refused; one that ends on it runs.
if "$BENCH" "$CORE" "$ROM" --warmup 5 --frames 3 --instr-trace "$WORK/w.csv" \
        --instr-trace-frames 8:2 > "$WORK/w.json" 2> "$WORK/w.err"; then
    echo "FAIL: vjbench accepted a trace window past the end of the run" >&2
    exit 1
fi
if ! grep -q "ends after the run's last frame" "$WORK/w.err" || [ -s "$WORK/w.json" ]; then
    echo "FAIL: no clear message for a trace window past the run" >&2
    cat "$WORK/w.err" >&2
    exit 1
fi
"$BENCH" "$CORE" "$ROM" --warmup 5 --frames 3 --instr-trace "$WORK/w.csv" \
    --instr-trace-cpu gpu --instr-trace-frames 7:2 > "$WORK/w.json" 2> "$WORK/w.err" || {
    echo "FAIL: vjbench refused a trace window ending on the run's last frame" >&2
    cat "$WORK/w.err" >&2
    exit 1
}
if ! grep -q '"frames":"7:2"' "$WORK/w.json" \
        || [ "$(cut -d, -f2 "$WORK/w.csv" | sed 1d | sort -u | tr '\n' ' ')" != "7 8 " ]; then
    echo "FAIL: the window 7:2 did not trace frames 7 and 8" >&2
    exit 1
fi

# A trace path the core cannot take is refused before an existing file of
# that name is touched.  The path is padded with "/." so it names a file
# that exists without needing a directory tree deeper than the host allows
# (macOS caps a path at 1024 bytes, the same as ITRACE_PATH_MAX).
LONG="$WORK$(printf '/.%.0s' $(seq 1 520))"
echo keep > "$WORK/keep.csv"
if "$BENCH" "$CORE" "$ROM" --frames 3 --instr-trace "$LONG/keep.csv" \
        > "$WORK/long.json" 2> "$WORK/long.err"; then
    echo "FAIL: vjbench accepted a trace path longer than the core takes" >&2
    exit 1
fi
if [ "$(cat "$WORK/keep.csv")" != keep ] || [ -s "$WORK/long.json" ]; then
    echo "FAIL: a refused trace path still replaced the file or printed JSON" >&2
    exit 1
fi

# A trace the core could not write fails the run instead of "rows":-1.
if "$BENCH" "$CORE" "$ROM" --frames 3 --instr-trace "$WORK/no-such-dir/t.csv" \
        > "$WORK/nodir.json" 2> "$WORK/nodir.err"; then
    echo "FAIL: vjbench exited 0 although the core wrote no trace" >&2
    exit 1
fi
if ! grep -q "wrote no instruction trace" "$WORK/nodir.err" || [ -s "$WORK/nodir.json" ]; then
    echo "FAIL: no clear message for an unwritten trace" >&2
    cat "$WORK/nodir.err" >&2
    exit 1
fi

# A trace the core stopped writing (the file filled up) fails the run: the
# core leaves it at FILE.part and nothing at FILE, so a partial trace is
# never counted as a whole one.  64 KB holds the header and some rows of
# yarc's GPU frame, not all of them.
if ( trap '' XFSZ; ulimit -f 64; "$BENCH" "$CORE" "$ROM" --warmup 5 --frames 3 \
        --instr-trace "$WORK/full.csv" --instr-trace-cpu gpu \
        > "$WORK/full.json" 2> "$WORK/full.err" ); then
    echo "FAIL: vjbench exited 0 on a trace the core could not finish" >&2
    exit 1
fi
if ! grep -q "instruction trace is incomplete" "$WORK/full.err" \
        || [ -e "$WORK/full.csv" ] || [ ! -s "$WORK/full.csv.part" ] \
        || [ -s "$WORK/full.json" ]; then
    echo "FAIL: an incomplete trace was not reported as such" >&2
    cat "$WORK/full.err" >&2
    exit 1
fi

# A path that is not a plain file is refused and left alone.
mkfifo "$WORK/fifo.csv"
if "$BENCH" "$CORE" "$ROM" --frames 3 --instr-trace "$WORK/fifo.csv" \
        > "$WORK/fifo.json" 2> "$WORK/fifo.err"; then
    echo "FAIL: vjbench accepted a trace path that is not a plain file" >&2
    exit 1
fi
if ! grep -q "is not a plain file" "$WORK/fifo.err" || [ ! -p "$WORK/fifo.csv" ]; then
    echo "FAIL: a FIFO trace path was not refused, or was removed" >&2
    cat "$WORK/fifo.err" >&2
    exit 1
fi

echo "vjbench_test: PASS"
