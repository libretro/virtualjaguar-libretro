# Bus profiler (developers)

Shows where a frame's bus time goes: how long the 68000 is held off the bus
and by what (object processor, blitter, GPU/DSP traffic, DRAM refresh), what
the 68000's own slow cycles cost, which scanline was worst, and how often
DRAM accesses stayed in the open row.  A [bus trace](#bus-trace) can also
record a bounded run of single accesses to a text file.

It adds no timing model.  It only tallies the charges the bus arbiter
(`src/core/bus_arbiter.c`) already makes, so emulation is the same with it on
or off.  Set **DRAM Timing** to `enabled` or `measured` for the whole picture
(`measured` gives the fullest one: blitter holds and 68000 DRAM/I-O waits
exist only there).  With DRAM Timing off, only what GPU/DSP Pipeline Timing
and Blitter Bus Timing charge shows up, against the full frame length.  The numbers are as good as that model: see the DRAM Timing
notes in `docs/RELEASE_NOTES_v3.15.0.md` for what it was fitted against.

## Turning it on

Core option **Bus Profiler (Developers)** (`virtualjaguar_bus_profile`):

| Value | Output |
|---|---|
| `disabled` | nothing (default) |
| `log` | one summary line per 60 frames in the frontend log |
| `json` | `virtualjaguar-bus-profile.jsonl` in the save directory |
| `both` | both |

For headless and CI runs, set the environment variable `VJ_BUS_PROFILE=<path>`
instead: it writes the JSON file to that path whatever the option says.

If the file cannot be opened, or a write to it fails, the frontend log says
so once and the JSON output stops; the log output, if on, carries on.  The
file is tried again when the option or the path changes, or on the next
content load.

```sh
VJ_BUS_PROFILE=/tmp/yarc.jsonl ./test/tools/frame_cost_probe \
    ./virtualjaguar_libretro.so test/roms/yarc.j64 --frames 300 \
    --option virtualjaguar_dram_timing=measured
tail -1 /tmp/yarc.jsonl     # the summary object
```

## Log line

```
[bus] 60 frames: 68K held off 23.4% (blitter 8.1% OP 14.2% RISC 0.3% refresh 0.8%), 68K waits ROM 1.2% DRAM 0.3%, GPU bus 2.9%, DSP bus 0.0%, top holder op, worst line 55 (595 clks), DRAM row hits 2251389, page misses 2.0% of 2297336, refresh 69184, 68K handovers 96764
```

Percentages are of the frame's system clocks, except the page-miss share,
which is of the DRAM accesses counted (the number after "of": row hits
plus page misses).  The row hits and the last two counts are totals over the
window; see [Event counters](#event-counters).

## JSON Lines file

One object per emulated frame, then one summary object when the game unloads.
All times are whole system clocks (26.59 MHz NTSC; 1690 per scanline).

```json
{"frame":199,"frame_clks":442780,
 "clks":{"m68k_wait_rom":5204,"m68k_wait_dram":1227,"m68k_wait_io":7,
         "gpu_bus":10042,"dsp_bus":0,"op_hold":62832,"refresh_hold":3459,
         "risc_hold":1169,"blit_hold":36305,"blit_gpu_wait":30678,
         "m68k_stalled":103770},
 "count":{ "...same keys...": 0 },
 "m68k_stalled_pct":23.44,"top_holder":"op",
 "worst_line":48,"worst_line_clks":354,
 "events":{"dram_row_hits":37495,"dram_page_misses":778,
           "refresh_cycles":1153,"m68k_handovers":1594}}
```

| Key | Meaning |
|---|---|
| `m68k_wait_rom` / `_dram` / `_io` | Clocks the 68000's own bus cycles ran longer than a plain cycle, by target |
| `gpu_bus`, `dsp_bus` | Clocks the GPU / DSP spent on external (main bus) accesses |
| `op_hold` | Clocks the object processor held the bus |
| `refresh_hold` | Clocks DRAM refresh held the bus |
| `risc_hold` | GPU/DSP bus traffic billed to the 68000 (`measured` only) |
| `blit_hold` | Clocks blits held the 68000 off the bus |
| `blit_gpu_wait` | Clocks the GPU waited for a blit it started |
| `m68k_stalled` | Clocks of stall the 68000 actually paid this frame |
| `count` | Events behind each total: accesses that waited or were charged, refresh cycles, blits that were billed, stalls.  For `op_hold` and `risc_hold`, the halflines that carried a charge |
| `top_holder` | Largest of `op`, `refresh`, `risc`, `blitter`, or `null` |
| `worst_line`, `worst_line_clks` | Scanline with the most OP + refresh + RISC hold |
| `events` | Event counts, not clocks: see [Event counters](#event-counters) |

Holds are charged when they happen and paid by the 68000 a little later, so
`m68k_stalled` in one frame need not equal the sum of that frame's holds.
The arbiter caps what it bills the 68000 (a halfline cannot hold more bus
than it contains, and blit debt stops at one field); the holds are what was
billed after those caps, with a capped halfline split between its holders in
proportion.  A GPU or DSP access counts once, whatever its width.

The summary object has `"summary":true`, `frames`, `avg_frame_clks`,
`avg_clks`, `max_clks` (per-frame maximum of each key), `m68k_stalled_pct`,
`top_holder`, `worst_frame` with `worst_frame_stalled_clks`,
`total_events` (each event counter summed over the run) and
`dram_page_miss_pct` (page misses as a share of all DRAM accesses counted).

### Event counters

Added for #1311.  They count events, where the rest of the profile counts
clocks, and like the rest they read 0 with DRAM Timing `disabled`.

| Key | Counts |
|---|---|
| `dram_row_hits` | DRAM accesses in the row the previous DRAM access left open |
| `dram_page_misses` | DRAM accesses that opened another row (a page miss: precharge plus a new row address) |
| `refresh_cycles` | DRAM refresh cycles the arbiter charged (the same number as `count.refresh_hold`) |
| `m68k_handovers` | Times the model takes the bus from the 68000: each refresh cycle, each halfline in which the object processor held the bus, each GPU or DSP access billed to the 68000 (`measured` only, and only while the halfline's capped RISC hold is not yet full), each blit that billed a hold |

How the row counters are kept, and what that leaves out:

- One page observer watches every DRAM access by the 68000, GPU, DSP and
  object processor as the emulator makes it.  A row is a 4 KB block of the
  2 MB DRAM at $000000-$1FFFFF.  $200000-$7FFFFF is unpopulated (writes
  there are dropped), so an access there has no row, like ROM, I/O and the
  RISC local RAMs.  A refresh or a blit closes the row, because the blitter's
  own accesses are not seen one by one, so the next access counts as a miss.
- Reads the emulator makes for itself are not bus accesses and are not
  seen: the hi-res renderer's sub-pixel peeks into object data
  (Internal Resolution 2x) neither add trace lines nor move the open row.
- A 68000 long is two word cycles.  One that starts two bytes before a
  4 KB boundary reaches the next row with its second cycle: the observer
  follows it there, so it counts both rows (a hit or miss, then a miss),
  and its trace line's page is `miss`.  The timing model still charges the
  long by its first address.
- The observer keeps **one** open row for all of DRAM, in **emulation
  order**: a 68000 slice's accesses are made before the GPU's and the DSP's
  for the same stretch of time, so where several masters interleave on the
  console the observer sees them in runs.  Treat the share as an estimate of
  how scattered the traffic is, not as the hardware's page-miss count.  For
  one master's traffic on its own it is exact under the 4 KB-row rule.
- It is not the arbiter's timing model.  The object processor's charge has
  its own row test (per object), and the GPU and DSP are charged an average
  row miss; neither reads these counters.
- The first DRAM access after the profiler (or the trace) starts counts as
  a miss.

`m68k_handovers` follows the model, not a bus-grant signal: in DRAM Timing
`enabled` GPU and DSP traffic is not billed to the 68000, so it is not
counted, and a run of object-processor fetches in one halfline counts once.

## Bus trace

A bounded per-access record (#1311): from a chosen frame, or from the moment
the GPU and the DSP touch DRAM close together, it writes N bus accesses to a
text file, one line each, then stops and closes the file.  It does not
change emulation: the same frames, audio and profile come out with it on or
off (`test/tools/vjbench_test.sh` checks this).

### Turning it on

Core options:

| Option | Values |
|---|---|
| **Bus Trace (Developers)** (`virtualjaguar_bus_trace`) | `disabled` (default), or the number of accesses: `1000`, `10000`, `100000`, `1000000` |
| **Bus Trace Start (Developers)** (`virtualjaguar_bus_trace_start`) | `frame_1` (default), `frame_60`, `frame_300`, `frame_600`, `frame_1800`, or `gpudsp` (the GPU+DSP trigger below) |

The file is `virtualjaguar-bus-trace.txt` in the save directory (the system
directory if the frontend gives no save directory).

For headless and CI runs set `VJ_BUS_TRACE=<path>`: it writes the trace to
that path whatever the options say, with the spec in `VJ_BUS_TRACE_SPEC`, or
else the options' count (10000 when that is `disabled`) and start.
`test/tools/vjbench --bus-trace SPEC` does this for you
([`headless-benchmark.md`](headless-benchmark.md)).

The spec:

```
N[@FRAME][+CLK][,gpudsp[:WINDOW]]
N@gpudsp[:WINDOW]
```

| Part | Meaning |
|---|---|
| `N` | Accesses to record, 1 to 10000000 |
| `@FRAME` | First frame to record (default 1).  Frame 1 is the first frame run after the trace is set up: the first frame of the content, or the first after the option changed |
| `+CLK` | Skip that frame's first CLK system clocks |
| `,gpudsp[:WINDOW]` | From that point, wait for a GPU DRAM access and a DSP DRAM access no more than WINDOW system clocks apart (default 16), then record from the second of the pair |

Examples: `10000` (the first 10000 accesses), `5000@600+200000` (frame 600,
from mid-field), `20000@gpudsp:8`.

While it waits for the trigger it keeps the last 256 accesses and writes
them first, with negative sequence numbers, after a `# trigger:` line, so
the lead-up is in the file too.  Those lines do not count towards N.

Changing either option, or the path, starts a new trace and truncates the
file.  Asking again for the same trace (any other option change does) keeps
the run going, or the finished file as it is.  If the file cannot be opened
or a write fails, the frontend log says so once and the trace stops.  A
trace whose file would not open is tried again at the next option change
(for example once its directory exists), without saying so again.  The
trace and the profile's JSON file never share a file: a trace path that is
the open JSON file (or, where the host can tell, a link to it) is refused,
and a JSON path that is the trace's file leaves the profile log-only until
the trace is turned off or moves to another file; the file already in use is
left as it is.

### The file

From `vjbench ... test/roms/yarc.j64 --warmup 40 --bus-trace 50000@41`
(`...` marks lines left out here):

```
# Virtual Jaguar bus trace 1 (docs/bus-profiler.md)
# spec 50000@41: 50000 accesses from frame 41, 0 clks in
# dram_timing measured
# times are system clocks from the frame's start; lines are in emulation order
# seq frame ready master rw addr data size charge start done page
0 41 845 REF - 000000 00000003 0 9.00 845 854 -
...
25 41 21970 OP R 001000 00000002 4 1.00 21970 21971 miss
26 41 21970 OP R 001004 0c004193 4 1.00 21970 21971 hit
...
30 41 22394 68K F 803374 4e73 2 11.80 22394 22414 -
31 41 22396 68K R 001434 2000 2 2.83 22396 22407 miss
32 41 22402 68K R 001436 00802138 4 5.66 22402 22424 hit
...
39016 41 427580 GPU R 803580 00000002 4 54.00 427580 427634 -
39017 41 427580 GPU R 803584 0c004193 4 0.00 427580 427580 -
39018 41 427572 GPU W 001000 00000002 4 26.00 427572 427598 hit
...
39086 41 427682 BLT B 0a0000 00011000 0 35200.00 427682 462882 -
...
# end: 50000 accesses, frames 41 to 42
```

| Column | Meaning |
|---|---|
| `seq` | 0, 1, 2 ... in the order the emulator made the accesses; negative for the pre-roll before a trigger |
| `frame` | Frame number, counted as in the spec |
| `ready` | When the master issued it, in system clocks from the start of its frame (26.59 MHz NTSC).  A blit: when its `B_CMD` write was made, by the 68000, the GPU or the DSP |
| `master` | `68K`, `GPU`, `DSP`, `OP` (object processor), `BLT` (blitter), `REF` (DRAM refresh) |
| `rw` | `R` read, `W` write, `F` 68000 instruction fetch, `B` a blit, `-` a refresh |
| `addr` | 24-bit bus address (hex) |
| `data` | The data read or written (hex, as many digits as the size).  A blit: its command register.  A refresh: the refresh cycles |
| `size` | Bytes: 1, 2 or 4; 0 for a blit or a refresh |
| `charge` | System clocks the timing model charged for it (two decimals): the 68000's wait states over a plain bus cycle; the GPU's or DSP's external access cost; the object processor's 1 per long plus its row-miss penalty; a blit's bus time; a refresh's hold |
| `start`, `done` | When the bus cycle started and ended, same clock as `ready` |
| `page` | `hit` or `miss` from the page observer ([Event counters](#event-counters)); `-` for ROM, I/O, local RAM, blits and refreshes |

What the times can and cannot tell you:

- **Emulation order, not time order.**  The emulator runs a stretch of the
  68000, then the GPU and the DSP for the same stretch, and the object
  processor and refresh at each halfline.  So `seq` is not time: sort on
  `ready` to interleave the masters, and expect the order within a few
  clocks to be the model's.
- **The 68000** is placed by the cycles its core has counted so far, which
  is coarse inside an instruction: accesses of one instruction can share a
  `ready` or be a few clocks out of order.  `start` is `ready`; `done` adds
  a plain bus cycle (8 clocks, 16 for a long) and the charge.
- **The GPU and DSP** are placed where the core keeps them in the slice.
  With GPU/DSP Pipeline Timing on, `start` and `done` come from the
  pipeline's bus gate (when the access got the bus and when its data was
  back); otherwise `start` is `ready` and `done` adds the charge.  `ready`
  can step back a few clocks between pipelined accesses.  A 64-bit phrase
  access is two lines, and its charge is on the first.
- **The object processor** is traced at the halfline it is run on, all
  of that halfline's fetches at the same `ready`.  A bitmap object's
  row-miss penalty is on its first pixel fetch; when no pixels are fetched
  (the object is off the line buffer, or the frame is not drawn) it is on
  that object's own write-back, which always follows, as the model charges
  it either way.
- **A blit** is one line when it starts, with its destination base address
  (A1, or A2 when it writes through A2); its `charge` and `done` are the
  bus time the model gives the whole blit (its duration, 0 unless Blitter
  Timing is on or DRAM Timing is `measured`).  That is not what it billed
  the 68000, which the profile's `blit_hold` counts and which a cap on the
  68000's debt can cut.  The blitter's own reads and writes are not traced
  one by one.
- **Refresh** is one line per halfline that charged refresh cycles.
- Only bus accesses: GPU and DSP local RAM and registers, and the 68000's
  internal cycles, are not in the file.  Run-ahead and rewind rerun frames,
  and the trace records them again; turn them off while tracing.
- With DRAM Timing `disabled` the charges are mostly 0 and `start`/`done`
  say little; the accesses, data and page column are still right.

The [Performance Adviser](perf-advisor.md) reads the profiler's frames and
turns them into per-processor shares and ranked hints.  While it is on it
keeps the profiler running in a quiet mode; the profiler's own output still
follows its own option.  Turning the adviser on or off does not restart a
profile you are running: its totals, frame numbers and file go on.

## Limits

- An accounting of the emulator's model, not a logic-analyser capture.
- The page counters and the trace's page column follow one open DRAM row in
  emulation order (see [Event counters](#event-counters)).
- `worst_line` covers the per-halfline charges (OP, refresh, RISC); blitter
  holds are per frame only.
- No on-screen overlay yet.  For where in the frame the bus time went (spans
  per master, per scanline) see the [bus timeline](bus-timeline.md).

## Credit

The idea of a bus adviser for Jaguar developers comes from jagemu, described
in Budfolk's Atari Jaguar Almanac (atari-jaguar.com).  No code or data from it
is used here.
