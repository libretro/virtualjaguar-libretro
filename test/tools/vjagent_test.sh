#!/usr/bin/env bash
#
# test/tools/vjagent_test.sh -- protocol and determinism test for
# test/tools/vjagent, the JSON-lines agent session (docs/agent-session.md).
#
# Uses only the in-tree test/roms/yarc.j64, so it never skips.  Checks:
#   (a) every reply is exactly one JSON object on one line, with "ok" and
#       "cmd", and nothing but protocol lines reaches stdout;
#   (b) each command's documented keys, on a live session: break/continue
#       stops at a GPU breakpoint, step/until/watch stop where they should,
#       regs/dis/mem/hw/advise/shot/pad answer, errors are {"ok":false};
#   (c) the poke policy: RAM writes land, cartridge ROM is read-only and a
#       TOM register needs --poke-regs;
#   (d) shot writes a PNG that decodes (CRC, zlib, size) and a PPM;
#   (e) DETERMINISM: the bus profile (per-frame JSONL) of a session that
#       stops at breakpoints, single-steps, watches and inspects is
#       byte-identical to vjbench's for the same frame count, and so is a
#       `pad` session to vjbench --press, and a session that reads the
#       blitter's registers mid-blit with the non-measured DRAM timing and
#       Blitter Timing on.
#
# Works with a plain `make` core and with a TEST_EXPORTS=1 core.
#
# Usage: test/tools/vjagent_test.sh [core.so|.dylib]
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
    echo "vjagent_test: core not found at '$CORE' -- build with 'make' first" >&2
    exit 1
fi

ROM="test/roms/yarc.j64"
if [ ! -f "$ROM" ]; then
    echo "vjagent_test: ROM not found at '$ROM'" >&2
    exit 1
fi

export VJ_EXPECT_BUILD="${VJ_EXPECT_BUILD:-$("$ROOT/scripts/build-id.sh")}"

for TOOL in vjagent vjbench; do
    if [ ! -x "test/tools/$TOOL" ]; then
        echo "vjagent_test: building test/tools/$TOOL"
        make --no-print-directory "test/tools/$TOOL" >/dev/null
    fi
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vjagent_test.XXXXXX")"
cleanup() { command rm -rf "$WORK"; }
trap cleanup EXIT

# Reference bus profiles from vjbench: plain, and with scripted input.
VJ_BUS_PROFILE="$WORK/bench.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }
VJ_BUS_PROFILE="$WORK/bench_press.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 --press 40:b:5 > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench --press exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }
# A hold issued while halted inside a frame covers the frames that start
# after it, exactly FRAMES of them: 41-45 for `pad 0 b 5` halted in frame 40
# (and not 40-45, which is what --press 41:b:6 would look like at its end).
VJ_BUS_PROFILE="$WORK/bench_press41.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 --press 41:b:5 > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench --press 41 exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }
VJ_BUS_PROFILE="$WORK/bench_press41x6.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 --press 41:b:6 > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench --press 41:b:6 exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }

# A raw retropad id (two digits: 10 = L2), which the harness takes too.
VJ_BUS_PROFILE="$WORK/bench_raw.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 --press 40:10:5 > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench --press 40:10:5 exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }

VJ_BUS_PROFILE="$WORK/bench_blit.jsonl" test/tools/vjbench "$CORE" "$ROM" \
    --warmup 0 --frames 120 --option virtualjaguar_dram_timing=enabled \
    --option virtualjaguar_blitter_timing=enabled > /dev/null 2> "$WORK/bench.err" || {
    echo "FAIL: vjbench --option exited non-zero" >&2; cat "$WORK/bench.err" >&2; exit 1; }

python3 - "$CORE" "$ROM" "$WORK" <<'PY'
import json
import os
import struct
import subprocess
import sys
import zlib

core, rom, work = sys.argv[1:4]
AGENT = "test/tools/vjagent"


def fail(msg):
    sys.exit("FAIL: " + msg)


def expect(cond, what):
    if not cond:
        fail(what)


class Session:
    """One vjagent process: send a line, read exactly one JSON line."""

    def __init__(self, profile, *extra, env_extra=None):
        env = dict(os.environ, VJ_BUS_PROFILE=profile)
        env.update(env_extra or {})
        self.p = subprocess.Popen(
            [AGENT, core, rom] + list(extra), stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=open(profile + ".err", "w"),
            text=True, bufsize=1, env=env)
        self.ready = self.read("ready")
        expect(self.ready["ok"], "ready not ok: %r" % self.ready)

    def read(self, cmd):
        line = self.p.stdout.readline()
        if not line:
            fail("no reply to %r (vjagent exited %r)" % (cmd, self.p.poll()))
        expect(line.endswith("\n") and line.count("\n") == 1,
               "reply is not one line: %r" % line)
        try:
            d = json.loads(line)
        except ValueError:
            fail("reply to %r is not JSON: %r" % (cmd, line))
        expect(isinstance(d, dict) and isinstance(d.get("ok"), bool)
               and isinstance(d.get("cmd"), str),
               "reply lacks ok/cmd: %r" % d)
        return d

    def cmd(self, line, ok=True):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        d = self.read(line)
        if ok is not None and d["ok"] != ok:
            fail("%r: expected ok=%s, got %r" % (line, ok, d))
        if not d["ok"]:
            expect(isinstance(d.get("error"), str) and d["error"],
                   "error reply without a message: %r" % d)
        return d

    def close(self):
        d = self.cmd("quit")
        expect(d["cmd"] == "quit", "quit reply")
        rest = self.p.stdout.read()
        expect(rest == "", "output after quit: %r" % rest)
        expect(self.p.wait(timeout=60) == 0, "vjagent exit status")
        return d


HEX6 = lambda s: isinstance(s, str) and len(s) == 6 and int(s, 16) >= 0

# ---------------------------------------------------------------- (a)-(d)
s = Session(os.path.join(work, "proto.jsonl"))
r = s.ready
for k in ("core_version", "rom", "dram_timing", "budget", "poke", "frame",
          "halted", "target", "reason", "pc", "running", "fb_hash"):
    expect(k in r, "ready lacks %s" % k)
expect(r["frame"] == 0 and r["halted"] is False and r["fb_hash"] is None,
       "ready state %r" % r)
expect(r["dram_timing"] == "measured", "dram_timing default")
expect(all(HEX6(r["pc"][c]) for c in ("m68k", "gpu", "dsp")), "pc format")

h = s.cmd("help")
expect(isinstance(h.get("commands"), list) and len(h["commands"]) >= 20,
       "help lists commands")

d = s.cmd("run 60")
expect(d["stop"] == "frames" and d["frames_run"] == 60 and d["frame"] == 60,
       "run 60: %r" % d)
expect(isinstance(d["fb_hash"], str) and len(d["fb_hash"]) == 16, "fb_hash")

# Comments and blank lines produce no reply: the next reply is for state.
s.p.stdin.write("# a comment\n\n")
st = s.cmd("state")
expect(st["cmd"] == "state" and st["frame"] == 60, "state after comment")
for k in ("breakpoints", "watch", "pad"):
    expect(k in st, "state lacks %s" % k)

# GPU breakpoint on yarc's wait loop.
s.cmd("break gpu f03192")
d = s.cmd("break")
expect(d["breakpoints"] == [{"cpu": "gpu", "addr": "F03192"}], "break list")
d = s.cmd("continue")
expect(d["stop"] == "breakpoint" and d["halted"] and d["target"] == "gpu"
       and d["pc"]["gpu"] == "F03192", "continue to GPU breakpoint: %r" % d)

g = s.cmd("regs gpu")
expect(g["pc"] == "F03192" and len(g["r"]) == 32 and len(g["alt"]) == 32,
       "regs gpu %r" % g)
for k in ("flags", "ctrl", "bank", "running"):
    expect(k in g, "regs gpu lacks %s" % k)
d = s.cmd("dis gpu f03190 2")
expect(len(d["lines"]) == 2 and d["lines"][1]["addr"] == "F03192"
       and d["lines"][1]["text"].startswith("jr"), "dis gpu %r" % d)
expect(d["lines"][0]["bytes"] == "2ED6", "dis gpu bytes %r" % d["lines"][0])
d = s.cmd("step gpu 2")
expect(d["stop"] == "step" and d["steps"] == 2 and d["target"] == "gpu",
       "step gpu %r" % d)

s.cmd("break clear")
d = s.cmd("step m68k 3")
expect(d["stop"] == "step" and d["steps"] == 3 and d["target"] == "m68k",
       "step m68k %r" % d)
m = s.cmd("regs m68k")
expect(len(m["d"]) == 8 and len(m["a"]) == 8 and "ccr" in m, "regs m68k")
d = s.cmd("dis m68k %s 4" % m["pc"])
expect(len(d["lines"]) == 4 and all(l["text"] for l in d["lines"]),
       "dis m68k %r" % d)

d = s.cmd("mem 802000 16")
expect(len(d["hex"]) == 32 and d["addr"] == "802000", "mem %r" % d)

d = s.cmd("hw")
for k in ("tom", "gpu", "dsp", "blitter", "jerry"):
    expect(k in d, "hw lacks %s" % k)
d = s.cmd("advise")
for k in ("profile_frame", "frame_clks", "clks", "share_pct",
          "m68k_stalled_pct", "advice", "adviser"):
    expect(k in d, "advise lacks %s: %r" % (k, d))
expect(d["frame_clks"] > 0 and isinstance(d["advice"], list), "advise data")

# Watchpoint on the supervisor stack: the next interrupt pushes onto it.
s.cmd("watch 1400 64 w")
d = s.cmd("continue 10")
expect(d["stop"] == "watchpoint" and d["target"] == "m68k", "watch %r" % d)
d = s.cmd("watch clear")
expect(d["watch"] is None, "watch clear")

d = s.cmd("until m68k 802140")
expect(d["reached"] is True and d["pc"]["m68k"] == "802140", "until %r" % d)
d = s.cmd("until m68k 000004 2")
expect(d["cmd"] == "until", "until reply")
s.cmd("bogus", ok=False)

# (c) the poke policy.
d = s.cmd("write 4000 deadbeef")
d = s.cmd("mem 4000 4")
expect(d["hex"] == "DEADBEEF" or d["hex"] == "deadbeef", "write landed %r" % d)
d = s.cmd("write 802000 00", ok=False)
d = s.cmd("write f00028 0000", ok=False)
expect("poke" in d["error"].lower() or "regs" in d["error"].lower(),
       "policy error names the flag: %r" % d)
s.cmd("set m68k d0 1234")
expect(s.cmd("regs m68k")["d"][0] == "00001234", "set d0")

# Error replies keep the session alive.
for bad in ("regs z80", "mem zz 4", "mem 4000", "dis gpu f03000 100000",
            "break m68k 802001", "step", "run x", "watch 4000 4 x",
            "pad 3 a", "pad 0 turbo", "shot", "hw x", "advise x",
            "help x", "state x"):
    s.cmd(bad, ok=False)
# A malformed quit/exit is an error, not the end of the session.
for bad in ("quit unexpected", "exit now"):
    d = s.cmd(bad, ok=False)
    expect("usage" in d["error"], "malformed %s error %r" % (bad, d))
d = s.cmd("state")
expect(d["cmd"] == "state", "session alive after a malformed quit: %r" % d)

# (d) screenshots.
png = os.path.join(work, "f.png")
ppm = os.path.join(work, "f.ppm")
d = s.cmd("shot " + png)
w, hgt = d["width"], d["height"]
expect(w > 0 and hgt > 0, "shot size")
data = open(png, "rb").read()
expect(data[:8] == b"\x89PNG\r\n\x1a\n", "PNG signature")
pos, idat, ihdr = 8, b"", None
while pos < len(data):
    n, = struct.unpack(">I", data[pos:pos + 4])
    typ = data[pos + 4:pos + 8]
    body = data[pos + 8:pos + 8 + n]
    crc, = struct.unpack(">I", data[pos + 8 + n:pos + 12 + n])
    expect(zlib.crc32(typ + body) & 0xffffffff == crc, "PNG CRC %r" % typ)
    if typ == b"IHDR":
        ihdr = struct.unpack(">IIBBBBB", body)
    elif typ == b"IDAT":
        idat += body
    pos += 12 + n
expect(ihdr is not None and ihdr[:2] == (w, hgt) and ihdr[2:4] == (8, 2),
       "IHDR %r" % (ihdr,))
raw = zlib.decompress(idat)
expect(len(raw) == hgt * (1 + 3 * w), "PNG pixel data size")
d = s.cmd("shot " + ppm)
head = open(ppm, "rb").read(32)
expect(head.startswith(b"P6\n%d %d\n255\n" % (w, hgt)), "PPM header")

# A file name is bytes: one that is not UTF-8 still gets a JSON reply (the
# byte as U+FFFD), on success and in an error.  Sent raw, past the text layer.
def raw_cmd(raw):
    s.p.stdin.buffer.write(raw + b"\n")
    s.p.stdin.buffer.flush()
    return s.read(raw)
# Some file systems (APFS on macOS) refuse a name that is not UTF-8 with
# EILSEQ; there the error reply must still be JSON, with the byte as U+FFFD.
d = raw_cmd(b"shot " + os.fsencode(work) + b"/bad\xff\xc3(.ppm")
if d["ok"] is False and "Illegal byte sequence" in d.get("error", ""):
    expect("bad\ufffd\ufffd(" in d["error"],
           "shot error to a refused non-UTF-8 name: %r" % d)
else:
    expect(d["ok"] and d["file"] == work + "/bad\ufffd\ufffd(.ppm",
           "shot to a non-UTF-8 name: %r" % d)
    expect(os.path.exists(os.fsencode(work) + b"/bad\xff\xc3(.ppm"),
           "shot to a non-UTF-8 name wrote no file")
d = raw_cmd(b"shot " + os.fsencode(work) + b"/no\xffdir/x.ppm")
expect(d["ok"] is False and "no\ufffddir" in d["error"],
       "shot error with a non-UTF-8 name: %r" % d)
d = raw_cmd("shot ".encode() + os.fsencode(work) + "/\u00e9t\u00e9.ppm".encode("utf-8"))
expect(d["ok"] and d["file"] == work + "/\u00e9t\u00e9.ppm",
       "shot to a UTF-8 name: %r" % d)

d = s.cmd("pad 0 a+up 3")
expect(d["buttons"] == ["up", "a"] or sorted(d["buttons"]) == ["a", "up"],
       "pad buttons %r" % d)
s.cmd("pad 0 none")
s.close()

# poke-regs widens the policy.
s = Session(os.path.join(work, "regs.jsonl"), "--poke-regs")
expect(s.ready["poke"] == "regs", "--poke-regs echoed")
s.cmd("write f00028 0000")
s.close()

# ---------------------------------------------------------------- (e)
def profile(path):
    with open(path) as f:
        return f.read()

bench = profile(os.path.join(work, "bench.jsonl"))
bench_press = profile(os.path.join(work, "bench_press.jsonl"))

# A session that stops, steps, watches and inspects, then finishes the
# same 120 frames: the emulation must not have noticed.
prof = os.path.join(work, "busy.jsonl")
s = Session(prof)
s.cmd("run 30")
s.cmd("break gpu f03192")
s.cmd("break m68k 802140")
s.cmd("continue")
for c in ("regs gpu", "regs m68k", "dis gpu f03180 16", "dis m68k 802130 8",
          "mem 0 256", "mem f00000 64", "mem f02200 160", "mem f10000 64",
          "hw", "advise", "state", "shot " + os.path.join(work, "b.png")):
    s.cmd(c)
s.cmd("step gpu 4")
s.cmd("step m68k 5")
s.cmd("break clear")
s.cmd("watch 1400 64 rw")
s.cmd("continue 5")
s.cmd("watch clear")
s.cmd("until m68k 802140")
s.cmd("continue 3")
s.cmd("until dsp f1b000 1")
d = s.cmd("state")
left = 120 - d["frame"]
expect(0 < left < 120, "busy session frame %r" % d["frame"])
d = s.cmd("run %d" % left)
expect(d["frame"] == 120, "busy session ends at 120: %r" % d)
busy_hash = d["fb_hash"]
s.close()
if profile(prof) != bench:
    fail("the busy session's bus profile differs from vjbench's: the "
         "session perturbed emulation")

prof = os.path.join(work, "plain.jsonl")
s = Session(prof)
d = s.cmd("run 120")
expect(d["fb_hash"] == busy_hash, "fb_hash differs between a plain run and "
       "the busy session at frame 120")
s.close()
expect(profile(prof) == bench, "run 120 profile differs from vjbench's")

prof = os.path.join(work, "pad.jsonl")
s = Session(prof)
s.cmd("run 39")
s.cmd("pad 0 b 5")
s.cmd("run 81")
s.close()
expect(profile(prof) == bench_press,
       "pad 0 b 5 after frame 39 differs from vjbench --press 40:b:5")

prof = os.path.join(work, "pad_halted.jsonl")
s = Session(prof)
s.cmd("run 39")
d = s.cmd("step m68k")
expect(d["halted"], "step m68k did not halt inside frame 40: %r" % d)
d = s.cmd("pad 0 b 5")
expect(d.get("from_frame") == 41 and d.get("through_frame") == 45,
       "pad 0 b 5 halted in frame 40 should hold 41-45: %r" % d)
s.cmd("run 81")
s.close()
halted_prof = profile(prof)
expect(halted_prof == profile(os.path.join(work, "bench_press41.jsonl")),
       "pad 0 b 5 halted in frame 40 differs from vjbench --press 41:b:5")
expect(halted_prof != profile(os.path.join(work, "bench_press41x6.jsonl")),
       "pad 0 b 5 halted in frame 40 held one frame too many")

# `state` reports what the next frame's input poll holds: a timed hold shows
# while frames remain and reads released once its last frame has run.
s = Session(os.path.join(work, "pad_state.jsonl"))
s.cmd("run 10")
s.cmd("pad 0 b 3")
d = s.cmd("state")
expect(d["pad"][0] == "%04X" % (1 << 0), "timed hold not shown in state: %r" % d)
s.cmd("run 2")
d = s.cmd("state")
expect(d["pad"][0] == "%04X" % (1 << 0), "hold with a frame left not shown: %r" % d)
s.cmd("run 1")
d = s.cmd("state")
expect(d["pad"][0] == "0000", "expired timed hold still shown in state: %r" % d)
s.cmd("pad 1 a")
s.cmd("run 5")
d = s.cmd("state")
expect(d["pad"][1] != "0000", "an untimed hold does not expire: %r" % d)
s.close()

# --press takes the raw retropad ids the harness takes, with the same frames.
prof = os.path.join(work, "press_raw.jsonl")
s = Session(prof, "--press", "40:10:5")
s.cmd("run 120")
s.close()
expect(profile(prof) == profile(os.path.join(work, "bench_raw.jsonl")),
       "--press 40:10:5 differs from vjbench --press 40:10:5")

# A breakpoint an `until` reused stays the user's while the until runs,
# and `break clear` then really disarms it in the core.
s = Session(os.path.join(work, "shared.jsonl"))
s.cmd("run 30")
s.cmd("break gpu f03192")
d = s.cmd("until gpu f03192")
expect(d["reached"] is True, "until on a user breakpoint: %r" % d)
d = s.cmd("break")
expect(d["breakpoints"] == [{"cpu": "gpu", "addr": "F03192"}],
       "the until cleared the user's breakpoint: %r" % d)
s.cmd("break clear gpu f03192")
d = s.cmd("continue 3")
expect(d["stop"] != "breakpoint" and not d["halted"],
       "a cleared breakpoint still halts: %r" % d)
s.close()

# A step abandoned on another processor leaves a halt armed in the core for
# the 68000's next instruction.  That halt takes the instruction's halt check,
# so an until / a breakpoint at the same address must stop there and then
# (frame 30), not on the next pass a frame later.  yarc: halted on the GPU's
# idle loop at frame 30, the 68000's next instruction is $802186 (main
# code, just after the interrupt handler returned).
for iface in ({}, {"VJAGENT_TEST_OLD_IFACE": "1"}):
    for how in ("until", "break"):
        s = Session(os.path.join(work, "stale.jsonl"), env_extra=iface)
        s.cmd("run 30")
        s.cmd("break gpu f03192")
        s.cmd("continue")
        d = s.cmd("step m68k")
        expect(d["stop"] == "breakpoint" and d["target"] == "gpu"
               and d["steps"] == 0 and d["pc"]["m68k"] == "802186",
               "a step the GPU's breakpoint interrupts: %r" % d)
        s.cmd("break clear")
        if how == "until":
            d = s.cmd("until m68k 802186 3")
            expect(d["reached"] is True, "%r until after an abandoned step: %r" % (iface, d))
        else:
            s.cmd("break m68k 802186")
            d = s.cmd("continue 3")
        expect(d["stop"] == "breakpoint" and d["target"] == "m68k"
               and d["frame"] == 30 and d["frames_run"] == 0,
               "%r %s at the abandoned step's address ran past it: %r" % (iface, how, d))
        s.close()

# A core that predates the appended debug-interface members (halt_reason,
# watch_*, bus_last): halts still work, `watch` and `advise` refuse.
s = Session(os.path.join(work, "old.jsonl"),
            env_extra={"VJAGENT_TEST_OLD_IFACE": "1"})
s.cmd("run 30")
s.cmd("break gpu f03192")
d = s.cmd("continue")
expect(d["stop"] == "breakpoint" and d["target"] == "gpu"
       and d["pc"]["gpu"] == "F03192", "old core: continue to breakpoint %r" % d)
s.cmd("regs gpu")
s.cmd("break clear")
d = s.cmd("step gpu 1")
expect(d["cmd"] == "step" and d["halted"], "old core: step %r" % d)
# Without halt_reason the session still tells its own step halts from
# breakpoints, so a step counts every instruction it ran.
d = s.cmd("step gpu 3")
expect(d["stop"] == "step" and d["steps"] == 3 and d["target"] == "gpu",
       "old core: step gpu 3 %r" % d)
d = s.cmd("step m68k 2")
expect(d["stop"] == "step" and d["steps"] == 2 and d["target"] == "m68k",
       "old core: step m68k 2 from a GPU halt %r" % d)
s.cmd("watch 1400 64 w", ok=False)
s.cmd("advise", ok=False)
d = s.cmd("run 5")
expect(d["stop"] == "frames", "old core: run after a step %r" % d)
s.close()

# dis follows the 24-bit bus across $FFFFFF: the line after $FFFFFE is at
# $000000 and its bytes are what mem reads there.
s = Session(os.path.join(work, "wrap.jsonl"))
s.cmd("write 000000 4E71")
d = s.cmd("dis m68k FFFFFE 2")
expect(d["ok"] and [l["addr"] for l in d["lines"]] == ["FFFFFE", "000000"],
       "dis across the end of the bus: %r" % d)
m = s.cmd("mem 000000 2")
expect(d["lines"][1]["bytes"] == m["hex"] and d["lines"][1]["text"].startswith("nop"),
       "dis at $000000 after the wrap: %r / %r" % (d, m))
d = s.cmd("dis gpu FFFFFE 2")
expect(d["ok"] and d["lines"][1]["addr"] == "000000",
       "RISC dis across the end of the bus: %r" % d)
s.close()

# The blitter's registers read through the debugger while blits run, with
# the older (non-measured) DRAM timing and Blitter Timing on: a peek must
# not pay or close the blit's busy window.
opts = ["--option", "virtualjaguar_dram_timing=enabled",
        "--option", "virtualjaguar_blitter_timing=enabled"]
prof = os.path.join(work, "blit.jsonl")
s = Session(prof, *opts)
s.cmd("run 30")
# One 68000 instruction at a time across yarc's blit burst (13 launches a
# frame); a read right after the burst lands inside the busy window.  Without
# the DEBUGGER exemption in BlitterReadByte this changes frame 30's profile.
for i in range(1600):
    s.cmd("step m68k 1")
    s.cmd("mem f02200 4")
s.cmd("hw")
d = s.cmd("state")
s.cmd("run %d" % (120 - d["frame"]))
s.close()
expect(profile(prof) == profile(os.path.join(work, "bench_blit.jsonl")),
       "blitter register reads in a session changed the bus profile "
       "(dram_timing=enabled, blitter_timing=enabled)")

print("vjagent_test: protocol ok, poke policy ok, PNG/PPM ok, busy, blitter-read "
      "and pad session match vjbench's bus profile (120 frames)")
PY

# A ROM the core rejects: non-zero exit, one {"ok":false,"cmd":"ready"} line.
head -c 64 "$ROM" > "$WORK/bad.j64"
if echo quit | test/tools/vjagent "$CORE" "$WORK/bad.j64" \
        > "$WORK/bad.out" 2> "$WORK/bad.err"; then
    echo "FAIL: vjagent exited 0 for a ROM the core rejects" >&2
    exit 1
fi
python3 - "$WORK/bad.out" <<'PY'
import json, sys
lines = open(sys.argv[1]).read().splitlines()
if len(lines) != 1:
    sys.exit("FAIL: rejected ROM printed %d lines" % len(lines))
d = json.loads(lines[0])
if d.get("ok") is not False or d.get("cmd") != "ready" or not d.get("error"):
    sys.exit("FAIL: rejected ROM reply %r" % d)
PY

# A state that does not restore: the ROM is loaded by then, so the core is
# still unloaded and deinitialised (its bus profile gets the summary line).
head -c 100 /dev/zero > "$WORK/bad.state"
if echo quit | VJ_BUS_PROFILE="$WORK/badstate.jsonl" test/tools/vjagent "$CORE" "$ROM" \
        --load-state "$WORK/bad.state" > "$WORK/badstate.out" 2> "$WORK/badstate.err"; then
    echo "FAIL: vjagent exited 0 for a state that does not restore" >&2
    exit 1
fi
python3 - "$WORK/badstate.out" "$WORK/badstate.jsonl" <<'PY'
import json, sys
lines = open(sys.argv[1]).read().splitlines()
if len(lines) != 1:
    sys.exit("FAIL: bad state printed %d lines" % len(lines))
d = json.loads(lines[0])
if d.get("ok") is not False or d.get("cmd") != "ready" or "state" not in d.get("error", ""):
    sys.exit("FAIL: bad state reply %r" % d)
prof = open(sys.argv[2]).read().splitlines()
if not prof or not json.loads(prof[-1]).get("summary"):
    sys.exit("FAIL: a failed state restore skipped the core's unload "
             "(bus profile has no summary): %r" % prof[-1:])
PY

# DSP interrupt 5 latches in D_CTRL bit 16, not next to 0-4 in bits 6-10
# (DSPSetIRQLine); `hw` reports it as bit 5 of the DSP's int_latches.  The
# latch is set through DSPSetIRQLine, which only a TEST_EXPORTS=1 core
# exports, and carried into vjagent by a save state; a plain core skips.
cat > "$WORK/latch5.c" <<'EOF'
#include "harness/harness.h"
int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    void (*set_irq)(int, int);
    unsigned i;

    cfg.quiet = 1;
    if (argc != 4 || !harness_init_from_args(&cfg, 3, argv) || !harness_load_rom(&cfg))
        return 2;
    *(void **)&set_irq = harness_dlsym(&cfg, "DSPSetIRQLine");
    if (!set_irq)
    {
        harness_shutdown(&cfg);
        return 3;
    }
    for (i = 0; i < 30; i++)
        harness_step(&cfg);
    set_irq(5, 1);
    i = harness_save_state(&cfg, argv[3]) ? 0 : 2;
    harness_shutdown(&cfg);
    return (int)i;
}
EOF
# ${CC:-cc} deliberately unquoted: CC can be multi-word ("gcc -m32").
${CC:-cc} -O2 -Wall -std=c99 -I. -Itest -I./libretro-common/include \
    -o "$WORK/latch5" "$WORK/latch5.c" test/harness/harness.c \
    $([ "$(uname -s)" = Linux ] && echo -ldl) -lm
set +e
"$WORK/latch5" "$CORE" "$ROM" "$WORK/latch5.state" > /dev/null 2> "$WORK/latch5.err"
rc=$?
set -e
if [ "$rc" -eq 3 ]; then
    echo "vjagent_test: DSP INT5 latch check skipped (core lacks TEST_EXPORTS)"
elif [ "$rc" -ne 0 ]; then
    echo "FAIL: could not make the DSP INT5 save state (rc $rc)" >&2
    cat "$WORK/latch5.err" >&2
    exit 1
else
    printf 'hw\nquit\n' | VJ_BUS_PROFILE="$WORK/latch5.jsonl" test/tools/vjagent "$CORE" "$ROM" \
        --load-state "$WORK/latch5.state" > "$WORK/latch5.out" 2> "$WORK/latch5.err" || {
        echo "FAIL: vjagent with the DSP INT5 state exited non-zero" >&2
        cat "$WORK/latch5.err" >&2; exit 1; }
    python3 - "$WORK/latch5.out" <<'PY'
import json, sys
lines = open(sys.argv[1]).read().splitlines()
d = json.loads(lines[1])
dsp = d["dsp"]
if not (int(dsp["ctrl"], 16) >> 16) & 1:
    sys.exit("FAIL: DSP INT5 state did not latch D_CTRL bit 16: %r" % dsp)
if not (int(dsp["int_latches"], 16) >> 5) & 1:
    sys.exit("FAIL: hw int_latches omits DSP interrupt 5: %r" % dsp)
if (int(d["gpu"]["int_latches"], 16) >> 5) & 1:
    sys.exit("FAIL: hw reports a GPU interrupt 5 latch: %r" % d["gpu"])
PY
fi

# Usage errors exit 2 without protocol output.
for BAD in "--budget" "--budget 0" "--budget x" "--press nope:a:1" "--press 1:16:1" \
           "--poke-dangerous" "--frmaes 10" "extra-positional"; do
    # $BAD deliberately unquoted: it is a flag plus an optional value.
    set +e
    echo quit | test/tools/vjagent "$CORE" "$ROM" $BAD > "$WORK/arg.out" 2> "$WORK/arg.err"
    rc=$?
    set -e
    if [ "$rc" -ne 2 ] || [ -s "$WORK/arg.out" ]; then
        echo "FAIL: vjagent '$BAD' exited $rc (want 2) or printed to stdout" >&2
        exit 1
    fi
done

echo "vjagent_test: PASS"
