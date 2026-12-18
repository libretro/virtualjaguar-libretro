# Instruction trace with stall gaps

**Status:** diagnostics, not behaviour.  The trace records what the GPU and
DSP executed and what the existing timing model charged for each
instruction.  It does not schedule, charge or serialize anything.  With the
trace off, emulation is bit-identical to a core without it (issue #1323).

The trace writes one CSV row per executed RISC instruction for a window of
frames: where it ran, what it was, how many cycles it took, and how many of
those were a wait, broken down by cause.  Use it to find the instruction
that stalls in a hot loop, not only the loop.

## Turning it on

### Core option (frontends)

| Option | Values | Meaning |
|---|---|---|
| `virtualjaguar_instr_trace` | `disabled` (default), `gpu`, `dsp`, `both` | Which processor to trace |
| `virtualjaguar_instr_trace_frames` | `1` (default), `2`, `5`, `10`, `30`, `60` | Frames to record |

Recording starts at the next frame and stops after the chosen number of
frames.  The file is `virtualjaguar-instr-trace.csv` in the save directory,
or the system directory if the frontend gives no save directory.  If it
gives neither (or the path would be too long), the core logs a warning and
records nothing.  Each new
window replaces the file.  For another window, set the option to Off and
then on again.

While the window runs, rows go to `FILE.part`.  The core renames it to
`FILE` only after every row is written and the file is closed without an
error, so a file at `FILE` is always a whole trace.  If the trace stops
before its window ends (the option is turned off or changed, or the game
is unloaded), the rows so far stay at `FILE.part`, nothing is left at
`FILE`, and the core logs `[itrace] trace to FILE stopped before its
window ended ...` instead of `wrote N instructions`.  A path that exists and
is not a plain file (`/dev/null`, a FIFO, a symlink) is written in place
instead, with no `.part` and no rename.  `FILE.part` itself is always
created new: whatever is at that name first (an earlier partial trace, or
a link) is removed as a name, never written through.

### Environment (scripts)

The environment takes precedence over the option, and can pick the window:

| Variable | Meaning |
|---|---|
| `VJ_INSTR_TRACE=FILE` | Write the trace to `FILE` (turns tracing on). A `FILE` of 1024 bytes or more is refused with an error and nothing is recorded; the option's default file is not used instead |
| `VJ_INSTR_TRACE_CPU` | `gpu`, `dsp` or `both` (default: the option, else `both`) |
| `VJ_INSTR_TRACE_FRAMES` | `START:COUNT` (frame 1 is the first frame after the game loads) or `COUNT` (from the next frame) |
| `VJ_INSTR_TRACE_MAX` | Row cap (default 1,000,000) |
| `VJ_INSTR_TRACE_PLAIN_ONLY=1` | Refuse a `FILE` that exists and is not a plain file instead of writing it in place. `FILE` itself is then never opened: the rows go to a new `FILE.part` that is renamed over it, so a link put at `FILE` after a check is replaced, not written through. `vjbench` sets it |

### Headless benchmark (`vjbench`)

```sh
test/tools/vjbench ./virtualjaguar_libretro.so game.j64 \
    --warmup 300 --frames 60 \
    --option virtualjaguar_gpu_pipeline_timing=enabled \
    --instr-trace gpu.csv --instr-trace-cpu gpu
```

| Flag | Meaning |
|---|---|
| `--instr-trace FILE` | Write the trace to `FILE`, a plain file or a new one (at most 1023 bytes; the run fails if the core writes no whole trace there). Neither `FILE` nor `FILE.part` may be the core, the ROM, the `--load-state` file, the `--out` file or the bus profile, in any spelling; such a path is refused before anything is removed |
| `--instr-trace-cpu C` | `gpu`, `dsp` or `both` (default `both`) |
| `--instr-trace-frames S:N` | `N` frames from frame `S` (default: the first measured frame, `warmup+1:1`). The window must end by the run's last frame, `warmup + frames`; one that ends later is refused |

The JSON report then has `"instr_trace":{"file":...,"cpu":...,"frames":"S:N","rows":N}`.
`vjbench` sets the trace only through these flags: it clears any
`VJ_INSTR_TRACE`, `VJ_INSTR_TRACE_CPU`, `VJ_INSTR_TRACE_FRAMES` or
`VJ_INSTR_TRACE_PLAIN_ONLY` it inherits before the core loads, so an
exported path can never reach the core without the checks above.
`vjbench` sets `virtualjaguar_dram_timing=measured` by default, so the
`mem` column is filled there.

The core logs `[itrace] recording ...` when the window starts and
`[itrace] wrote N instructions (GPU a, DSP b) to FILE` when it ends.  If
the file stops taking data (a full disk, say), the trace stops at the end
of that frame and logs `[itrace] writing FILE failed: the trace is
incomplete (N instructions recorded, ...; M known written, to FILE.part)`
instead.  `M` counts only the rows of writes that succeeded.  The partial
trace stays at `FILE.part` and nothing is left at `FILE`, so `vjbench`
fails the run.  A file that cannot even take its header is refused up
front, like one that cannot be opened.

## The reasons need the timing model

The wait breakdown comes from the existing pipeline stall counters
([`risc-pipeline-counters.md`](risc-pipeline-counters.md)).  The trace reads
how far each counter moved across the instruction, so it reuses the model's
classification.  It has no timing model of its own.

- **GPU/DSP Pipeline Timing** (`virtualjaguar_gpu_pipeline_timing`) must be
  on for `score`, `raw`, `port`, `flags`, `extra` and `branch`.
- **DRAM Timing** (`virtualjaguar_dram_timing` = `enabled` or `measured`)
  must be on for `mem`.
- With both off, every row shows the plain cycle count from the opcode
  table, and `wait` is 0.

## Columns

| Column | Meaning |
|---|---|
| `cpu` | `gpu` or `dsp` |
| `frame` | Frame number (1 = first frame after the game loads) |
| `vc` | TOM's VC register when the instruction ran (half-lines, raw, field bit included) |
| `clock` | Cycles this processor has been charged since the window started, before this instruction |
| `pc` | Address of the instruction (hex) |
| `opcode` | Instruction word (hex) |
| `disasm` | Disassembly (shared with the GDB stub); `movei` shows the immediate it ran, even when `rn` differs (an external load's late write-back landed on the same register) |
| `next_pc` | PC after the instruction; differs from `pc+2` on a taken branch (`movei`: `pc+6`) |
| `rn` | Value of the destination register (`Rn`) after the instruction |
| `cycles` | `base + wait` |
| `base` | Cycles from the opcode table (DSP with pipeline timing on: 1 issue cycle) |
| `wait` | Cycles the instruction waited: the model's core stall plus bus stall, as charged (see below) |
| `reason` | Non-zero parts below, joined with `+`, or `-` |
| `score` | Scoreboard: reads a register whose load or divide result has not arrived yet |
| `raw` | Reads the register the previous instruction wrote (ALU result-use interlock) |
| `port` | Register write-back port conflict |
| `flags` | Flag-dependent instruction right after a flag setter |
| `extra` | Fixed issue extras: `movei` +2, indexed load +2, indexed store +1 |
| `mem` | External bus and memory wait (DRAM, ROM, other chip's RAM), less any scoreboard wait already in `score` |
| `branch` | On a `jump`/`jr`: the delay-slot instruction and the pipeline refill |
| `other` | Anything else the model charged (for example the local-RAM load engine being busy) |

The eight part columns add up to `wait`.  Every cycle column (`clock`,
`cycles`, `base`, `wait` and the parts) is in the processor's own cycles,
as the execution loop charged them against its time slice.  At the stock
RISC clock scale a bus or memory wait costs the same number of system
clocks and processor cycles.  At another scale the loop rescales that
wall-time wait into processor cycles (twice as many at 200%), and the
trace shows the rescaled value: `mem`, and the part of `score` that waited
on an external load's data, are split from it in the same proportion.

Rows are written in execution
order per processor.  When both processors are traced, GPU and DSP rows of
one frame are interleaved in the order the emulator ran them, which is in
slices, not cycle by cycle.  Use `clock` and `vc` to line them up.

## Limits

- **No 68000 trace.**  Only the GPU and the DSP are traced.  The 68000
  runs in the UAE interpreter, which has no pipeline stall counters to
  read a "why" from; its waits come from the bus arbiter instead.  A 68000
  trace with the same columns is a follow-up (tracked under epic #1315),
  not part of issue #1323.
- **The window is set in frames, not cycles.**  To look at a cycle range,
  trace the frames that hold it and filter the rows on `clock` (the
  processor's charged cycles since the window started) or `vc`.  An
  in-core cycle window would only save file space, since the frames
  around it run either way; it is a follow-up (epic #1315).
- **A window that never opens** (the game is unloaded before its first
  frame) leaves a file with the header and no rows.  `vjbench` refuses
  such a window up front.
- **The delay slot has no row of its own.**  The emulator runs a taken
  branch's delay-slot instruction inside the branch, so its cost is in the
  branch row's `branch` column.
- **DSP without pipeline timing or DRAM timing** runs the DSP's untimed loop
  (the same loop the GDB stub uses, or a copy with the trace hook alone in
  a core built without the GDB hook).  Rows there show the opcode table
  cost and no waits.
- **Idle skip is off** for the traced processor while the window runs, so
  idle loops show every iteration.  This makes the traced frames slower to
  emulate, but not different.
- **Run-ahead** re-runs frames.  Re-run instructions are recorded again.
  Turn run-ahead off while tracing.
- **A GPU or DSP reset during the window** zeroes the counters.  The
  instruction right after the reset may show the wrong reason.
- **Row cap.**  The trace stops at 1,000,000 rows (about 100 bytes each)
  unless `VJ_INSTR_TRACE_MAX` says otherwise, and logs a lower bound on
  how many instructions were left out: only those of the execution slice
  that hit the cap are counted, since the loops stop calling the trace at
  their next slice.  A busy GPU can fill this in 3 frames.
- **Disassembly quirk.**  The shared disassembler shows `moveq #0` as
  `moveq #32`.  The `opcode` column is correct.

## Cost when off

The GPU and DSP execution loops read one flag per slice and test a local
copy per instruction, so the off path is one predictable branch.  The DSP
dispatcher tests one more flag per slice.  Frame hashes (video and audio)
of `yarc.j64` and `jagniccc.j64` over 600 frames are identical to a core
without the trace, with default options and with pipeline and DRAM timing
on, whether the trace is off or on.

## Tests

- `test/test_instr_trace` tests the module alone: window, cap, reasons,
  counter reset, CSV format.
- `test/test_instr_trace_core` runs small GPU and DSP programs on a
  `TEST_EXPORTS=1` core.  It checks that the part columns match the
  counters, and that tracing does not change results.
- `test/tools/vjbench_test.sh` checks the `vjbench` flags and the JSON key.

`make TEST_EXPORTS=1 test` runs all three.
