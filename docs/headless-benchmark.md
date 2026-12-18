# Headless benchmark (`vjbench`)

`test/tools/vjbench` boots a ROM with no window and no sound device,
optionally plays a scripted input sequence, runs a fixed number of frames and
prints **one JSON object**: how fast the game itself runs, where the emulated
bus time goes, and what the run cost the host.  It is meant for CI: one run
per game, one object per run, the same schema every time.

It is built on the shared test harness (`test/harness/`) and reads the bus
numbers from the bus profiler ([`bus-profiler.md`](bus-profiler.md)).

## Build and run

```sh
make -j4                        # the core (a plain build is enough)
make test/tools/vjbench         # the tool

test/tools/vjbench ./virtualjaguar_libretro.so test/roms/yarc.j64 \
    --warmup 120 --frames 300 \
    --press 150:b:5 --press 200:right:30 \
    --out yarc.json
```

The tool needs only the public libretro API, so it works with the shipped
core and with a `TEST_EXPORTS=1` core alike.

| Argument | Meaning |
|---|---|
| `core` `rom` | Positional: the core library, then the ROM |
| `--frames N` | Frames to measure (default 300) |
| `--warmup N` | Frames to run first, unmeasured (default 60) |
| `--out FILE` | Write the JSON to `FILE` instead of stdout |
| `--press FRAME:BUTTON[:HOLD]` | Hold `BUTTON` from `FRAME` for `HOLD` frames (default 10).  Repeatable.  Buttons: `up down left right a b c pause option 0`-`6` |
| `--option KEY=VALUE` | Set a core option.  Repeatable |
| `--load-state FILE` | Restore a save state right after the ROM loads |
| `--bios` | Boot through the BIOS instead of HLE |
| `--system-dir DIR` | Where the BIOS is looked up (default `/tmp`) |
| `--timeline-frame N` | Record the [bus ownership timeline](bus-timeline.md) of run frame `N` (numbered like `--press`).  Needs `--timeline-csv` and/or `--timeline-json` |
| `--timeline-csv FILE` | Write that frame's timeline as CSV.  `FILE` is replaced only when the run succeeds |
| `--timeline-json FILE` | Write that frame's timeline as JSON.  `FILE` is replaced only when the run succeeds |
| `--timeline-lines A:B` | Record only scanlines `A` to `B` of that frame (default all) |
| `--hotspots N` | Also run the core's hot-spot profiler and add its report, with the top `N` (1-64) addresses per processor, as `hotspots` (see below) |
| `--instr-trace FILE` | Also write a GPU/DSP instruction trace to `FILE` ([`instruction-trace.md`](instruction-trace.md)); the JSON gains an `instr_trace` object with the row count. An inherited `VJ_INSTR_TRACE*` is cleared, and `--option virtualjaguar_instr_trace=` anything but `disabled` (its off value) is refused without it, so this flag is the only way to turn the trace on here |
| `--instr-trace-cpu C` | `gpu`, `dsp` or `both` (default `both`) |
| `--instr-trace-frames S:N` | Trace `N` frames from frame `S` (default: the first measured frame only) |
| `--bus-trace SPEC` | Also write a per-access bus trace.  `SPEC` is `N[@FRAME][+CLK][,gpudsp[:WINDOW]]` or `N@gpudsp[:WINDOW]`, as in [`bus-profiler.md`](bus-profiler.md#bus-trace); `FRAME` counts like `--press` |
| `--bus-trace-out FILE` | Where the trace goes (default `vjbench-bus-trace.txt` in the current directory, or `$VJ_BUS_TRACE` when that is set).  The file is replaced, and kept after the run.  A path that is also the bus profile (`$VJ_BUS_PROFILE`), the adviser report (`$VJ_ADVISOR`), the hot-spot report (`$VJ_HOTSPOT_PROFILE`), `--out`, `--dump-hw-out`, the core, the ROM, `--load-state` or `--system-dir` is refused (exit 1) before anything is removed, and so is a path that names a directory, a device or anything else that is not a regular file (or a link) |
| `--advisor` | Add the Performance Adviser's report on the measured frames as `advisor` (see below) |
| `--dump-hw N` | Print a hardware-state dump ([`hw-state-dump.md`](hw-state-dump.md)) once frame `N` has run; `0` dumps right after the ROM loads, before the first frame.  Once per run |
| `--dump-hw-format text\|json` | Format of that dump (default `text`) |
| `--dump-hw-out FILE` | Write the dump to `FILE` (default: stderr, so stdout keeps only the JSON report) |

`--press` frame numbers count from the first frame of the run, **warmup
included**: frame 1 is the first frame the core runs.  Every frame number in
the output uses the same numbering, and so does `--dump-hw`: `--dump-hw 60`
dumps the machine as frame 60 left it.

`--dump-hw` only reads: the report, `video_hash` included, is byte-identical
with and without it (the test checks this).  To get the dump the tool answers
the core's private frontend handshake the way the standalone app does and
asks for the debug interface; a run without `--dump-hw` does not answer it,
exactly like RetroArch.

The numbers describe the measured window only.  Pick a warmup that gets the
title past its boot and loading screens (or start from `--load-state`), or
the window measures those instead of the game.

Without `--out`, stdout carries the JSON object and nothing else; the core's
log lines go to stderr.

`--out` through a link: a link to a regular file, or a dangling one, is
written through a temp file renamed beside the file it reaches, so a failed
run leaves that file as it was.  A link to `/dev/stdout`, a FIFO or another
device is written directly at the end, and only if it still reaches the file
checked before the run.  A link to a directory fails (exit 1) before any
report is replaced.

**Exit status:** 0 with the JSON on success.  1 with a message on stderr and
no JSON when the core or the ROM does not load, the run cannot be measured,
or `--dump-hw` cannot be served (a core without the dump, a frame past the
end of the run, an unwritable `--dump-hw-out`).
2 on a usage error: an unknown flag, a flag without its value, a number that
is not a whole number in range, or a third positional argument.  A
`--bus-trace` spec the core refuses gives exit 1 before the run starts.

### DRAM Timing defaults to `measured`

The bus profiler tallies what the bus arbiter charges, and the arbiter
charges nothing unless **DRAM Timing** (`virtualjaguar_dram_timing`) is
`enabled` or `measured`.  So that the bus numbers are not all zero, `vjbench`
sets `virtualjaguar_dram_timing=measured` unless you pass your own
`--option virtualjaguar_dram_timing=...`.  The value in effect is reported as
`dram_timing`.  This is not the core's default, and it changes emulated
timing: the same title can show a different `game_fps` with it `disabled`.
With it `disabled` every `bus` number is 0.

## Output

Example (the command above; line breaks as printed):

```json
{"schema_version":1,
"rom":"yarc.j64","rom_size":1048576,"rom_crc32":"714716b2",
"core_name":"Virtual Jaguar","core_version":"v3.15.0 03a3ca9",
"dram_timing":"measured","bios":false,"load_state":null,
"options":{"virtualjaguar_dram_timing":"measured"},
"input":["150:b:5","200:right:30"],
"warmup_frames":120,"frames":300,"refresh_hz":60.0544,
"unique_frames":289,"game_fps":57.852,"game_frame_runs":289,"game_frame_ms_avg":17.285,"game_frame_ms_worst":33.303,
"video_hash":"2ac692b7b3b77847","timeline_frame":null,
"bus":{"frames":300,"frame_clks_avg":442780.0,
  "share_pct":{"op":14.190,"blitter":8.238,"gpu":2.502,"dsp":0.000,"refresh":0.781,"m68k_wait":1.454},
  "m68k_stalled_pct":23.501,"m68k_stalled_pct_worst":23.841,"m68k_stalled_worst_frame":175,
  "top_holder":"op","worst_line":48,"worst_line_clks":357,"worst_line_frame":121,
  "clks_avg":{"m68k_wait_rom":5204.2,"m68k_wait_dram":1227.2,"m68k_wait_io":7.0,"gpu_bus":11079.2,"dsp_bus":0.0,"op_hold":62832.0,"refresh_hold":3459.2,"risc_hold":1292.8,"blit_hold":36476.9,"blit_gpu_wait":31084.7,"m68k_stalled":104056.4},
  "clks_max":{"m68k_wait_rom":5310,"m68k_wait_dram":1276,"m68k_wait_io":7,"gpu_bus":12858,"dsp_bus":0,"op_hold":62832,"refresh_hold":3462,"risc_hold":1505,"blit_hold":37386,"blit_gpu_wait":32474,"m68k_stalled":105562},
  "count":{"m68k_wait_rom":132306,"m68k_wait_dram":90609,"m68k_wait_io":600,"gpu_bus":86428,"dsp_bus":0,"op_hold":72300,"refresh_hold":345922,"risc_hold":4025,"blit_hold":2384,"blit_gpu_wait":1138,"m68k_stalled":237670},
  "events":{"dram_row_hits":11247567,"dram_page_misses":232441,"refresh_cycles":345922,"m68k_handovers":476010},"dram_page_miss_pct":2.025},
"bus_trace":null,
"host":{"deterministic":false,"retro_run_ms_avg":5.175,"retro_run_ms_p50":5.129,"retro_run_ms_p95":5.343,"retro_run_ms_worst":10.974,"host_fps":193.2}}
```

### What is deterministic

Everything **outside `host`** is produced by the emulation alone.  The same
core build, ROM, options and input script give the same bytes on every run
and every machine, so those numbers can be compared across CI runners and
stored as baselines.  `host` is always the last member of the object, so a
consumer that wants a stable artifact can drop it.

Everything **inside `host`** is wall-clock time on the machine that ran the
benchmark.  It changes from run to run.

A different core build can change the emulated numbers: that is the point of
tracking them.  `core_version` says which build produced a result.

### Schema (`schema_version` 1)

Identity and configuration:

| Key | Type | Meaning |
|---|---|---|
| `schema_version` | integer | 1.  Raised when a key is removed or changes meaning; new keys may be added without raising it |
| `rom` | string | File name of the ROM, without its directory |
| `rom_size` | integer | Size of the ROM file in bytes |
| `rom_crc32` | string | CRC-32 of the ROM file, 8 lower-case hex digits |
| `core_name`, `core_version` | string | From the core's `retro_get_system_info` (version and git revision) |
| `dram_timing` | string | Value of `virtualjaguar_dram_timing` in effect (see above) |
| `bios` | boolean | `true` when `--bios` was given |
| `load_state` | string or null | File name of the `--load-state` file |
| `options` | object | Every core option the run set, the `dram_timing` default included |
| `input` | array of strings | The `--press` arguments, as given and in order |
| `warmup_frames` | integer | Frames run before measuring |
| `frames` | integer | Frames measured |
| `timeline_frame` | integer or null | The `--timeline-frame` frame, or `null`.  Recording the timeline changes no other key |

Game speed, from the video output of the measured frames:

| Key | Type | Meaning |
|---|---|---|
| `refresh_hz` | number | The core's refresh rate (its A/V info): emulated frames per second of emulated time |
| `unique_frames` | integer | Measured frames whose picture differs from the frame before.  The first measured frame is compared with the last warmup frame (with `--warmup 0` it has no predecessor and counts as new); a frame the core repeats counts as identical |
| `game_fps` | number | `unique_frames / (frames / refresh_hz)`: new pictures per emulated second |
| `game_frame_runs` | integer | Runs of identical consecutive frames in the measured window.  A run that crosses either end of the window is counted with the part inside it |
| `game_frame_ms_avg` | number | Average run length, in ms at `refresh_hz`: `frames / game_frame_runs * 1000 / refresh_hz` |
| `game_frame_ms_worst` | number | Longest run, in ms at `refresh_hz`: the longest the screen went without changing |
| `video_hash` | string | 64-bit FNV-1a (offset basis `0xcbf29ce484222325`, one byte per step), 16 lower-case hex digits, over the pixels of every picture the core presented in the run, **warmup included**, in order.  Per picture: width and height as 4 little-endian bytes each, then each visible pixel's blue, green and red bytes in that order (XRGB8888 low byte first, the X byte skipped), rows top to bottom, pixels left to right.  A frame the core repeats (a duped frame) adds nothing.  Two runs with the same `video_hash` showed the same pictures; use it to prove that a tool or a change left the emulation alone |

A game that renders at 30 fps on a 60 Hz console reads `game_fps` near 30 and
`game_frame_ms_avg` near 33.3.  A static screen reads `game_fps` 0 and a
frame time as long as the window.  A pause or a title screen is not slowdown;
script the input so the window covers gameplay.

`bus`, from the bus profiler's per-frame records for the measured frames
(warmup frames are left out).  A *clock* is one system clock (26.59 MHz
NTSC); percentages are of all system clocks in the window:

| Key | Type | Meaning |
|---|---|---|
| `frames` | integer | Profiler frames aggregated; equals the top-level `frames` |
| `frame_clks_avg` | number | Average system clocks per frame |
| `share_pct.op` | number | Object processor holding the bus (`op_hold`) |
| `share_pct.blitter` | number | Blits holding the 68000 off the bus (`blit_hold`) |
| `share_pct.gpu` | number | GPU external (main bus) accesses (`gpu_bus`) |
| `share_pct.dsp` | number | DSP external (main bus) accesses (`dsp_bus`) |
| `share_pct.refresh` | number | DRAM refresh (`refresh_hold`) |
| `share_pct.m68k_wait` | number | The 68000's own wait states: `m68k_wait_rom + m68k_wait_dram + m68k_wait_io` |
| `m68k_stalled_pct` | number | Share of the window the 68000 spent stalled, held off the bus by the other masters |
| `m68k_stalled_pct_worst` | number | The same share in the worst single frame |
| `m68k_stalled_worst_frame` | integer | Frame number of that frame (first such frame; same numbering as `--press`) |
| `top_holder` | string or null | Largest of `op`, `refresh`, `risc`, `blitter` over the window; `null` when all are 0 |
| `worst_line`, `worst_line_clks` | integer | Scanline with the most OP + refresh + RISC hold in any measured frame, and that hold in clocks |
| `worst_line_frame` | integer | Frame number where `worst_line` was seen |
| `clks_avg` | object | Average clocks per frame for each profiler category |
| `clks_max` | object | Largest single-frame clocks for each category |
| `count` | object | Events behind each category, summed over the window (accesses that waited or were charged, refresh cycles, blits, stalls).  For `op_hold` and `risc_hold` it is the halflines that carried a charge; a blit the debt cap billed nothing for is not counted |
| `events` | object or null | The profiler's event counters summed over the window: `dram_row_hits`, `dram_page_misses`, `refresh_cycles`, `m68k_handovers` ([`bus-profiler.md`](bus-profiler.md#event-counters) defines them and their limits).  `null` with a core that has none |
| `dram_page_miss_pct` | number or null | `dram_page_misses` as a share of `dram_row_hits + dram_page_misses`; `null` when `events` is |

The categories in `clks_avg`, `clks_max` and `count` are the profiler's:
`m68k_wait_rom`, `m68k_wait_dram`, `m68k_wait_io`, `gpu_bus`, `dsp_bus`,
`op_hold`, `refresh_hold`, `risc_hold`, `blit_hold`, `blit_gpu_wait`,
`m68k_stalled`.  [`bus-profiler.md`](bus-profiler.md) defines each one.

The `share_pct` values are separate tallies, not slices of one pie: they do
not add up to 100, and some overlap (GPU and DSP traffic is partly billed to
the 68000 as `risc_hold`).  Holds are charged when they happen and paid by
the 68000 a little later, so `m68k_stalled_pct` need not equal the sum of
the holds.

`bus_trace`: `null` without `--bus-trace`, else:

| Key | Type | Meaning |
|---|---|---|
| `spec` | string | The `--bus-trace` spec |
| `file` | string | Where the trace was written, as given.  A byte of the path that is not UTF-8 is written as the escape `\udcXX` (the "surrogateescape" form; Python gets the path's bytes back with `os.fsencode`), here and in every other string of the JSON |
| `lines` | integer | Access lines in the file (pre-roll lines before a trigger included; `#` comment lines not) |
| `complete` | boolean | `true` when the trace reached its count; `false` when the run ended first (or the trigger never came) |

Turning the trace on changes no other number in the JSON.
`advisor` (only with `--advisor`, or when `VJ_ADVISOR` is set; deterministic):
the [Performance Adviser](perf-advisor.md)'s report on exactly the measured
frames, copied as the core wrote it: one JSON object with the schema given
in [`perf-advisor.md`](perf-advisor.md#json-schema).  `vjbench` sets
`VJ_ADVISOR_SKIP` to `--warmup` and `VJ_ADVISOR_EVERY` to `--frames`, so the
core's first complete report is the window, and its `game.new_pictures`
equals `unique_frames` (both count the frames whose picture changed).
`null` (and a line on stderr)
when the core wrote no complete report, for example a core built before the
adviser existed.  Without `--advisor` the key is absent and the output is
unchanged.

`hotspots` (only with `--hotspots N`, or with `VJ_HOTSPOT_PROFILE` set):
the hot-spot profiler's report ([`profiling.md`](profiling.md#hot-spot-profiler--which-pcs-each-processor-runs-1314)),
copied in as the core wrote it.  The tool sets `VJ_HOTSPOT_SKIP` to the
warmup and `VJ_HOTSPOT_FRAMES` to `--frames`, so its one window is exactly
the measured frames: `hotspots.window.first_frame` is `warmup_frames + 1`
and `hotspots.window.frames` is `frames`.  It is deterministic like the rest
of the object, and it changes no other number (the profiler switches the
RISC idle-loop fast-forward off, which is bit-exact).

| Key | Type | Meaning |
|---|---|---|
| `hotspots.window` | object | `index`, `first_frame`, `last_frame`, `frames`, `final` |
| `hotspots.top_n` | integer | Addresses listed per processor |
| `hotspots.processors.m68k` / `.gpu` / `.dsp` | object | `instructions`, `stall_ticks`, `distinct_pcs`, `untracked`, `untracked_stall_ticks`, `regions`, `top`, `top_stalls`; each `top` entry has `pc`, `addr`, `region`, `count`, `pct`, `stall_ticks`, `stall_pct` |

`host` (not deterministic):

| Key | Type | Meaning |
|---|---|---|
| `deterministic` | boolean | Always `false`: a marker that this object is host-dependent |
| `retro_run_ms_avg` | number | Average wall-clock ms per `retro_run` over the measured frames |
| `retro_run_ms_p50`, `retro_run_ms_p95` | number | Median and 95th percentile (nearest rank) |
| `retro_run_ms_worst` | number | Slowest single frame |
| `host_fps` | number | `1000 / retro_run_ms_avg`: emulated frames per wall-clock second |

The time the tool itself spends hashing each frame is subtracted.

## Caveats

- **The bus numbers are the emulator's model**, not a logic-analyser capture.
  They are as good as the DRAM Timing model they tally; see
  [`bus-profiler.md`](bus-profiler.md) for what it covers and its limits.
  Use them to compare builds of a game with each other, not as measurements
  of a console.
- **Host numbers need a quiet machine.**  A shared CI runner is noisy; treat
  `host` as a rough indicator and never compare it across machines.  For
  careful host-side work use `make benchmark` and
  [`profiling.md`](profiling.md).
- `game_fps` counts changed pictures.  A game that redraws an identical
  picture reads lower than its real render rate, and a title that animates
  one pixel every frame reads the full refresh rate.
- If `VJ_BUS_PROFILE` is already set, the tool writes the profile there and
  leaves the file in place, with all frames in it, warmup included.
  Otherwise it uses a temporary file and removes it.
- Without `--bus-trace`, a `VJ_BUS_TRACE` already in the environment still
  makes the core trace, but `bus_trace` reads `null`.  The run's other
  outputs keep off that file: `--out` (also through a link),
  `--dump-hw-out`, a timeline file, the hot-spot or adviser report or the
  instruction trace naming it is a usage error (exit 2) before the run
  starts.  The hot-spot report, the adviser's report and the instruction
  trace (or its `.part` file) must not name a timeline file either.
- In the same way, if `VJ_ADVISOR` is already set, `--advisor` is implied
  and the report is left in that file.  The adviser writes to a temporary
  file beside it, which replaces it only when the run succeeds: a failed
  run leaves an earlier report there untouched.  A `VJ_ADVISOR` path
  longer than 1008 bytes leaves no room for that temporary name: the tool
  exits with status 2 and an error instead of writing anywhere else.
- If `VJ_HOTSPOT_PROFILE` is already set, the hot-spot report is turned on
  and left in that file.  The core writes to a temporary file beside it,
  which replaces it only once the benchmark output has been written: a
  failed run leaves an earlier report there untouched, and without
  `--out` prints no JSON.  The path must name a file, not a directory,
  must not be the `--out` path, and must be under 1008 bytes; any of
  these is a usage error (exit 2) before the run starts.

## Test

`test/tools/vjbench_test.sh [core]` runs the tool on `test/roms/yarc.j64` and
checks the schema, that `bus.m68k_stalled_pct` is above 0, that two runs are
byte-identical once `host` is removed, that a rejected ROM gives a
non-zero exit and no JSON, that `--hotspots` adds a deterministic
`hotspots` report for the measured frames without changing anything else,
that `--instr-trace` writes rows for the first measured frame whose wait
parts add up, and that a run with `--dump-hw` (text and JSON) gives the
same report as one without, with a dump that parses.  It also runs
`--bus-trace` twice and checks that the trace has the asked-for lines in
the documented format, that the two traces are identical, and that the
JSON is the same as without the trace.  `make test` runs it.

For an interactive session on the same harness (breakpoints, registers,
memory, stepping, one JSON line per command) see `vjagent`,
[`agent-session.md`](agent-session.md).  Its bus profile matches `vjbench`'s
for the same frames and input.

## Credit

The idea of headless scripted runs for CI comes from jagemu's `jagrun`,
described in Budfolk's Atari Jaguar Almanac (atari-jaguar.com).  No code or
data from it is used here.
