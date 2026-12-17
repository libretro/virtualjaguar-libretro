# Performance Adviser

The Performance Adviser answers a homebrew developer's question "what slows
my game down?" (issue #1308).  Over a stretch of fields it sums up where the
time went, per processor, and then gives a short ranked list of hints.  Each
hint has a cost per field, an estimated saving, the rule that fired, and a
reference.

It is a diagnostic.  It only reads counters the core already keeps.  With
the adviser on or off, the emulation, its video and audio output and its
determinism do not change (see [Testing](#testing)).  It is off by default.

Source: `src/core/perf_advisor.{c,h}`, wired in `libretro.c`.

## Turning it on

| Core option | Values | Default |
|---|---|---|
| `virtualjaguar_advisor` (Performance Adviser (Developers), Diagnostics) | `disabled`, `log`, `json`, `both` | `disabled` |
| `virtualjaguar_advisor_interval` (Performance Adviser Report Interval) | `60`, `120`, `300`, `600`, `1800` fields | `300` |

- `log` writes each report to the frontend log as `[adviser] ...` lines, at
  INFO level.
- `json` writes one JSON object per report, one per line (JSON Lines), to
  `virtualjaguar-advisor.jsonl` in the save directory (or the system
  directory if there is no save directory).  The file is truncated when the
  adviser starts.
- `both` does both.

For the full report also set:

- **DRAM Timing** (`virtualjaguar_dram_timing`) to `measured` (or
  `enabled`).  The bus shares, the 68000's bus wait and the GPU/DSP external
  access counts come from the [bus profiler](bus-profiler.md), and it reads
  zero without DRAM Timing.  Without it the report sets
  `"bus_measured":false` and says so in the log.  The blitter's share
  needs `measured`: only there does the model bill blits to the bus as they
  run.  Under `enabled` it reads 0 with `"blit_hold_measured":false` (the
  log says `blitter n/m`).
- **GPU/DSP Pipeline Timing** (`virtualjaguar_gpu_pipeline_timing`) to
  `enabled` for the stall breakdown.  Without it the stalls read
  `null` / "not measured".  Note that this option changes the emulation's
  timing (that is what it is for), so its numbers are not those of a run
  without it.

The adviser keeps the bus profiler running in a quiet mode while it is on.
The profiler's own option and output are unchanged by this.

### Environment (headless runs)

| Variable | Effect |
|---|---|
| `VJ_ADVISOR=<path>` | Turns the JSON output on and writes it to `<path>` |
| `VJ_ADVISOR_EVERY=<n>` | Report interval in fields; overrides the option |
| `VJ_ADVISOR_SKIP=<n>` | Fields ignored before the first report starts (warm-up) |

### vjbench

`test/tools/vjbench ... --advisor` adds an `advisor` object to the
benchmark JSON: the adviser's report on exactly the measured frames
(`VJ_ADVISOR_SKIP` = `--warmup`, `VJ_ADVISOR_EVERY` = `--frames`).  See
[`headless-benchmark.md`](headless-benchmark.md).

```sh
test/tools/vjbench ./virtualjaguar_libretro.so game.j64 \
    --warmup 300 --frames 600 --advisor \
    --option virtualjaguar_gpu_pipeline_timing=enabled --out game.json
```

## What it measures

A *field* is one `retro_run` (one video field: 1/60 s NTSC, 1/50 s PAL).
Every number is an average per field over the report's window.

| Measure | Source |
|---|---|
| Bus-holder shares: OP, blitter, GPU, DSP, 68000, refresh, idle | Bus profiler (`op_hold`, `blit_hold`, `gpu_bus`, `dsp_bus`, `refresh_hold`), 68000 = bus accesses x 8 system clocks + its wait states. The blitter's is what the model billed (`blit_hold`, after its one-field cap), only under DRAM Timing `measured`, else 0. Idle = 100 minus the rest, clamped at 0. If the shares add up to more than 100 the report sets `oversubscribed` (the profiler's tallies overlap, see [`bus-profiler.md`](bus-profiler.md)). |
| 68000 instructions per field | A count in the 68000 instruction hook |
| 68000 bus wait | `m68k_stalled` + its wait states, as a share of the field |
| 68000 stopped | Share of halflines on which the 68000 was in STOP |
| GPU/DSP instructions per field | The cores' instruction counters, read through `GPUGetPipeCounters()` / `DSPGetPipeCounters()` |
| GPU delay slots per field | The part of the GPU count that ran as an inline jump/jr delay slot |
| GPU/DSP running | Share of halflines on which it was running |
| GPU/DSP external loads/stores | Bus profiler counts and clocks for `gpu_bus` / `dsp_bus` (needs DRAM or Pipeline Timing; `null` otherwise) |
| Stalls by cause | Pipeline counters (see [`risc-pipeline-counters.md`](risc-pipeline-counters.md)): `score`, `raw`, `port`, `flags`, `extra`, and `other` = the unclassified rest (memory access waits and branch delay-slot and refill ticks) |
| Blits per field, clocks per blit | Counted at each blit launch, with the clocks from the blitter bus-time model |
| Blit setup | Writes to blitter registers per blit, by master, times an estimated cost per write (below) |
| OP objects per line | Objects the Object Processor fetched from its list (every type: bitmap, scaled, GPU, branch, stop) divided by the lines it walked the list on (one list pass per line, blanking-line passes included), counted in `OPProcessList()` while the adviser runs |
| Fields per second | `1000 / field_ms`, from the average field length |
| fps while the picture changes | New pictures per second: the fields whose picture differs from the one before, over the fields whose on-screen picture is known, times fields per second.  The picture-changed signal is a 32-bit FNV-1a hash of the picture the core hands the frontend (`videoBuffer`, presented width x height), taken in `retro_run` just before `video_cb` while the adviser runs.  A field that frameskip did not render is on screen with the picture before it (the frontend repeats it), so it counts as a field with no new picture: a game that draws every other field reads half the field rate with or without frameskip.  A field whose video the frontend discards (run-ahead, fast-forward) is not on screen and is left out.  With no picture in the whole window, `fps` is the field rate and `fps_source` says `field_rate`.  Same definition as `vjbench`'s `game_fps` (a game that draws at 30 fps on a 60 Hz console reads about 30) |
| ms per field per processor | Run time = running share x field time; bus time and stall time from the clocks above |

### Setup cost estimates

The start overhead of a blit is estimated from the blitter register writes
before it.  These costs per write come from this core's model.  They are
not JTRM figures:

| Master | Clocks per write | Why |
|---|---|---|
| 68000 | 8 per 16-bit or 8-bit write | One 68000 bus cycle is 4 CPU clocks = 8 system clocks |
| GPU | 2 per 32-bit or 8-bit write | The blitter is on TOM's local bus; the core's GPU local load/store engine takes one op per 2 ticks |
| DSP | 5 per 32-bit or 8-bit write | A split 16-bit transfer on JERRY's interface in the core's model: 2 + 1 pause + 2 |

A write is counted once per access the master makes: a byte write
(`storeb`, `move.b`) is one, a 68000 word is one and a 68000 long is two
(two bus cycles).  A GPU/DSP long reaches the blitter as two words and is
counted once, on its high word; a lone GPU/DSP `storew` to the low word
of a register is therefore not counted.

`overhead_pct` = setup clocks / (setup clocks + blit clocks).

## Hints

Each rule is a simple threshold on the numbers above.  The thresholds are
`#define`s at the top of `src/core/perf_advisor.c`; change this table with
them.  Hints are ranked by cost per field, highest first.

| id | Fires when | Cost | Saving | Reference |
|---|---|---|---|---|
| `m68k_bus_wait` | The 68000 waited > 40% of the field for the bus and was stopped < 10% of it | Its bus wait | Its own bus time (upper bound) | [`jtrm-clocks-timing.md`](jtrm-clocks-timing.md) Bus Priority (the 68000 is the lowest-priority master); MC68000 STOP |
| `blit_batch` | >= 32 blits per field and (< 200 clocks per blit, or setup >= 20% of each blit) | Setup clocks | Setup clocks (upper bound) | [`jtrm-blitter.md`](jtrm-blitter.md) B_COUNT inner/outer loop (JTRM Rev 8 p.75), A1_STEP/A2_STEP |
| `gpu_data_hazards`, `dsp_data_hazards` | RAW + scoreboard stalls > 10% of that core's ticks (Pipeline Timing only) | Those stalls | Those stalls (upper bound) | [`risc-pipeline-counters.md`](risc-pipeline-counters.md); score-boarding JTRM Rev 8 pp.35-37 as cited in `src/tom/gpu.c` |
| `gpu_flags_interlock`, `dsp_flags_interlock` | Flags-interlock stalls > 5% of that core's ticks (Pipeline Timing only) | Those stalls | Those stalls (upper bound) | [`risc-pipeline-counters.md`](risc-pipeline-counters.md) |
| `gpu_external_loads`, `dsp_external_loads` | External loads/stores took > 10% of the field | Their clocks | Their clocks (upper bound) | [`jtrm-gpu-dsp.md`](jtrm-gpu-dsp.md) local RAM and LOAD/STORE; [`bus-profiler.md`](bus-profiler.md) |
| `gpu_blit_wait` | The GPU waited for running blits > 10% of the field | That wait | That wait (upper bound) | [`bus-profiler.md`](bus-profiler.md) `blit_gpu_wait` |
| `op_bus` | The Object Processor held the bus > 35% of the field | Its hold | Not estimated: it depends on the display list | [`jtrm-object-processor.md`](jtrm-object-processor.md) |

Every estimated saving is an upper bound (`"saving_kind":"upper_bound"`):
what the field would gain if that cost went away completely.  It is not a
promise.  `op_bus` is the one hint with no estimate
(`"saving_kind":"not_estimated"`, `saving_ms_per_field` 0, `(not estimated)`
in the log): what a shorter display list saves depends on the list, and the
adviser does not model that, so read its 0 as "unknown", not "free".
For `m68k_bus_wait` in particular, the saving is the 68000's own bus time.
This core's model does not credit that time to the other masters, so check
the gain on hardware.

## Log output

```text
[adviser] 120 fields of 16.65 ms: bus OP 14.2% blitter 8.1% GPU 1.3% DSP 0.0% 68K 2.9% refresh 0.8% idle 72.8%
[adviser] 68K 225 insn/field, bus wait 24.8%, stopped 90.5%
[adviser] GPU 176831 insn/field, running 99.9%, 226 ext loads/stores/field, stalls 74.6% (score 2934 raw 249 port 220 flags 63 extra 620 other 353143 ticks/field)
[adviser] DSP 0 insn/field, running 0.0%, 0 ext loads/stores/field, stalls not measured
[adviser] blitter 11.9 blits/field, 2993 clks/blit, 10.0 setup writes/blit (0.7% of each blit)
[adviser] OP 8.63 objects/line over 241 lines/field (2081 objects/field)
[adviser] game 56.25 fps while the picture changes (new picture on 281 of 300 fields at 60.05 fields/s)
[adviser] ms/field: 68K run 1.58 wait 4.13 | GPU run 16.63 bus 1.44 stall 13.43 | DSP run 0.00 bus 0.00 stall n/m | blitter 1.34 | OP 2.36
[adviser] no hints: no rule fired
```

When rules fire, each hint is one more line with its rank, cost, saving,
rule, advice and reference.

## JSON schema

One object per line.  Numbers are written without locale effects.  A value
that was not measured is `null`.

| Key | Meaning |
|---|---|
| `report` | Report number, from 0 |
| `first_frame` | Adviser field number of the window's first field |
| `frames` | Fields in the window |
| `partial` | `true` for a last report written at unload with fewer fields than the interval |
| `bus_measured` | DRAM Timing was on for every field |
| `blit_hold_measured` | DRAM Timing was `measured` for every field, so `bus_share_pct.blitter` is the billed blitter hold (otherwise it is 0) |
| `field_clks`, `field_ms` | Average system clocks and milliseconds per field |
| `game` | `fps` (new pictures per second), `fps_source` (`picture`, or `field_rate` when no field had a picture), `fields_per_second`, `new_pictures` (fields whose picture changed), `picture_fields` (fields whose on-screen picture is known: rendered, or repeated by frameskip) |
| `bus_share_pct` | `op`, `blitter`, `gpu`, `dsp`, `m68k`, `refresh`, `idle`, % of the field |
| `oversubscribed` | The shares added up to more than 100 |
| `m68k` | `insns_per_field`, `bus_wait_pct`, `stopped_pct`, `bus_clks_per_field` |
| `gpu`, `dsp` | `insns_per_field`, `delay_slots_per_field`, `running_pct`, `ext_per_field`, `ext_clks_per_field`, (GPU) `blit_wait_clks_per_field`, `stalls_measured`, `stalls` |
| `gpu.stalls`, `dsp.stalls` | `null`, or `ticks_per_field`, `stall_pct`, `per_field` {`score`, `raw`, `port`, `flags`, `extra`, `other`}, `top_raw_op`, `top_score_op` (opcode names or `null`) |
| `blitter` | `blits_per_field`, `clks_per_blit`, `setup_writes_per_blit`, `setup_clks_per_field`, `overhead_pct` |
| `op` | `lines_per_field` (OP list passes), `objects_per_field`, `objects_per_line` |
| `ms_per_field` | `field`, `m68k_run`, `m68k_bus_wait`, `gpu_run`, `gpu_bus`, `gpu_stall`, `dsp_run`, `dsp_bus`, `dsp_stall`, `blitter`, `op` |
| `hints` | Array, highest cost first: `rank`, `id`, `processor`, `cost_clks_per_field`, `cost_ms_per_field`, `saving_clks_per_field`, `saving_ms_per_field`, `saving_kind` (`upper_bound` or `not_estimated`), `rule` (the measured values against the thresholds), `advice`, `ref` |

## Reading the numbers

- **The numbers are this core's model, not a logic-analyser capture.**  Use
  them to compare builds of your game with each other, then confirm on
  hardware.
- **GPU instructions can exceed clocks.**  With Pipeline Timing off the core
  runs an inline jump/jr delay slot without charging it a cycle, so a tight
  `jr` loop can count about two instructions per clock.
  `delay_slots_per_field` shows how many of the instructions were delay
  slots.  The DSP count includes its delay slots without splitting them
  out (`delay_slots_per_field` is 0 for the DSP).
- **A busy-waiting RISC shows as running 100%.**  A GPU or DSP that spins in
  a polling loop is running as far as the adviser can tell.  A large
  `other` stall share under Pipeline Timing often means branch refill ticks
  from such a loop.
- **The RISC instruction counts include idle-loop fast-forward.**  With
  RISC Idle-Loop Fast-Forward on, skipped loop iterations still count,
  and so do their delay slots in `delay_slots_per_field`.

## Counters in normal builds

`GPUGetPipeCounters()` and `DSPGetPipeCounters()` (declared in
`src/tom/gpu.h` and `src/jerry/dsp.h`, struct in
`src/core/risc_pipe_counters.h`) copy the RISC counters in any build.  A
read changes nothing.  Before, they were only reachable through the
`TEST_EXPORTS` ABI.

## Limits

- External loads and stores are one count, not split into loads and stores.
  They are counted only with DRAM Timing or Pipeline Timing on.
- 68000 bus accesses are counted only with DRAM Timing on.
- The blit setup costs and every saving are estimates (see above).
- `fps` counts changed pictures.  A game that redraws an identical picture
  reads as not changing, and frameskip leaves its skipped fields out.  The
  picture hash costs one pass over the presented pixels per field, host
  time only, while the adviser is on.
- `objects_per_line` counts list objects fetched, not pixels drawn: a
  bitmap object outside the current line still counts (the OP fetched it).
- If the bus profiler has no frame for a field, the field length falls back
  to the core's nominal field rate (about 1/60 s NTSC, 1/50 s PAL).
- No JTRM PDFs were at hand when this was written.  The hardware references
  point to the `docs/jtrm-*.md` notes and were checked against them, not
  against the PDFs.

## Testing

- `test/test_perf_advisor.c` (`make TEST_EXPORTS=1 test/test_perf_advisor`)
  feeds synthetic fields and checks the arithmetic, the rules, warm-up skip,
  counter wrap and reset, the partial report and the JSON format.
- `test/tools/vjbench_test.sh` runs `vjbench --advisor` on
  `test/roms/yarc.j64`.  It checks the report covers exactly the measured
  frames and that every other emulated number is the same as without the
  adviser.
