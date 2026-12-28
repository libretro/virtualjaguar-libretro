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
#   (e) --hotspots adds a "hotspots" report whose window is exactly the
#       measured frames, deterministic, and changes nothing else;
#   (f) a failed run leaves an earlier VJ_HOTSPOT_PROFILE report as it
#       was, and a run that succeeds replaces it, with no temp files left;
#   (g) the earlier report also survives a run whose --out cannot be
#       written, a directory given as VJ_HOTSPOT_PROFILE is refused and
#       left in place, and --out naming the same file is refused;
#   (h) without --out, a run whose report cannot be installed prints
#       nothing, exits non-zero and keeps the earlier report; with --out
#       it also keeps the earlier --out file;
#   (i) an overlong VJ_HOTSPOT_PROFILE is a usage error (exit 2), and so
#       is one that names the ROM or a BIOS image in --system-dir.
#   (j) --dump-hw (docs/hw-state-dump.md) leaves the emulation alone: the
#       report, video_hash included, is byte-identical (host cut) with and
#       without a dump, and the JSON dump parses with every section in it;
#   (k) --out naming the --dump-hw-out file (same string, or a second name
#       for it) is refused and never truncates the dump.
#   (l) --bus-trace (#1311): the trace has the asked-for access lines in
#       the documented format, is byte-identical across two runs, and
#       turning it on changes no emulated number in the JSON;
#   (m) a --bus-trace-out that is another file of the run (the bus
#       profile, --out or a dangling --out link to it, the ROM, a BIOS
#       image in --system-dir or linked from it, or a BIOS name in the
#       default system directory), also spelled another way, or that is a
#       directory, is refused, and nothing is removed;
#   (n) a trace path that is not UTF-8 still gives JSON that parses, and
#       its "file" gives the path's bytes back (surrogateescape);
#   (o) --advisor adds an "advisor" object for exactly the measured
#       window and changes no other emulated number.
#   (p) --instr-trace writes a CSV for the first measured frame and reports
#       its row count under "instr_trace" (docs/instruction-trace.md); a
#       path the core cannot take, one that is not a plain file, one that
#       (or whose .part file) is an input, a BIOS image or another output
#       of the run, and a window that ends after the run's last frame
#       are refused without
#       touching anything, and a trace the core could not write,
#       or could not finish writing (a file that fills up), fails the run.
#       A VJ_INSTR_TRACE (or _MAX) inherited from the caller never reaches
#       the core, and the trace's core option is refused without the flag.
#   (q) --timeline-frame writes the bus timeline as CSV and JSON, and the
#       run is otherwise byte-identical to one without it (same
#       video_hash: the timeline only observes);
#   (r) --out naming something that is not a regular file is written
#       directly, as before staging: a symlink (to a file, or to
#       /dev/stdout) stays a symlink and its target gets the JSON, --out
#       /dev/fd/1 reaches stdout, and a FIFO stays a FIFO and its reader
#       gets the JSON.
#   (s) the hot-spot report, the adviser's report and the instruction
#       trace (or its .part file) naming a timeline file, and --out (also
#       through a link), the hot-spot report or a timeline file naming a
#       VJ_BUS_TRACE the caller set, are refused with nothing touched.
#   (t) an --out link to a directory fails with the hot-spot report kept;
#       a dangling --out link stays a link and its file is made; a link
#       to a regular file in /dev/shm keeps that file whole when the last
#       write fails.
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
for key in ("load_state", "timeline_frame", "bus_trace"):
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
need(bus, "events", dict, "bus.")
need(bus, "dram_page_miss_pct", num, "bus.")
for key in ("dram_row_hits", "dram_page_misses", "refresh_cycles",
            "m68k_handovers"):
    need(bus["events"], key, int, "bus.events.")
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
expect(d["bus_trace"] is None, "bus_trace is not null without --bus-trace")
ev = bus["events"]
expect(ev["refresh_cycles"] > 0 and ev["m68k_handovers"] > 0
       and ev["dram_row_hits"] > 0 and ev["dram_page_misses"] > 0,
       "bus.events has a zero counter: %r" % ev)
expect(abs(bus["dram_page_miss_pct"] - 100.0 * ev["dram_page_misses"]
           / (ev["dram_row_hits"] + ev["dram_page_misses"])) < 0.001,
       "bus.dram_page_miss_pct does not match bus.events")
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

# (o) --advisor: an "advisor" object for exactly the measured window, and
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

# (j) --dump-hw: same report with and without a dump, text and JSON.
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

# (k) --out must never truncate the --dump-hw-out file.  The same string is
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
           "--hotspots 0" "--hotspots 65" "--hotspots" \
           "--warmup 4294967295" "--warmup 5x" "--press nope:a:1" \
           "--press 10:a:x" "--press 10:a:0" "--press 10" \
           "--frmaes 10" "extra-positional" "--instr-trace" \
           "--instr-trace-cpu 68k" "--instr-trace-frames 5" \
           "--instr-trace-frames 0:1" "--instr-trace-frames 3:0" \
           "--timeline-frame 0" \
           "--timeline-frame 5" "--timeline-csv $WORK/x.csv" \
           "--timeline-frame 5 --timeline-csv" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 9:3" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 9" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 1024:1024" \
           "--timeline-frame 5 --timeline-json $WORK/x.json --timeline-lines 0:1024" \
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

# Instruction fetch tags must be correct independently of DRAM timing.
for mode in disabled enabled measured; do
    "$BENCH" "$CORE" "$ROM" --frames 3 --warmup 0 \
        --option "virtualjaguar_dram_timing=$mode" --bus-trace 1000@1 \
        --bus-trace-out "$WORK/fetch-$mode.txt" > "$WORK/fetch-$mode.json" 2> "$WORK/fetch-$mode.err"
    if ! grep -Eq '^[0-9]+ [0-9]+ [0-9]+ 68K F 802000 ' "$WORK/fetch-$mode.txt"; then
        echo "FAIL: bus trace did not tag the boot opcode as a fetch in $mode mode" >&2
        exit 1
    fi
done

# (l) the bus trace.  Same run as (a), tracing 3000 accesses from frame
# 40 (warmup included, as --press counts), twice.
for T in t1 t2; do
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --bus-trace 3000@40+1000 \
        --bus-trace-out "$WORK/$T.txt" > "$WORK/$T.json" 2> "$WORK/$T.err" || {
        echo "FAIL: vjbench --bus-trace exited non-zero" >&2
        cat "$WORK/$T.err" >&2
        exit 1
    }
done
if ! cmp -s "$WORK/t1.txt" "$WORK/t2.txt"; then
    echo "FAIL: two bus traces of the same run differ" >&2
    exit 1
fi
python3 - "$WORK/a.json" "$WORK/t1.json" "$WORK/t1.txt" <<'PY'
import json
import re
import sys

def expect(cond, what):
    if not cond:
        sys.exit("FAIL: " + what)

a, t = (json.load(open(p)) for p in sys.argv[1:3])
bt = t["bus_trace"]
expect(isinstance(bt, dict) and bt.get("spec") == "3000@40+1000"
       and bt.get("lines") == 3000 and bt.get("complete") is True,
       "bus_trace object: %r" % (bt,))
for d in (a, t):
    d.pop("host")
    d.pop("bus_trace")
expect(a == t, "turning the bus trace on changed an emulated number")

line_re = re.compile(r"-?\d+ \d+ -?\d+ (68K|GPU|DSP|OP|BLT|REF) [RWFB-] "
                     r"[0-9a-f]{6} [0-9a-f]+ [0124] \d+\.\d\d -?\d+ -?\d+ "
                     r"(hit|miss|-)\Z")
lines = open(sys.argv[3]).read().splitlines()
expect(lines[0].startswith("# Virtual Jaguar bus trace 1"), "trace header")
expect(lines[-1].startswith("# end: 3000 accesses, frames 40 to "),
       "trace end line: %r" % lines[-1])
body = [l for l in lines if not l.startswith("#")]
expect(len(body) == 3000, "trace has %d access lines" % len(body))
masters = set()
for n, l in enumerate(body):
    expect(line_re.match(l), "trace line %d not as documented: %r" % (n, l))
    f = l.split()
    expect(int(f[0]) == n and int(f[1]) >= 40,
           "trace line %d: seq or frame" % n)
    masters.add(f[3])
expect(int(body[0].split()[2]) >= 1000, "+1000 did not skip the frame's start")
expect({"68K", "OP", "REF"} <= masters, "trace lacks a master: %r" % masters)
print("vjbench_test: bus trace ok (%d lines, masters %s), emulation unchanged"
      % (len(body), " ".join(sorted(masters))))
PY

# A spec the core refuses fails before the run, with no JSON.
for BAD in "--bus-trace" "--bus-trace 0" "--bus-trace 5@x" \
           "--bus-trace 5@1+"; do
    # $BAD deliberately unquoted: it is a flag plus an optional value.
    if "$BENCH" "$CORE" "$ROM" --frames 3 --warmup 0 $BAD \
            --bus-trace-out "$WORK/bad-trace.txt" \
            > "$WORK/arg.json" 2> "$WORK/arg.err"; then
        echo "FAIL: vjbench accepted '$BAD'" >&2
        exit 1
    fi
    if [ -s "$WORK/arg.json" ]; then
        echo "FAIL: vjbench printed output for '$BAD'" >&2
        exit 1
    fi
done

# A trace path that is another file of the run is refused before anything
# is removed or written: the bus profile (the core would write both to
# one file), the JSON output, or the ROM itself.
cp "$ROM" "$WORK/rom-copy.j64"
printf 'keep' > "$WORK/keep.json"
# A profile an earlier run left, named another way (it must still be there
# when the paths are compared), and one that does not exist yet.
printf 'stale' > "$WORK/prof.txt"
# A BIOS image in the system directory (the core loads it from there),
# and an --out link that points at the trace path, not written yet.
mkdir -p "$WORK/sys/jaguar"
printf 'bios' > "$WORK/sys/jagboot.rom"
printf 'bios' > "$WORK/sys/jaguar/boot.rom"
ln -s "$WORK/linked.json" "$WORK/out-link.json"
# A BIOS the system directory links to from outside it, and the core's
# own default system directory (/tmp) when --system-dir is not given.
mkdir -p "$WORK/sys2" "$WORK/bios-store"
printf 'bios' > "$WORK/bios-store/jagboot.rom"
ln -s "$WORK/bios-store/jagboot.rom" "$WORK/sys2/jagboot.rom"
TMP_BIOS_WAS=no
[ -e /tmp/jagboot.rom ] && TMP_BIOS_WAS=yes
for CASE in profile profile-alias profile-alias-new out rom bios bios-sub \
        bios-link bios-default out-link; do
    case "$CASE" in
        profile) EXTRA=(--bus-trace-out "$WORK/same.txt")
                 export VJ_BUS_PROFILE="$WORK/same.txt" ;;
        profile-alias)
                 EXTRA=(--bus-trace-out "$WORK/./prof.txt")
                 export VJ_BUS_PROFILE="$WORK/prof.txt" ;;
        profile-alias-new)
                 EXTRA=(--bus-trace-out "$WORK/./new-prof.txt")
                 export VJ_BUS_PROFILE="$WORK/new-prof.txt" ;;
        out)     EXTRA=(--bus-trace-out "$WORK/keep.json"
                        --out "$WORK/./keep.json") ;;
        rom)     EXTRA=(--bus-trace-out "$WORK/./rom-copy.j64") ;;
        bios)    EXTRA=(--system-dir "$WORK/sys"
                        --bus-trace-out "$WORK/sys/jagboot.rom") ;;
        bios-sub) EXTRA=(--system-dir "$WORK/./sys"
                         --bus-trace-out "$WORK/sys/jaguar/boot.rom") ;;
        bios-link) EXTRA=(--system-dir "$WORK/sys2"
                          --bus-trace-out "$WORK/bios-store/jagboot.rom") ;;
        bios-default) EXTRA=(--bus-trace-out /tmp/jagboot.rom) ;;
        out-link) EXTRA=(--bus-trace-out "$WORK/linked.json"
                         --out "$WORK/out-link.json") ;;
    esac
    if "$BENCH" "$CORE" "$WORK/rom-copy.j64" --frames 3 --warmup 0 \
            --bus-trace 10 "${EXTRA[@]}" > "$WORK/clash.json" \
            2> "$WORK/clash.err"; then
        echo "FAIL: vjbench accepted a bus trace path that is the $CASE" >&2
        exit 1
    fi
    unset VJ_BUS_PROFILE
    if ! grep -q "is also another file of this run" "$WORK/clash.err"; then
        echo "FAIL: the $CASE clash was not the reason vjbench gave" >&2
        cat "$WORK/clash.err" >&2
        exit 1
    fi
done
if ! cmp -s "$ROM" "$WORK/rom-copy.j64" \
        || [ "$(cat "$WORK/keep.json")" != keep ] \
        || [ "$(cat "$WORK/prof.txt")" != stale ] \
        || [ -e "$WORK/new-prof.txt" ] || [ -e "$WORK/linked.json" ] \
        || [ "$(cat "$WORK/sys/jagboot.rom")" != bios ] \
        || [ "$(cat "$WORK/sys/jaguar/boot.rom")" != bios ] \
        || [ "$(cat "$WORK/bios-store/jagboot.rom")" != bios ] \
        || { [ "$TMP_BIOS_WAS" = no ] && [ -e /tmp/jagboot.rom ]; }; then
    echo "FAIL: a refused trace path still removed or wrote a file" >&2
    exit 1
fi

# A directory is not replaced (remove() would delete an empty one).
mkdir "$WORK/trace-dir"
if "$BENCH" "$CORE" "$ROM" --frames 3 --warmup 0 --bus-trace 10 \
        --bus-trace-out "$WORK/trace-dir" > "$WORK/dir.json" \
        2> "$WORK/dir.err"; then
    echo "FAIL: vjbench accepted a directory as the bus trace path" >&2
    exit 1
fi
if [ ! -d "$WORK/trace-dir" ] \
        || ! grep -q "is not a regular file" "$WORK/dir.err"; then
    echo "FAIL: a directory trace path was removed, or not the reason" >&2
    cat "$WORK/dir.err" >&2
    exit 1
fi

# A trace path that is not UTF-8: the JSON still parses, and "file" gives
# the bytes back.
# Some file systems (APFS on macOS) refuse names that are not UTF-8; skip
# the check there rather than fail on the file system.
NONUTF="$WORK/tr"$'\xff\xc3-\xc3\xa9.txt'
if ! : > "$NONUTF" 2>/dev/null; then
    echo "vjbench_test: SKIP non-UTF-8 trace path (this file system refuses the name)"
else
rm -f "$NONUTF"
"$BENCH" "$CORE" "$ROM" --frames 3 --warmup 0 --bus-trace 10 \
    --bus-trace-out "$NONUTF" > "$WORK/nonutf.json" 2> "$WORK/nonutf.err" || {
    echo "FAIL: vjbench failed with a non-UTF-8 trace path" >&2
    cat "$WORK/nonutf.err" >&2
    exit 1
}
python3 - "$WORK/nonutf.json" "$WORK" <<'PY'
import json
import os
import sys

raw = open(sys.argv[1], "rb").read()
raw.decode("utf-8")   # the JSON text itself is UTF-8
f = json.loads(raw)["bus_trace"]["file"]
want = os.fsencode(sys.argv[2]) + b"/tr\xff\xc3-\xc3\xa9.txt"
if os.fsencode(f) != want:
    sys.exit("FAIL: bus_trace.file %r does not give the path back" % f)
if not os.path.exists(want):
    sys.exit("FAIL: the non-UTF-8 trace file was not written")
PY
fi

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

# (q) the bus timeline: run frame 60 of the same command, as CSV and JSON.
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

# (e) hot-spot report: two runs with --hotspots, compared with run 1 above.
for R in h1 h2; do
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --hotspots 4 > "$WORK/$R.json" \
        2> "$WORK/$R.err" || {
        echo "FAIL: vjbench --hotspots exited non-zero" >&2
        cat "$WORK/$R.err" >&2
        exit 1
    }
done
python3 - "$WORK/a.json" "$WORK/h1.json" "$WORK/h2.json" <<'PY'
import json
import sys

a, h1, h2 = [json.load(open(p)) for p in sys.argv[1:4]]
def expect(cond, what):
    if not cond:
        sys.exit("FAIL: " + what)
keys = list(h1.keys())
expect("hotspots" not in a, "hotspots present without --hotspots")
expect(keys[-2:] == ["hotspots", "host"], "hotspots not just before host")
for d in (a, h1, h2):
    d.pop("host")
hs = h1.pop("hotspots")
expect(h2.pop("hotspots") == hs, "hotspots differ between two runs")
expect(h1 == a, "--hotspots changed the other numbers")
w = hs["window"]
expect(w["first_frame"] == 31 and w["last_frame"] == 120
       and w["frames"] == 90, "hotspots.window is not the measured frames")
expect(hs["top_n"] == 4, "hotspots.top_n")
procs = hs["processors"]
expect(sorted(procs) == ["dsp", "gpu", "m68k"], "hotspots.processors keys")
for name, p in procs.items():
    for key in ("instructions", "stall_ticks", "distinct_pcs", "untracked",
                "untracked_stall_ticks", "regions", "top", "top_stalls"):
        expect(key in p, "hotspots.%s.%s missing" % (name, key))
    expect(len(p["top"]) <= 4, "hotspots.%s.top longer than 4" % name)
    expect(sum(p["regions"].values()) + p["untracked"] == p["instructions"],
           "hotspots.%s regions do not add up" % name)
    counts = [e["count"] for e in p["top"]]
    expect(counts == sorted(counts, reverse=True),
           "hotspots.%s.top not in order" % name)
    for e in p["top"]:
        expect(int(e["pc"], 16) == e["addr"], "pc and addr disagree")
gpu = procs["gpu"]
expect(gpu["instructions"] > 0 and gpu["top"]
       and gpu["top"][0]["region"] == "GPU RAM",
       "yarc's GPU hot spot is not in GPU RAM")
expect(procs["m68k"]["instructions"] > 0, "no 68K instructions counted")
print("vjbench_test: hotspots ok, GPU top %s %.1f%%"
      % (gpu["top"][0]["pc"], gpu["top"][0]["pct"]))
PY

# (f) A report left at VJ_HOTSPOT_PROFILE by an earlier run survives a run
# that fails (here: no core) byte for byte, and no temp file is left
# beside it.
mkdir "$WORK/hs"
printf '{"earlier":true}\n' > "$WORK/hs/report.json"
cp "$WORK/hs/report.json" "$WORK/hs-earlier.json"
if VJ_HOTSPOT_PROFILE="$WORK/hs/report.json" "$BENCH" "$WORK/no-such-core.so" \
        "$ROM" --frames 5 > "$WORK/hsf.json" 2> "$WORK/hsf.err"; then
    echo "FAIL: vjbench exited 0 without a core (VJ_HOTSPOT_PROFILE)" >&2
    exit 1
fi
if ! cmp -s "$WORK/hs/report.json" "$WORK/hs-earlier.json"; then
    echo "FAIL: a failed run removed or changed the earlier hot-spot report" >&2
    exit 1
fi
if [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: temp files left beside VJ_HOTSPOT_PROFILE: $(ls -A "$WORK/hs")" >&2
    exit 1
fi
# A run that succeeds replaces it with this run's report, which is the
# same report as "hotspots", and leaves no temp file beside it.
VJ_HOTSPOT_PROFILE="$WORK/hs/report.json" "$BENCH" "$CORE" "$ROM" \
    "${ARGS[@]}" > "$WORK/hss.json" 2> "$WORK/hss.err" || {
    echo "FAIL: vjbench with VJ_HOTSPOT_PROFILE set exited non-zero" >&2
    cat "$WORK/hss.err" >&2
    exit 1
}
if [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: temp files left beside VJ_HOTSPOT_PROFILE: $(ls -A "$WORK/hs")" >&2
    exit 1
fi
python3 - "$WORK/hss.json" "$WORK/hs/report.json" <<'PY'
import json
import sys

bench = json.load(open(sys.argv[1]))
report = json.load(open(sys.argv[2]))
if "earlier" in report:
    sys.exit("FAIL: VJ_HOTSPOT_PROFILE still holds the earlier report")
if bench.get("hotspots") != report:
    sys.exit("FAIL: VJ_HOTSPOT_PROFILE file and \"hotspots\" disagree")
PY

# (f2) A VJ_HOTSPOT_PROFILE that is the ROM, or a BIOS image in
# --system-dir, is refused (exit 2) and the file is left as it was.
mkdir -p "$WORK/hsin/sys"
cp "$ROM" "$WORK/hsin/rom.j64"
printf 'bios' > "$WORK/hsin/sys/jagboot.rom"
for hsin in rom bios; do
    case $hsin in
        # HSX may be empty: bash 3.2 (macOS) calls "${HSX[@]}" unbound
        # under set -u, which ended this script here on macOS CI.
        rom)  HSP="$WORK/hsin/rom.j64"; HSX=() ;;
        bios) HSP="$WORK/hsin/sys/jagboot.rom"
              HSX=(--system-dir "$WORK/hsin/sys") ;;
    esac
    cp "$HSP" "$WORK/hsin/before"
    rc=0
    VJ_HOTSPOT_PROFILE="$HSP" "$BENCH" "$CORE" "$WORK/hsin/rom.j64" \
        "${ARGS[@]}" ${HSX[@]+"${HSX[@]}"} > "$WORK/hsin.json" 2> "$WORK/hsin.err" \
        || rc=$?
    if [ "$rc" -ne 2 ] || ! cmp -s "$HSP" "$WORK/hsin/before" \
            || ! grep -q "is an input or another output" "$WORK/hsin.err"; then
        echo "FAIL: VJ_HOTSPOT_PROFILE naming the $hsin was not refused (rc=$rc)" >&2
        cat "$WORK/hsin.err" >&2
        exit 1
    fi
done

# (g) The earlier report survives a run that measured fine but whose --out
# cannot be written: the report is installed only after the output.
printf '{"earlier":true}\n' > "$WORK/hs/report.json"
if VJ_HOTSPOT_PROFILE="$WORK/hs/report.json" "$BENCH" "$CORE" "$ROM" \
        "${ARGS[@]}" --out "$WORK/no-such-dir/out.json" \
        > "$WORK/hsg.json" 2> "$WORK/hsg.err"; then
    echo "FAIL: vjbench exited 0 with an unwritable --out" >&2
    exit 1
fi
if ! cmp -s "$WORK/hs/report.json" "$WORK/hs-earlier.json"; then
    echo "FAIL: a run whose --out failed replaced the earlier hot-spot report" >&2
    exit 1
fi
if [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: temp files left beside VJ_HOTSPOT_PROFILE: $(ls -A "$WORK/hs")" >&2
    exit 1
fi
# (h) Without --out, a run whose report cannot be installed prints no
# result on stdout, exits non-zero, and leaves the earlier report as it was
# with no temp files beside it.  VJBENCH_TEST_FAIL_PUBLISH makes that last
# step fail on purpose.
if VJBENCH_TEST_FAIL_PUBLISH=1 VJ_HOTSPOT_PROFILE="$WORK/hs/report.json" \
        "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" \
        > "$WORK/hsh.json" 2> "$WORK/hsh.err"; then
    echo "FAIL: vjbench exited 0 when the hot-spot report could not be installed" >&2
    exit 1
fi
if [ -s "$WORK/hsh.json" ]; then
    echo "FAIL: a run that failed to install its report still printed a result" >&2
    exit 1
fi
if ! cmp -s "$WORK/hs/report.json" "$WORK/hs-earlier.json"; then
    echo "FAIL: a failed install removed or changed the earlier hot-spot report" >&2
    exit 1
fi
if [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: temp files left beside VJ_HOTSPOT_PROFILE: $(ls -A "$WORK/hs")" >&2
    exit 1
fi
# With --out, the same failed install also leaves an earlier --out file as
# it was, with no temp files beside it.
mkdir "$WORK/outh"
printf '{"earlier_out":true}\n' > "$WORK/outh/out.json"
cp "$WORK/outh/out.json" "$WORK/outh-earlier.json"
if VJBENCH_TEST_FAIL_PUBLISH=1 VJ_HOTSPOT_PROFILE="$WORK/hs/report.json" \
        "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/outh/out.json" \
        > "$WORK/hsh2.json" 2> "$WORK/hsh2.err"; then
    echo "FAIL: vjbench --out exited 0 when the hot-spot report could not be installed" >&2
    exit 1
fi
if ! cmp -s "$WORK/outh/out.json" "$WORK/outh-earlier.json"; then
    echo "FAIL: a failed install removed or changed the earlier --out file" >&2
    exit 1
fi
if [ "$(ls -A "$WORK/outh")" != "out.json" ]; then
    echo "FAIL: temp files left beside --out: $(ls -A "$WORK/outh")" >&2
    exit 1
fi
if ! cmp -s "$WORK/hs/report.json" "$WORK/hs-earlier.json" \
        || [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: a failed install with --out changed the hot-spot report" >&2
    exit 1
fi
# (i) A VJ_HOTSPOT_PROFILE path too long to use is a usage error, not a
# run without the report.
LONG="$WORK/$(printf 'x%.0s' $(seq 1 1100))"
rc=0
VJ_HOTSPOT_PROFILE="$LONG" "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" \
    > "$WORK/hsi.json" 2> "$WORK/hsi.err" || rc=$?
if [ "$rc" -ne 2 ] || [ -s "$WORK/hsi.json" ]; then
    echo "FAIL: an overlong VJ_HOTSPOT_PROFILE: exit $rc, want 2 and no output" >&2
    exit 1
fi
# A directory as VJ_HOTSPOT_PROFILE is a usage error, and the directory
# (empty, which remove() would delete) is still there afterwards.
mkdir "$WORK/hsdir"
rc=0
VJ_HOTSPOT_PROFILE="$WORK/hsdir" "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" \
    > "$WORK/hsd.json" 2> "$WORK/hsd.err" || rc=$?
if [ "$rc" -ne 2 ] || [ ! -d "$WORK/hsdir" ] || [ -n "$(ls -A "$WORK/hsdir")" ]; then
    echo "FAIL: VJ_HOTSPOT_PROFILE as a directory: exit $rc, or the directory changed" >&2
    exit 1
fi
if [ "$(ls -A "$WORK" | grep -c '^hsdir')" -ne 1 ]; then
    echo "FAIL: temp files left beside a directory VJ_HOTSPOT_PROFILE" >&2
    exit 1
fi
# --out and VJ_HOTSPOT_PROFILE naming one file, spelled the same or not,
# is a usage error that leaves the earlier report alone.
for OUT in "$WORK/hs/report.json" "$WORK/hs/./report.json" \
           "$WORK/hs/new.json"; do
    HSP="$WORK/hs/report.json"
    [ "$OUT" = "$WORK/hs/new.json" ] && HSP="$WORK/hs/../hs/new.json"
    rc=0
    VJ_HOTSPOT_PROFILE="$HSP" "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" \
        --out "$OUT" > "$WORK/hso.json" 2> "$WORK/hso.err" || rc=$?
    if [ "$rc" -ne 2 ]; then
        echo "FAIL: --out '$OUT' with VJ_HOTSPOT_PROFILE '$HSP': exit $rc, want 2" >&2
        exit 1
    fi
done
if ! cmp -s "$WORK/hs/report.json" "$WORK/hs-earlier.json" \
        || [ "$(ls -A "$WORK/hs")" != "report.json" ]; then
    echo "FAIL: a refused shared --out path changed the hot-spot report" >&2
    exit 1
fi

# (p) the instruction trace: default window = first measured frame.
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

# A trace path that is a BIOS image in --system-dir is refused (exit 2)
# and the image is left as it was.
mkdir -p "$WORK/itsys"
printf 'bios' > "$WORK/itsys/jagboot.rom"
rc=0
"$BENCH" "$CORE" "$ROM" --frames 3 --system-dir "$WORK/itsys" \
    --instr-trace "$WORK/itsys/jagboot.rom" > "$WORK/itsys.json" \
    2> "$WORK/itsys.err" || rc=$?
if [ "$rc" -ne 2 ] || [ "$(cat "$WORK/itsys/jagboot.rom")" != bios ] \
        || ! grep -q "or a BIOS image" "$WORK/itsys.err"; then
    echo "FAIL: an --instr-trace naming a BIOS image was not refused (rc=$rc)" >&2
    cat "$WORK/itsys.err" >&2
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

# A VJ_ADVISOR that is --out, the bus profile or the ROM is refused
# (exit 2) and the file is left as it was.
mkdir -p "$WORK/advin"
cp "$ROM" "$WORK/advin/rom.j64"
printf 'keep' > "$WORK/advin/out.json"
printf 'keep' > "$WORK/advin/prof.json"
for advin in out prof rom; do
    case $advin in
        out)  ADP="$WORK/advin/out.json" ;;
        prof) ADP="$WORK/advin/prof.json" ;;
        rom)  ADP="$WORK/advin/rom.j64" ;;
    esac
    cp "$ADP" "$WORK/advin/before"
    rc=0
    VJ_ADVISOR="$ADP" VJ_BUS_PROFILE="$WORK/advin/prof.json" \
        "$BENCH" "$CORE" "$WORK/advin/rom.j64" --frames 5 \
        --out "$WORK/advin/out.json" > "$WORK/advin.json" \
        2> "$WORK/advin.err" || rc=$?
    if [ "$rc" -ne 2 ] || ! cmp -s "$ADP" "$WORK/advin/before" \
            || ! grep -q "VJ_ADVISOR .* is an input or another output" \
                "$WORK/advin.err"; then
        echo "FAIL: VJ_ADVISOR naming the $advin file was not refused (rc=$rc)" >&2
        cat "$WORK/advin.err" >&2
        exit 1
    fi
    if ls -A "$WORK/advin" | grep -q '\.vjbench-'; then
        echo "FAIL: temp files left after a refused VJ_ADVISOR ($advin)" >&2
        exit 1
    fi
done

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

# A failed setenv() for a timeline variable must stop the run before the
# core loads: otherwise the core reads what the caller's environment held
# (here a stale CSV path, which it would write).  Linux only, and not
# under ASan, whose runtime must come first in LD_PRELOAD.  It needs a
# compiler for the shim; a prebuilt vjbench without one skips only this.
SHIM_CC="${CC:-cc}"
if [ "$(uname -s)" = Linux ] && ! command -v "${SHIM_CC%% *}" >/dev/null 2>&1; then
    echo "vjbench_test: no compiler (${SHIM_CC%% *}), setenv failure test skipped"
elif [ "$(uname -s)" = Linux ] && ! ldd "$BENCH" 2>/dev/null | grep -qE 'libasan|libclang_rt\.asan'; then
    cat > "$WORK/nosetenv.c" <<'SHIM'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
int setenv(const char *name, const char *value, int overwrite)
{
    int (*real)(const char *, const char *, int);
    if (strncmp(name, "VJ_BUS_TIMELINE_", 16) == 0)
    {
        errno = ENOMEM;
        return -1;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "setenv");
    return real(name, value, overwrite);
}
SHIM
    ${CC:-cc} -shared -fPIC -o "$WORK/nosetenv.so" "$WORK/nosetenv.c" -ldl
    if VJ_BUS_TIMELINE_FRAME=5 VJ_BUS_TIMELINE_CSV="$WORK/stale.csv" \
       LD_PRELOAD="$WORK/nosetenv.so" \
       "$BENCH" "$CORE" "$ROM" --frames 10 --timeline-frame 5 \
       --timeline-csv "$WORK/se.csv" > "$WORK/se.json" 2> "$WORK/se.err"; then
        echo "FAIL: vjbench ran with its timeline environment unset" >&2
        exit 1
    fi
    if [ -e "$WORK/stale.csv" ] || [ -e "$WORK/se.csv" ] \
       || [ -s "$WORK/se.json" ] \
       || ! grep -q "cannot set the bus timeline environment" "$WORK/se.err"; then
        echo "FAIL: a failed setenv did not stop vjbench before the run" >&2
        cat "$WORK/se.err" >&2
        exit 1
    fi
fi

# (r) --out that is not a regular file is written through, not replaced by
# a renamed temp file (which fails in a directory like /dev, and as root
# replaces the device node or symlink).
printf 'old' > "$WORK/l-target.json"
ln -s l-target.json "$WORK/l-link.json"
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-link.json" \
    > "$WORK/l-link.stdout" 2> "$WORK/l-link.err" || {
    echo "FAIL: vjbench --out through a symlink exited non-zero" >&2
    cat "$WORK/l-link.err" >&2
    exit 1
}
if [ ! -L "$WORK/l-link.json" ] \
        || ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
             "$WORK/l-target.json"; then
    echo "FAIL: --out replaced a symlink instead of writing its target" >&2
    exit 1
fi
ln -s /dev/stdout "$WORK/l-stdout"
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-stdout" \
    > "$WORK/l-stdout.json" 2> "$WORK/l-stdout.err" || {
    echo "FAIL: vjbench --out to a /dev/stdout link exited non-zero" >&2
    cat "$WORK/l-stdout.err" >&2
    exit 1
}
if [ ! -L "$WORK/l-stdout" ] \
        || ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
             "$WORK/l-stdout.json"; then
    echo "FAIL: --out to a /dev/stdout link did not reach stdout" >&2
    exit 1
fi
# --out /dev/fd/1 by name reaches stdout's file the same way.  On macOS,
# stat() of /dev/fd/1 describes the descriptor node, not the file it
# reaches, so the check before the last write compared the wrong file and
# refused every --out to stdout (#1338).
if [ -e /dev/fd/1 ]; then
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out /dev/fd/1 \
        > "$WORK/fd1.json" 2> "$WORK/fd1.err" || {
        echo "FAIL: vjbench --out /dev/fd/1 exited non-zero" >&2
        cat "$WORK/fd1.err" >&2
        exit 1
    }
    if ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
             "$WORK/fd1.json" \
            || ls "$WORK"/fd1.json.vjbench-* > /dev/null 2>&1; then
        echo "FAIL: --out /dev/fd/1 did not reach stdout" >&2
        exit 1
    fi
    # A descriptor open on the ROM, given as --out /dev/fd/3 or through a
    # link to it, is refused with the ROM left whole: the checks follow
    # the descriptor to its file, also where (macOS) /dev/fd/3 is a node
    # of its own (Qodo on #1342).
    cp "$ROM" "$WORK/fd-rom.j64"
    ln -s /dev/fd/3 "$WORK/l-fd3"
    ln -s /dev/fd "$WORK/fd-dir"
    for fd_out in /dev/fd/3 "$WORK/l-fd3" "$WORK/fd-dir/3"; do
        # On Darwin the duplicate shares fd 3's offset. The staged JSON
        # must replace the prefix from byte zero, with no leading NULs.
        {
            printf 'prefix' >&3
            "$BENCH" "$CORE" "$ROM" --warmup 5 --frames 10 --out "$fd_out"
        } 3> "$WORK/fd-offset.json" 2> "$WORK/fd-offset.err" || {
            echo "FAIL: --out $fd_out with a nonzero offset" >&2
            cat "$WORK/fd-offset.err" >&2
            exit 1
        }
        python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
            "$WORK/fd-offset.json" || exit 1
        rc=0
        "$BENCH" "$CORE" "$WORK/fd-rom.j64" --warmup 5 --frames 10 \
            --out "$fd_out" 3>> "$WORK/fd-rom.j64" \
            > /dev/null 2> "$WORK/fd-rom.err" || rc=$?
        if [ "$rc" -ne 2 ] || ! cmp -s "$ROM" "$WORK/fd-rom.j64"; then
            echo "FAIL: --out $fd_out open on the ROM was not refused (rc=$rc)" >&2
            cat "$WORK/fd-rom.err" >&2
            exit 1
        fi
    done
fi
# A linked directory leading into /proc: --out <dir>/1 is stdout's file,
# written through the descriptor, not replaced by a rename (Qodo on
# #1337).  Linux only: /proc/self/fd.
if [ -d /proc/self/fd ]; then
    ln -s /proc/self/fd "$WORK/l-fddir"
    : > "$WORK/l-fd.json"
    ino0=$(ls -i "$WORK/l-fd.json" | awk '{print $1}')
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-fddir/1" \
        > "$WORK/l-fd.json" 2> "$WORK/l-fd.err" || {
        echo "FAIL: vjbench --out through a link to /proc/self/fd exited non-zero" >&2
        cat "$WORK/l-fd.err" >&2
        exit 1
    }
    ino1=$(ls -i "$WORK/l-fd.json" | awk '{print $1}')
    if [ "$ino0" != "$ino1" ] \
            || ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
                 "$WORK/l-fd.json"; then
        echo "FAIL: --out through a link to /proc/self/fd replaced stdout's file" >&2
        exit 1
    fi
fi
mkfifo "$WORK/l-fifo"
# The reader gives up after 120 s, so a run that never opens the FIFO
# cannot hang the suite.  A watchdog rather than timeout(1), which macOS
# does not ship (Qodo on #1337).
cat "$WORK/l-fifo" > "$WORK/l-fifo.json" &
reader=$!
( sleep 120; kill "$reader" 2>/dev/null ) &
watchdog=$!
rc=0
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-fifo" \
    > "$WORK/l-fifo.stdout" 2> "$WORK/l-fifo.err" || rc=$?
if [ "$rc" -ne 0 ] || [ ! -p "$WORK/l-fifo" ]; then
    kill "$reader" "$watchdog" 2>/dev/null || true
    echo "FAIL: --out to a FIFO: exit $rc, or the FIFO was replaced" >&2
    cat "$WORK/l-fifo.err" >&2
    exit 1
fi
wait "$reader" || true
kill "$watchdog" 2>/dev/null || true
wait "$watchdog" 2>/dev/null || true
if ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
        "$WORK/l-fifo.json"; then
    echo "FAIL: the FIFO's reader did not get the JSON" >&2
    exit 1
fi
# A run that fails after the JSON is made leaves what a non-regular --out
# points to as it was, and sends nothing to a /dev/stdout link.
printf 'old' > "$WORK/l-target.json"
if VJBENCH_TEST_FAIL_PUBLISH=1 VJ_HOTSPOT_PROFILE="$WORK/l-hs.json" \
        "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-link.json" \
        > /dev/null 2> "$WORK/l-fail.err"; then
    echo "FAIL: vjbench exited 0 when its report could not be installed" >&2
    exit 1
fi
if [ "$(cat "$WORK/l-target.json")" != old ]; then
    echo "FAIL: a failed run wrote through an --out symlink" >&2
    exit 1
fi
if VJBENCH_TEST_FAIL_PUBLISH=1 VJ_HOTSPOT_PROFILE="$WORK/l-hs.json" \
        "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-stdout" \
        > "$WORK/l-fail.json" 2> "$WORK/l-fail.err"; then
    echo "FAIL: vjbench exited 0 when its report could not be installed" >&2
    exit 1
fi
if [ -s "$WORK/l-fail.json" ]; then
    echo "FAIL: a failed run printed a result through a /dev/stdout link" >&2
    exit 1
fi
# An --out link to an input, or to the hot-spot report that does not exist
# yet, is a usage error and writes nothing there.
cp "$ROM" "$WORK/l-rom.j64"
cp "$ROM" "$WORK/l-rom-orig.j64"
# Opening /dev/stdout duplicates fd 1 on Darwin. Use append redirection
# so the shell itself does not truncate the disposable input.
if [ "$(uname -s)" = Darwin ]; then
    rc=0
    "$BENCH" "$CORE" "$WORK/l-rom.j64" "${ARGS[@]}" --out "$WORK/l-stdout" \
        >> "$WORK/l-rom.j64" 2> "$WORK/l-fd-rom.err" || rc=$?
    if [ "$rc" -ne 2 ] || ! cmp -s "$WORK/l-rom.j64" "$WORK/l-rom-orig.j64"; then
        echo "FAIL: --out through stdout did not protect the input ROM" >&2
        cat "$WORK/l-fd-rom.err" >&2
        exit 1
    fi
fi
ln -s l-rom.j64 "$WORK/l-rom-link.json"
rc=0
"$BENCH" "$CORE" "$WORK/l-rom.j64" "${ARGS[@]}" --out "$WORK/l-rom-link.json" \
    > /dev/null 2> "$WORK/l-rom.err" || rc=$?
if [ "$rc" -ne 2 ] || ! cmp -s "$WORK/l-rom.j64" "$WORK/l-rom-orig.j64"; then
    echo "FAIL: --out linking to the ROM was not refused (rc=$rc)" >&2
    cat "$WORK/l-rom.err" >&2
    exit 1
fi
ln -s l-hs-new.json "$WORK/l-hs-link.json"
rc=0
VJ_HOTSPOT_PROFILE="$WORK/l-hs-new.json" \
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-hs-link.json" \
    > /dev/null 2> "$WORK/l-hs.err" || rc=$?
if [ "$rc" -ne 2 ] || [ -e "$WORK/l-hs-new.json" ]; then
    echo "FAIL: --out linking to the hot-spot report was not refused (rc=$rc)" >&2
    cat "$WORK/l-hs.err" >&2
    exit 1
fi
# A dangling --out link to the instruction trace or a timeline file, which
# the run makes after the checks, is refused too and writes neither.
for out_case in itrace tlcsv tljson; do
    rm -f "$WORK/l-$out_case.out" "$WORK/l-$out_case.json"
    ln -s "l-$out_case.out" "$WORK/l-$out_case.json"
    case $out_case in
        itrace) extra=(--instr-trace "$WORK/l-$out_case.out") ;;
        tlcsv) extra=(--timeline-frame 5 --timeline-csv "$WORK/l-$out_case.out") ;;
        tljson) extra=(--timeline-frame 5 --timeline-json "$WORK/l-$out_case.out") ;;
    esac
    rc=0
    "$BENCH" "$CORE" "$ROM" --warmup 5 --frames 10 "${extra[@]}" \
        --out "$WORK/l-$out_case.json" > /dev/null 2> "$WORK/l-$out_case.err" \
        || rc=$?
    if [ "$rc" -ne 2 ] || [ -e "$WORK/l-$out_case.out" ]; then
        echo "FAIL: --out linking to the $out_case output was not refused (rc=$rc)" >&2
        cat "$WORK/l-$out_case.err" >&2
        exit 1
    fi
done
# A chain of more links than are followed is refused, not checked by the
# link it stops at: here its end is the hot-spot report, made later.
prev="l-hs-deep.json"
for i in 1 2 3 4 5 6 7 8 9 10; do
    ln -s "$prev" "$WORK/l-chain$i"
    prev="l-chain$i"
done
rc=0
VJ_HOTSPOT_PROFILE="$WORK/l-hs-deep.json" \
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-chain10" \
    > /dev/null 2> "$WORK/l-chain.err" || rc=$?
if [ "$rc" -ne 2 ] || [ -e "$WORK/l-hs-deep.json" ] \
        || ! grep -q "cannot be worked out" "$WORK/l-chain.err"; then
    echo "FAIL: an --out chain of 10 links was not refused (rc=$rc)" >&2
    cat "$WORK/l-chain.err" >&2
    exit 1
fi
# A link to a regular file is replaced through a temp file beside the file
# it reaches, so a failed last write leaves that file whole.
printf 'old' > "$WORK/l-target.json"
if VJBENCH_TEST_FAIL_PUBLISH=out \
        "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$WORK/l-link.json" \
        > /dev/null 2> "$WORK/l-outfail.err"; then
    echo "FAIL: vjbench exited 0 when its JSON could not be written" >&2
    exit 1
fi
if [ ! -L "$WORK/l-link.json" ] || [ "$(cat "$WORK/l-target.json")" != old ]; then
    echo "FAIL: a failed last write through an --out link changed its target" >&2
    exit 1
fi
if ls -A "$WORK" | grep -q '\.vjbench-'; then
    echo "FAIL: temp files left beside a non-regular --out" >&2
    exit 1
fi

# (s) outputs that would replace a timeline file, or a bus trace the
# caller set through VJ_BUS_TRACE (which the core writes without
# --bus-trace), are refused before anything is written.
S="$WORK/s"
mkdir -p "$S"
s_refused() {   # name, file that must keep "keep", then the command
    local name="$1" keep="$2" rc=0
    shift 2
    "$@" > "$S/out.json" 2> "$S/err" || rc=$?
    if [ "$rc" -ne 2 ] || [ "$(cat "$keep")" != keep ]; then
        echo "FAIL: $name was not refused, or changed a file (rc=$rc)" >&2
        cat "$S/err" >&2
        exit 1
    fi
}
for TL in csv json; do
    printf 'keep' > "$S/t.$TL"
    s_refused "VJ_HOTSPOT_PROFILE naming the timeline $TL" "$S/t.$TL" \
        env VJ_HOTSPOT_PROFILE="$S/t.$TL" "$BENCH" "$CORE" "$ROM" \
        --frames 10 --timeline-frame 5 "--timeline-$TL" "$S/t.$TL"
    s_refused "VJ_ADVISOR naming the timeline $TL" "$S/t.$TL" \
        env VJ_ADVISOR="$S/./t.$TL" "$BENCH" "$CORE" "$ROM" \
        --frames 10 --timeline-frame 5 "--timeline-$TL" "$S/t.$TL"
    s_refused "--instr-trace naming the timeline $TL" "$S/t.$TL" \
        "$BENCH" "$CORE" "$ROM" --frames 10 --timeline-frame 5 \
        "--timeline-$TL" "$S/t.$TL" --instr-trace "$S/t.$TL"
    printf 'keep' > "$S/u.$TL.part"
    s_refused "--instr-trace whose .part is the timeline $TL" "$S/u.$TL.part" \
        "$BENCH" "$CORE" "$ROM" --frames 10 --timeline-frame 5 \
        "--timeline-$TL" "$S/u.$TL.part" --instr-trace "$S/u.$TL"
done
printf 'keep' > "$S/trace.txt"
ln -sf trace.txt "$S/out-link.json"
s_refused "--out linked to VJ_BUS_TRACE" "$S/trace.txt" \
    env VJ_BUS_TRACE="$S/trace.txt" VJ_BUS_TRACE_SPEC=10 \
    "$BENCH" "$CORE" "$ROM" --frames 3 --out "$S/out-link.json"
s_refused "--out naming VJ_BUS_TRACE" "$S/trace.txt" \
    env VJ_BUS_TRACE="$S/trace.txt" VJ_BUS_TRACE_SPEC=10 \
    "$BENCH" "$CORE" "$ROM" --frames 3 --out "$S/./trace.txt"
s_refused "VJ_HOTSPOT_PROFILE naming VJ_BUS_TRACE" "$S/trace.txt" \
    env VJ_BUS_TRACE="$S/trace.txt" VJ_BUS_TRACE_SPEC=10 \
    VJ_HOTSPOT_PROFILE="$S/trace.txt" "$BENCH" "$CORE" "$ROM" --frames 3
s_refused "a timeline naming VJ_BUS_TRACE" "$S/trace.txt" \
    env VJ_BUS_TRACE="$S/trace.txt" VJ_BUS_TRACE_SPEC=10 \
    "$BENCH" "$CORE" "$ROM" --frames 10 --timeline-frame 5 \
    --timeline-csv "$S/trace.txt"
if [ ! -L "$S/out-link.json" ]; then
    echo "FAIL: a refused run replaced the --out link" >&2
    exit 1
fi

# (t) --out through a link: one to a directory fails before any report
# is published (Codex on #1337); a dangling one makes its file through a
# rename beside it; one to a regular file under /dev/shm is staged like
# any other, so a failed last write leaves it whole (Qodo on #1337).
T="$WORK/t"
mkdir -p "$T/d"
printf 'keep' > "$T/hs.json"
ln -s d "$T/out-dir.json"
rc=0
VJ_HOTSPOT_PROFILE="$T/hs.json" \
    "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$T/out-dir.json" \
    > /dev/null 2> "$T/dir.err" || rc=$?
if [ "$rc" -eq 0 ] || [ "$(cat "$T/hs.json")" != keep ] \
        || [ ! -L "$T/out-dir.json" ] || [ -n "$(ls -A "$T/d")" ]; then
    echo "FAIL: an --out link to a directory changed a report (rc=$rc)" >&2
    cat "$T/dir.err" >&2
    exit 1
fi
ln -s new.json "$T/out-new.json"
"$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$T/out-new.json" \
    > /dev/null 2> "$T/new.err" || {
    echo "FAIL: vjbench --out through a dangling link exited non-zero" >&2
    cat "$T/new.err" >&2
    exit 1
}
if [ ! -L "$T/out-new.json" ] \
        || ! python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
             "$T/new.json"; then
    echo "FAIL: a dangling --out link was replaced, or its file not made" >&2
    exit 1
fi
if [ -d /dev/shm ] && SHM=$(mktemp -d /dev/shm/vjbench-test.XXXXXX); then
    printf 'old' > "$SHM/target.json"
    ln -s "$SHM/target.json" "$T/out-shm.json"
    if VJBENCH_TEST_FAIL_PUBLISH=out \
            "$BENCH" "$CORE" "$ROM" "${ARGS[@]}" --out "$T/out-shm.json" \
            > /dev/null 2> "$T/shm.err"; then
        echo "FAIL: vjbench exited 0 when its JSON could not be written" >&2
        rm -rf "$SHM"
        exit 1
    fi
    if [ "$(cat "$SHM/target.json")" != old ] \
            || [ "$(ls -A "$SHM")" != target.json ]; then
        echo "FAIL: a failed write through a /dev/shm link cut its file" >&2
        rm -rf "$SHM"
        exit 1
    fi
    rm -rf "$SHM"
fi

echo "vjbench_test: PASS"
