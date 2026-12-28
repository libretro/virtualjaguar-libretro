# Profiling guide

How to measure where the Virtual Jaguar libretro core actually spends time.

> **Investigating a report from tvOS, Android or a console port? Start with
> [On-device profiling](#on-device-profiling--retroarchs-performance-counters).**
> Everything else in this guide is host-side (macOS/Linux,
> Instruments/`perf`/`sample`) and cannot reach a device you can't attach a
> profiler to. Context for the wider effort: #509.

## On-device profiling — RetroArch's performance counters

The core registers eight timing counters through
`RETRO_ENVIRONMENT_GET_PERF_INTERFACE`, and RetroArch renders them in its own
UI on every platform including tvOS. This is the only route that measures the
device that is actually slow.

Nothing to build: it ships in release builds and is inert until a frontend
offers the interface.

### Capturing

1. In RetroArch, **Settings → Frontend → Performance Counters → On**
   (older builds: *Settings → Logging → Performance Counters*).
2. Load content, play the part that is slow, then quit the core — totals are
   also written to the RetroArch log at unload, which is usually easier to
   retrieve off a locked-down device than reading them off the TV.
3. **Settings → Logging → Log Verbosity → On** if you want the log copy.

### Two traps that make a capture silently worthless

Both were found by reading RetroArch's `runloop.c`, and neither announces
itself — the failure looks like a working run.

**1. `perfcnt_enable` is mandatory, and off means zero, not "off".**

```
runloop_performance_counter_register()  -- NEVER gated
core_performance_counter_start/stop()   -- gated on perfcnt_enable
runloop_perf_log()                      -- returns early if disabled
```

Registration always succeeds, so the core sets `vjPerfActive = 1`, every
probe fires, and every counter stays at **zero**. A capture taken with the
setting off is indistinguishable from a core whose instrumentation is
broken. Set it in the menu, or put `perfcnt_enable = "true"` in
`retroarch.cfg` — the scripts below do the latter.

*Corollary for shipping builds:* under RetroArch the core's fast path is
**not** the "never-taken branch" described in `perf_iface.h`. RetroArch
accepts the interface even with counters disabled, so `vjPerfActive` is 1
and each probe makes a real indirect call that returns immediately. That is
~2,000 such calls per frame — negligible at slice granularity, but it is not
zero, and it is only zero on frontends that actually *decline* env 28.

**2. The log prints an AVERAGE, not a total.**

```c
#define PERF_LOG_FMT "[PERF] Avg (%s): %llu ticks, %llu runs.\n"
```

Total ticks = `avg × runs`. This matters more than it sounds: the blitter is
few calls that are individually expensive and the GPU is very many cheap
ones, so ranking by the printed figure **inverts the exact comparison the
counters exist to make**. On `yarc.j64` the blitter's average is ~32× the
GPU's while its total is ~4× *smaller*.

### Automated capture

Two scripts drive the whole loop and share one report parser, so the iOS/tvOS
and Raspberry Pi paths print the same table.

```bash
# iOS / tvOS, through your own RetroArch checkout
test/tools/device_perf.sh doctor                      # devices + build id
test/tools/device_perf.sh build   tvos                # + build-identity assert
test/tools/device_perf.sh install tvos -d "Bedroom"   # sign, inject, deploy
test/tools/device_perf.sh cfg            -d "Bedroom" # perfcnt_enable=true
test/tools/device_perf.sh capture        -d "Bedroom" # prints the manual step
test/tools/device_perf.sh pull           -d "Bedroom" -o run.log
test/tools/device_perf.sh report run.log --json run.json
```

```bash
# Raspberry Pi (or any Linux ARM box you can ssh to)
test/tools/rpi_perf.sh build --arch aarch64           # container; artefacts only
test/tools/rpi_perf.sh doctor  pi@raspberrypi.local   # real-hardware gate
test/tools/rpi_perf.sh deploy  pi@raspberrypi.local
test/tools/rpi_perf.sh profile pi@raspberrypi.local --frames 1800
```

`rpi_perf.sh` runs `perf_iface_witness` on the Pi rather than RetroArch — it
is a complete env-28 frontend in a single file, so it needs no frontend,
no GUI and no config, and trap 1 above cannot apply to it.

**It will refuse to report timings from emulated hardware.** `bench` and
`profile` both gate on `doctor`, which requires a Raspberry Pi
`/proc/device-tree/model` and a non-virtualised
`systemd-detect-virt`. An aarch64 container on your Mac will build the core
happily and produce entirely meaningless numbers; the gate exists because
the dangerous outcome is not a wrong number, it is a *confident* one.

### The counters

| Counter | What it brackets |
| --- | --- |
| `vj_m68k_slice` | One 68K slice from the event loop |
| `vj_gpu_exec` | All GPU RISC execution, every entry path |
| `vj_dsp_exec` | All DSP RISC execution, every entry path |
| `vj_gpu_sync` | The part of `vj_gpu_exec` pulled in by a 68K bus access |
| `vj_dsp_sync` | The part of `vj_dsp_exec` pulled in by a 68K bus access |
| `vj_op_halfline` | One Object Processor halfline render |
| `vj_blitter` | One blit, whichever engine is selected |
| `vj_dac_mix` | One frame of audio mixing |

### Reading them — they deliberately overlap

**These do not sum to frame time and are not a pie chart.** The Jaguar's
processors do not run in disjoint phases, and two nestings are real:

- A 68K access into GPU/DSP local RAM runs RISC cycles inline via
  `GPUSyncToM68K()` / `DSPSyncToM68K()`, so `vj_m68k_slice` **contains** RISC
  time.
- The Object Processor runs the GPU inline from a halfline callback, so
  `vj_op_halfline` **contains** GPU time.

`vj_gpu_sync` / `vj_dsp_sync` exist to make the first one measurable rather
than merely disclosed. To decompose:

```
real 68K work     ~=  vj_m68k_slice - vj_gpu_sync - vj_dsp_sync
slice-driven GPU  ~=  vj_gpu_exec   - vj_gpu_sync
```

`vj_gpu_exec` and `vj_dsp_exec` need no correction — every path that runs RISC
cycles goes through them.

### Two caveats worth stating plainly

**Enabling the counters costs time.** `vj_gpu_exec` alone brackets ~1,700
calls per frame, each taking two clock reads. Use the numbers for *relative
attribution* between subsystems, not as an absolute frame budget, and don't
compare a counters-on session against a counters-off one for total speed.

**It cannot perturb the emulation.** The instrumentation touches no emulated
state — `test/tools/perf_iface_witness` asserts that the framebuffer is
byte-identical with counters on and off, so a capture is measuring the same
machine you were playing.

### Sample shape

From `perf_iface_witness` on `yarc.j64`, 120 frames — the ordering is the
point, not the absolute numbers:

```
vj_gpu_exec      calls=201045  total=475217000   <- dominates
vj_blitter       calls=1433    total=100466000   <- few calls, expensive each
vj_op_halfline   calls=31440   total=26878000
vj_m68k_slice    calls=200390  total=6772000     <- small
vj_dsp_exec      calls=200390  total=4333000
vj_dac_mix       calls=120     total=14000
vj_gpu_sync      calls=0       total=0           <- this title never syncs
vj_dsp_sync      calls=0       total=0
```

> **Benchmark-ROM caveat (#533).** `yarc.j64` is an *amplifier*, not a
> benchmark: 73.3% of its GPU time is `jr` (a spin loop) and its DSP share is
> ~0.08%, so a DSP or blitter change measures as "no effect" on it. The #532
> GPU hoist scored −4.33% on yarc against −3.77% on jagniccc — same change,
> and the gap is that bias. Use yarc to make a GPU-loop effect *visible*;
> never to *size* one. The figures on this page taken on yarc are still valid
> for what they measured, but are not a whole-core picture.
>
> `make benchmark` now defaults to `jagniccc.j64` @ 900 frames with a **300-frame
> warmup** — the warmup matters, because jagniccc is still in BIOS boot (zero
> GPU-interpreter instructions) at 90 frames. Use `test/tools/ir_ab.sh --profile`
> to check any ROM/window before trusting it.

### Adding a counter

Add a slot to the enum in [`src/core/perf_iface.h`](../src/core/perf_iface.h),
an identifier to `vjperf_idents[]`, and a `VJP_ENTER`/`VJP_LEAVE` pair at the
site. **Read the placement rule in that header first** — the probe goes after
a function's top-of-function guards, and there must be no `return` between
ENTER and LEAVE, or the slot leaks its nesting depth and silently measures
nothing for the rest of the session. `perf_iface_witness` gates that.

## TL;DR — `make benchmark`

Wall-clock baseline you can run on every commit:

```bash
make benchmark                              # default: jagniccc.j64, 900 frames, 300 warmup
make benchmark BENCH_ROM=test/roms/yarc.j64 # GPU-loop amplifier -- see the caveat below
make benchmark BENCH_FRAMES=3000            # longer run (smoother numbers)
make benchmark BENCH_BLITTER=accurate       # A/B against the "accurate" path.  Measured
                                             # on arm64 (#511): fast is never slower, and
                                             # ~2.2x faster in blit-heavy scenes despite
                                             # being scalar while accurate is NEON.
make benchmark BENCH_ROM=test/roms/private/Atari\ Karts.jag
```

Reports `Frames/sec`, `Time/frame`, total wall time.  Boots the core via `dlopen`, runs N frames headless (no video presentation, no audio output), so you measure pure emulator work.

**Use it as a delta**: capture baseline before your change, run again after.  Don't trust absolute numbers across hosts (CPU, thermals, scheduler, big.LITTLE pinning).  Do trust same-host commit-to-commit deltas.

> The harness lives at `test/tools/test_benchmark.c`.  Read it if you want to measure something specific (per-subsystem timing, only-DSP, etc.) — it's <400 lines.

## Load-proof A/B — `test/tools/ir_ab.sh` (instruction counts)

`make benchmark` and `opt_ab.sh` measure wall time, so they need a quiet host — and that dependency has produced two wrong answers.  #515 measured `-O3` at **+12.5% sequentially and −11.7% interleaved from the same two binaries**, minutes apart; #520's timing phase was **blocked outright** (load 19.08 on 12 cores) and never ran.

`ir_ab.sh` sidesteps the problem by counting work instead of timing it.  The emulator is deterministic, so a fixed ROM and frame count is a fixed number of instructions, and `valgrind --tool=cachegrind` counts exactly that in simulation — **bit-identical** run to run.  It needs no privileges (unlike `perf stat`, which hosted CI runners lock down), so it works on a busy dev box and on a free GitHub runner.

```bash
test/tools/ir_ab.sh 'OPT_LEVEL=-O2' 'OPT_LEVEL=-O3'   # flag flip (opt_ab.sh's convention)
test/tools/ir_ab.sh --ref libretro/develop HEAD        # source change / PR vs base
test/tools/ir_ab.sh --selftest                         # instrument check: Ir must be IDENTICAL
IR_ROM=test/roms/yarc.j64 test/tools/ir_ab.sh --profile   # where does this ROM's Ir go?
```

No valgrind on the host?  On macOS the script re-execs itself inside a Linux container (podman or docker) automatically; only `$WORK` and the ROM cross the boundary.

**Deliberately no load-average gate.**  `opt_ab.sh` refuses above one load per core and is right to — it measures a clock.  Ir does not depend on how busy the machine is, and that is the entire point.  Don't add one back.

### Validated, not assumed

| property | how | result |
|---|---|---|
| Determinism | same source both arms (`--selftest`) | Ir **identical**: 1,633,893,288 twice.  I1/D1/LL miss counts identical too. |
| Sensitivity | throwaway commit adding one `volatile` increment per emulated GPU opcode | **+1.815%** (+159,337,672 Ir), correctly signed |

The sensitivity control is the one that matters: an instrument that has never shown it can *detect* a change will report "no change" forever and look perfectly healthy.  It also calibrates the tool — the added waste is ~3 instructions per GPU opcode, putting yarc@90 at roughly **53.1 million** GPU opcodes, which turns later deltas into per-instruction arithmetic rather than percentages.  (Treat that as a calibration figure, not an exact count: 159,337,672 / 3 is not an integer, so the per-opcode cost is not exactly 3 on every path — the compiler is free to fold the increment differently depending on surrounding code.)

### What Ir is not

Ir is **not wall time**.  It models neither branch prediction nor ILP nor real cache behaviour (the simulated D1/LL columns close only part of that gap).  A change can legitimately *raise* Ir and still be faster (inlining, unrolling), and removing dependent loads helps latency more than it helps instruction count — so a small Ir delta there **understates** the win.  This is a gate and a regression detector; wall-clock confirmation still belongs on real hardware.

Absolute Ir is architecture-specific — an arm64 container and an x86_64 runner disagree by construction.  Only the within-run A/B delta means anything.  The Ir denominator also includes the measuring harness (`frame_hash_ab`'s own hashing is ~4.4% of total on the default workload), so an `ir_ab` percentage is a share of *emulator plus instrument*, not directly comparable to a sampling profiler's "% of process time".

### Picking the ROM is part of the measurement (#533)

`--profile` gives per-function Ir for one workload with no source changes and no sampling bias.  Measured:

| workload | GPU interp | DSP interp | blitter | 68K | total Ir |
|---|---|---|---|---|---|
| `jagniccc.j64` @ 90 | **0%** | 0% | 0% | ~38% | 1.6e9 |
| `jagniccc.j64` @ 300 | 38.6% | 22.3% | 7.1% | ~5.9% | 19.5e9 |
| `jagniccc.j64` @ 600 | 40.2% | 23.7% | 10.3% | ~2% | 52.3e9 |
| `yarc.j64` @ 90 | **71.2%** | 0.08% | 17.5% | ~0% | 8.8e9 |

`jagniccc.j64` is the Jaguar port of Leonard/Oxygene's **NICCC 2000** ST demo (`test/vendor/JaguarDemos/jagniccc2000`), and it renders on the GPU with the 68K parked in `stop #$2000` — but only *after* its boot window.  At 90 frames it is still in BIOS boot and executes **zero** GPU-interpreter instructions, which is exactly the shape of an inert gate.  At 300 it reaches the steady-state mix, which is why that is the default here and in CI.

`yarc.j64` is the GPU amplifier, but note #533's point: its opcode mix is `jr`-heavy, so per-instruction *loop overhead* is an unusually large share of its GPU time and a loop-bookkeeping change scores high on it relative to a real game.  Use it to make a GPU-loop effect visible, not to size it.

### In CI

`.github/workflows/ir-ab.yml` runs the A/B on PRs touching `src/tom/gpu.c`, `src/tom/blitter.c`, `src/tom/op.c`, `src/jerry/dsp.c`, `src/m68000/**` or the Makefiles, and reports the delta as a job summary.  Because the variance is zero the flagging threshold is tight (0.5%), but the job is **advisory, not blocking** — see "what Ir is not" above.  Flip `IR_GATE: '1'` if that policy ever changes.

## macOS — Instruments / `sample`

**Instruments (Time Profiler)** is the easiest way to get a flame graph on macOS.

The wrapper at `scripts/profile-mac.sh` builds the core, runs the benchmark
under `xctrace`, and writes a `.trace` bundle you can open in Instruments:

```bash
scripts/profile-mac.sh                                    # default: Time Profiler, accurate blitter
scripts/profile-mac.sh --template "CPU Counters"          # PMU: cycles, instructions, branch misses
scripts/profile-mac.sh --rom test/roms/yarc.j64 --open    # auto-open the trace
```

Manual invocation if you'd rather attach to a running process:

```bash
make benchmark BENCH_FRAMES=6000 BENCH_WARMUP=120 &
BENCH_PID=$!

xcrun xctrace record --template "Time Profiler" --attach $BENCH_PID --output bench.trace --time-limit 30s
open bench.trace
```

The default symbolication is good — you'll see `OPProcessFixedBitmap`, `BlitterMidsummer2`, `DSPExec` etc. as top hot frames if they're slow.

For a quick text dump without the GUI:

```bash
sample $BENCH_PID 5 -file /tmp/sample.txt
# 5-second sample.  Read /tmp/sample.txt for collapsed call stacks.
```

## Bespoke counters — `BENCH_PROFILE=1`

Sampling profilers tell you *where* time goes; counters tell you *how often*
something happens.  When you want exact iteration counts (e.g., "did my
fast-path actually skip the inner loop?"), use the `perf_counters` system in
`src/core/perf_counters.h`.

```bash
make benchmark BENCH_PROFILE=1 BENCH_BLITTER=accurate BENCH_FRAMES=300
# ...
# [perf] counter dump:
# [perf]   blitter_phrase_writes                    3034993
# [perf]   blitter_phrase_reads                     931821
# [perf]   blitter_inner_io                         3966814
# [perf]   blitter_inner                            4131151
# [perf]   blitter_outer                            337722
# [perf]   blitter_calls                            131628
```

The macros are zero-overhead when `BENCH_PROFILE` is undefined (default
build) — every `PERF_INC` becomes `((void)0)`, every `PERF_COUNTER`
becomes a typedef.  Use them freely in hot paths to instrument
hypotheses.

Adding a counter:

```c
#include "perf_counters.h"

PERF_COUNTER(my_event);             /* file scope */

void hot(void) {
    PERF_INC(my_event);             /* in-loop */
    PERF_ADD(my_event, n);          /* batch */
}
```

The harness (`test/tools/test_benchmark.c`) calls
`perf_counters_dump(stderr)` at exit; counter values appear right
before the `BENCHMARK RESULTS` block.

When to reach for this vs. Time Profiler:

| Question | Tool |
|---|---|
| "Where are we spending cycles?" | `xctrace` Time Profiler |
| "How many times does the inner loop run per frame?" | `BENCH_PROFILE=1` |
| "What fraction of inner iterations are no-ops?" | `BENCH_PROFILE=1` |
| "Are we hitting L1 / branch-mispredicting?" | `xctrace` CPU Counters |
| "Did this optimization change behavior, not just timing?" | `BENCH_PROFILE=1` (deltas in counts) |
| "Which emulated 68K/GPU/DSP code runs most, or stalls most?" | [Hot-spot profiler](#hot-spot-profiler--which-pcs-each-processor-runs-1314) |

## Hot-spot profiler — which PCs each processor runs (#1314)

Counts, per processor (68000, GPU, DSP), how many times each instruction
address ran over a window of frames, and reports the busiest addresses with
their share of that processor's instructions.  Where a timing model charges
stall ticks to an instruction (**GPU/DSP Pipeline Timing**, or the GPU/DSP
bus waits of **DRAM Timing**), it also reports which addresses the GPU and
DSP stall on.  It answers "where does my GPU code spend its time?" for a
homebrew developer, and "which loop is this title spinning in?" for core
work.

It is observation only: the counts never feed back into emulation, and
nothing of it is in savestates.  With it off each hook is one never-taken
branch on a global (`hotspotActive`).  Output is byte-identical with it on
and off (checked with `frame_hash_ab --audio-hash` on `yarc.j64` and
`jagniccc.j64`, with and without the timing models).

### Turning it on

Core option **Hot-Spot Profiler (Developers)**
(`virtualjaguar_hotspot_profile`, Diagnostics category):

| Value | Output |
|---|---|
| `disabled` | nothing (default) |
| `log` | the top addresses per processor in the frontend log, every window |
| `json` | the latest window in `virtualjaguar-hotspots.json` in the save directory |
| `both` | both |

A window is 300 frames (about 5 s at 60 Hz).  The JSON file holds only the
latest window: it is replaced in one step at the end of each window, so a
script can poll it.  The report is written to a new temporary file next to
it, `<file>.<pid>-<n>.tmp`, created exclusively (a file or symlink already
under that name is never opened or written through; another name is
tried), then renamed over the report (`MoveFileEx` on Windows).  If that
fails, the previous report is left as it was and JSON output stops until
the option changes.  At unload the
window in progress is reported too, marked `"final":true`.

**RISC Idle-Loop Fast-Forward is switched off while the profiler runs.**
That feature skips iterations of wait loops without running them, so they
would be missing from the counts.  It is bit-exact, so switching it off
changes speed only, never what the game does.  The log says so once.

Environment variables, for headless runs that cannot set core options:

| Variable | Meaning |
|---|---|
| `VJ_HOTSPOT_PROFILE=<path>` | Turn the JSON output on and write it to `<path>`, whatever the option says |
| `VJ_HOTSPOT_FRAMES=<n>` | Frames per window (default 300) |
| `VJ_HOTSPOT_SKIP=<n>` | Frames to run uncounted before the first window (default 0) |
| `VJ_HOTSPOT_TOP=<n>` | Addresses listed per processor (default 16, at most 64) |

They are read when the game loads and whenever a core option changes.

```sh
VJ_HOTSPOT_PROFILE=/tmp/hs.json VJ_HOTSPOT_SKIP=300 VJ_HOTSPOT_FRAMES=300 \
    test/tools/vjbench ./virtualjaguar_libretro.so test/roms/jagniccc.j64 \
    --warmup 300 --frames 300 > /dev/null
# or simply: vjbench ... --hotspots 16   (see docs/headless-benchmark.md)
```

### Log lines

```
[hotspot] frames 301-600: 68K 214075 instr, GPU 132813670, DSP 105844412
[hotspot] GPU top: F03042 GPU RAM 27.1%, F03044 GPU RAM 27.1%, F030E4 GPU RAM 2.0%, ...
[hotspot] DSP top: F1B914 DSP RAM 7.6%, F1B934 DSP RAM 7.6%, ...
[hotspot] GPU stalls (79373206 ticks): F03044 45.0%, F030E8 10.7%, ...
```

Up to 8 addresses per line; the stall line appears only when stall ticks
were charged.

### JSON file

```json
{"schema_version":1,"window":{"index":2,"first_frame":301,"last_frame":600,"frames":300,"final":false},"top_n":16,
"processors":{
"m68k":{"instructions":214075,"stall_ticks":0,"distinct_pcs":135,"untracked":0,"untracked_stall_ticks":0,
 "regions":{"DRAM":214075,"cart":0,"boot ROM":0,"GPU RAM":0,"DSP RAM":0,"I/O":0,"other":0},
 "top":[{"pc":"0x004EE8","addr":20200,"region":"DRAM","count":13800,"pct":6.446,"stall_ticks":0,"stall_pct":0.000}, ...],
 "top_stalls":[]},
"gpu":{ ... },
"dsp":{ ... }}}
```

| Key | Meaning |
|---|---|
| `window.index` | Windows reported since profiling started (1, 2, ...) |
| `window.first_frame`, `last_frame`, `frames` | Frames the window covers, numbered from 1 = the first frame after the game loaded (or after profiling was switched on) |
| `window.final` | `true` for the partial window reported at unload |
| `top_n` | Addresses listed per processor |
| `instructions` | Instructions the processor ran in the window |
| `stall_ticks` | Stall ticks charged to its instructions (0 without a timing model; always 0 for the 68K) |
| `distinct_pcs` | Different addresses that ran |
| `untracked`, `untracked_stall_ticks` | Instructions (and their stall ticks) whose address found no free slot in the table; counted in `instructions` but in no entry |
| `regions` | Instructions per memory region; adds up to `instructions - untracked` |
| `top` | The busiest addresses, most instructions first; ties go to the lower address |
| `top_stalls` | The addresses with the most stall ticks, most first; empty when none were charged |
| `pc`, `addr` | The address, as hex text and as a number |
| `region` | `DRAM` (`$000000-$7FFFFF`, the 2 MB and its mirrors), `cart` (`$800000-$DFFFFF`), `boot ROM` (`$E00000-$E3FFFF`), `GPU RAM` (`$F03000-$F03FFF`), `DSP RAM` (`$F1B000-$F1CFFF`), `I/O` (rest of `$F00000-$F1FFFF`), `other` |
| `count`, `pct` | Times it ran, and its share of the processor's `instructions` |
| `stall_ticks`, `stall_pct` | Stall ticks charged to it, and its share of the processor's `stall_ticks` |

Function names are out of scope for this report: it lists addresses, and
grouping them by function is left to you (map `addr` through your linker
map or the `.cof`/`.abs` symbol table, or type it into the desktop app's
CPU debugger "Go to", which labels it from the Symbols window).  The
reasons: the core has no symbol table of its own (the `.cof`/`.abs`
reader is the desktop app's, `app/src/debug/symbol_store.*`, in C++),
the report is written by the core and by `vjbench`, which never see that
table; and GPU and DSP code is usually copied into local RAM before it
runs, so a local-RAM address is an offset into whatever the program
loaded there at that moment, and no single symbol table names it.

### What the numbers are

- **Instructions, not time.** A GPU/DSP address that ran a lot of cheap
  instructions can rank above one that ran a few expensive ones.  The stall
  columns are where the timing models' cost shows.  A 68K instruction's
  cycle cost is not counted.
- **Stall ticks** are what `GPUExec`/`DSPExec` charged to an instruction on
  top of its own cost: under Pipeline Timing the scoreboard/interlock wait
  (RISC ticks) plus its bus wait; under DRAM Timing alone, the bus wait of
  its external loads and stores.  Bus waits are in system clocks, taken
  before any RISC clock scaling (at the stock scale a RISC tick is a system
  clock).  An interlock wait lands on the instruction that waited, which is
  usually the one *using* a slow result, not the load that produced it.
- **Delay slots count.** A taken GPU/DSP `jump` or `jr` runs the
  instruction in its delay slot inside the branch, out of sight of the
  exec loop; the branch handlers count it at its own address.  Its stall
  ticks are its own, and the slot's issue tick that the timing models
  charge to the branch is taken off the branch too, so a branch's stall
  ticks are only its interlock wait and its pipeline refill.
- **Wait loops dominate.** A GPU that spins on a semaphore spends most of
  its instructions on two addresses (on `yarc.j64` one `jr` is ~99% of the
  GPU's instructions).  That is accurate, and is the reason the idle-loop
  fast-forward is off while profiling.
- Frames the frontend re-runs (run-ahead, rewind, netplay rollback) are
  counted each time they run: profile with those off.

### How it is stored, and what it costs when on

GPU local RAM (4 KB) and DSP local RAM (8 KB) are counted in flat arrays,
one slot per 16-bit word.  GPU/DSP addresses outside local RAM, and odd
addresses (a jump can land a RISC on one), go to a 2048-entry hash per RISC
under their exact address, and the 68000's 24-bit space to a 32768-entry hash
of exact addresses (about 0.9 MB in all, allocated only while profiling).  An
address that finds no free slot within 32 probes is counted as `untracked`.
Each counted instruction costs an increment or a short hash probe, plus a
clear of the tables at the end of each window.

The hooks are one line each: `M68KInstructionHook()` in
`src/core/jaguar.c`, the dispatch loop of `GPUExec()` in `src/tom/gpu.c`,
and the DSP loops in `src/jerry/dsp.c`: `DSPExecTimed()` (the timing-model
loop) and the instrumented copy of the plain loop, `DSPExecUntimedArmed`
(`dsp_exec_untimed.h`), which `DSPExec()` picks while the profiler counts,
as it does for a GDB breakpoint.  That copy is built even when a
benchmark build compiles the GDB stub's DSP hook out
(`VJ_GDB_STUB_DISABLE_HOOKS` / `VJ_GDB_STUB_DISABLE_DSP_HOOK`), so DSP code
is counted in those builds too.  Delay slots are counted by the taken
branch of the GPU and DSP `jump`/`jr` handlers, which run the slot
through an out-of-line helper (`gpu_delay_slot_counted`,
`dsp_delay_slot_counted[_t]`) only while the profiler counts.  So with
the profiler off, the plain DSP loop itself carries nothing for it, the
68K and GPU loops carry one never-taken branch each, and a taken
`jump`/`jr` one more.  Measured with cachegrind (`frame_hash_ab`,
`jagniccc.j64`, 400 frames, profiler off, against develop): +1.3%
instructions in all.  `GPUExec` +2.9% (its loop's branch and the taken
`jump`/`jr`s'), `dsp_executeOpcode` +1.9% (the DSP's taken `jump`/`jr`s)
and `m68k_execute` +7.7% of a small total (the 68K hook); `DSPExecUntimed`
is unchanged to the instruction.  Unit test: `test/test_hotspot` (in `make test`);
end-to-end: `test/tools/vjbench_test.sh`.

## Linux — `perf` + flamegraph

```bash
sudo apt install -y linux-tools-common linux-tools-generic
git clone https://github.com/brendangregg/FlameGraph /tmp/flamegraph

make benchmark BENCH_FRAMES=6000 BENCH_WARMUP=120 &
BENCH_PID=$!

perf record -F 999 -g -p $BENCH_PID -- sleep 30
perf script | /tmp/flamegraph/stackcollapse-perf.pl | /tmp/flamegraph/flamegraph.pl > flame.svg
open flame.svg
```

`-F 999` = 999 Hz sample rate (avoid 1000 Hz lockstep aliasing with display refresh).  `-g` = capture call graphs.

## Hot paths to know

Suspicious-by-default places when something gets slow:

| Subsystem | File | Notes |
|---|---|---|
| Object Processor (sprites, bitmaps) | `src/tom/op.c` | `OPProcessFixedBitmap`, `OPProcessScaledBitmap`, `OPDiscoverObjects`. Dominant on heavy-OP scenes (Wolf3D, Tempest 2000). |
| Blitter | `src/tom/blitter.c`, `blitter_mmio.c`, `blitter_simd_*.c` | Two paths: fast (`blitter_generic`, the upstream-derived path) and accurate (`BlitterMidsummer2`). SIMD (`blitter_simd_{sse2,neon,scalar}.c`) is currently wired only into the **accurate** blitter's pixel kernel — see [issue #124](https://github.com/libretro/virtualjaguar-libretro/issues/124) for the plan to widen SIMD coverage. |
| 68K | `src/m68000/cpuemu.c` | Machine-generated UAE.  ~1.8 MB of source.  If this is hot, there's not much to do beyond JIT (out of scope). |
| GPU (RISC, 26.6 MHz) | `src/tom/gpu.c` | `GPUExec` per-instruction. Hot when game uses GPU heavily (most do). |
| DSP (RISC, audio) | `src/jerry/dsp.c` | `DSPExec` per-instruction.  See `src/jerry/dsp_acc40.h` for the 40-bit MAC. |
| Frame loop | `src/core/jaguar.c` | `JaguarExecuteNew` is the event-driven driver.  If the event queue is hot, look at `src/core/event.c`. |

## SIMD A/B testing

The blitter has three implementations, selected at build time via `BLITTER_SIMD`:

```bash
make BLITTER_SIMD=neon -j4 && make benchmark   # ARM
make BLITTER_SIMD=sse2 -j4 && make benchmark   # x86_64
make BLITTER_SIMD=scalar -j4 && make benchmark # portable fallback
```

Auto-detection picks NEON on aarch64 / SSE2 on x86_64 / scalar elsewhere (see `Makefile.common`).  Force the scalar build to verify SIMD is actually winning — when the gap closes, your bottleneck moved elsewhere.

## Build flavors

| Goal | Flags |
|---|---|
| Production perf | `make` (default; `-O2 -DNDEBUG -ffast-math -fomit-frame-pointer`) |
| Profiling (good symbols, near-prod perf) | `make RELEASE_DEBUG_INFO=1` (`-O2 -g`).  Strips later if shipping. |
| Sanitizers | `make CC="clang -fsanitize=address,undefined -O1 -g"` (catches bugs, halves perf) |
| Coverage | `make COVERAGE=1` (`-O0 -g --coverage`).  Don't profile this — coverage instrumentation overhead is ~3× and not representative. |
| Debug stepping | `make DEBUG=1` (`-O0 -g`) |

## Cycle / instruction counts

The core is **event-driven, not cycle-accurate** (`docs/source-layout.md` covers the rationale).  `JaguarExecuteNew` runs the 68K to the next event, then GPU, then fires callbacks.  Don't expect cycle-counter results to match real hardware — measure wall-clock instead.

If you do need cycle-level inspection:

```bash
# Linux: cycles + instructions per loop iteration
perf stat -e cycles,instructions,branches,branch-misses ./test/tools/test_benchmark ./virtualjaguar_libretro.so test/roms/yarc.j64 600

# macOS: Instruments has a "CPU Counters" template
xcrun xctrace record --template "CPU Counters" --launch -- ./test/tools/test_benchmark ...
```

## Regression triage

If `make benchmark` shows a regression after your change:

1. **Run twice** — check for noise.  Same-host runs typically vary <2%.  >5% delta is real signal.
2. **Bisect by commit**: `git bisect start HEAD <known-good-commit>`, mark good/bad with `make benchmark` results until you isolate the offender.
3. **Check both blitters** (`BENCH_BLITTER=fast` vs `accurate`) — sometimes a regression only shows on one path.
4. **Profile, don't guess** — the bottleneck is rarely where you'd expect on this codebase.

## See also

- [`CLAUDE.md`](../CLAUDE.md) — hardware model + repo layout
- [`docs/source-layout.md`](source-layout.md) — file-by-file source tour
- [`docs/emulation-bug-hunt-todos.md`](emulation-bug-hunt-todos.md) — known performance / accuracy follow-ups
- [`test/tools/test_benchmark.c`](../test/tools/test_benchmark.c) — the harness itself
