# Bus ownership timeline (developers)

For one frame, or a range of its scanlines, shows **who had the main bus
when**: spans of 68000, GPU, DSP, blitter, Object Processor and DRAM refresh
time, each with its start, length and scanline, and the gaps nobody used as
idle spans.  Where the [bus profiler](bus-profiler.md) says how much of a
frame went to each chip, the timeline says where in the frame it went: the
OP's fetch burst at the start of each line, a blit that holds the bus across
three lines, the 68000's cycles squeezed in between.

It adds no timing model.  Every span is a charge the bus arbiter
(`src/core/bus_arbiter.c`) or the blitter's bus-time model already makes,
placed at the emulator's own clock when it makes it.  So emulation is
bit-identical with it on or off (`vjbench` checks this; see Test below), and
its numbers are as good as that model.  Set **DRAM Timing** to `enabled` or
`measured` (`measured` is fullest): with it off the arbiter charges almost
nothing and the timeline reads idle.

## Turning it on

Core option **Bus Timeline (Developers)** (`virtualjaguar_bus_timeline`):

| Value | What it does |
|---|---|
| `disabled` | nothing (default).  Each hook is one never-taken branch |
| `file` | records the next frame and writes `virtualjaguar-bus-timeline.csv` and `.json` to the save directory, then stops.  Set it to `disabled` and back for another frame |
| `live` | records every frame and keeps the newest, for a debugger window |

For headless and CI runs, environment variables override the option:

| Variable | Meaning |
|---|---|
| `VJ_BUS_TIMELINE_FRAME=N` | record frame `N` (1 = the first frame after the content loads) |
| `VJ_BUS_TIMELINE_COUNT=executed` | count whole frames across state restores (default). Use `since_load` to restart at 1 after each restore |
| `VJ_BUS_TIMELINE_CSV=path` | write it as CSV there |
| `VJ_BUS_TIMELINE_JSON=path` | write it as JSON there |
| `VJ_BUS_TIMELINE_LINES=A:B` | record only scanlines `A` to `B` (default all) |

For a numbered capture, each whole frame this core instance executes counts,
including speculative or replayed frames that the frontend may discard.
For example, if the frontend restores a state after every two frames,
frame 3 is the first whole frame after the first restore. With `since_load`,
frame 3 would never arrive in that example. Neither mode counts a partial
frame interrupted by a restore. Both discard pending bus charges on restore.
Live recording still restarts at frame 1 after each restore.

The frontend log names each file written, or says it could not be written.

### `vjbench`

The [headless benchmark](headless-benchmark.md) sets those variables for you:

```sh
make test/tools/vjbench
test/tools/vjbench ./virtualjaguar_libretro.so test/roms/yarc.j64 \
    --warmup 60 --frames 240 --timeline-frame 200 \
    --timeline-csv yarc-200.csv --timeline-json yarc-200.json
```

`--timeline-frame N` counts like `--press` (1 = the run's first frame, warmup
included), and needs `--timeline-csv` and/or `--timeline-json`.
`--timeline-lines A:B` limits it to a scanline range.  The benchmark JSON
reports `timeline_frame` and is otherwise unchanged, `video_hash` included.

### Desktop app

**Tools > Bus timeline...** records every frame while the window is open
and not collapsed (it takes precedence over the option meanwhile) and draws
the newest one:
one row per master over the chosen scanline range, a colored bar per span,
the span's details on hover, and each master's share of the range.  Freeze
holds the picture; Zoom widens the rows for a closer look.
If DRAM Timing is off, the window explains why the bus is mostly idle and
offers to save measured timing for the running game and future games.
Resume emulation first and clear any session override or lock.
Opening the window, or changing its range, while the emulator is halted
inside a frame starts recording at the next frame start: the rest of that
frame is not recorded, so frame 1 is always a whole frame.

## What a span means

| Master | Charged by | Placed at |
|---|---|---|
| `m68k` | each 68000 bus cycle the arbiter prices: 8 system clocks plus its wait states | the 68000's position in the running slice |
| `gpu`, `dsp` | each load or store that leaves the RISC's local RAM | that RISC's own position in the slice |
| `blitter` | each blit's bus time | its launch, at the launcher's clock |
| `op` | the object fetches of a halfline | the start of that halfline |
| `refresh` | each DRAM refresh cycle | where MEMCON2's refresh period puts it |
| `idle` | (gaps) | where no master's span covers the range |

- **Rows can overlap each other.**  Inside a slice the core runs the 68000,
  then the GPU and DSP, one after the other, and bills each for its bus time;
  it does not serialise them.  One master's own spans never overlap: a charge
  that lands where its previous span is still running is queued behind it.
  Read the picture one row at a time.
- **Shares can add up to more than 100%.**  `share_pct` is each master's
  `busy` clocks over the range's length, and the rows overlap.  A master the
  arbiter bills for more bus time than the frame lasted (the 68000 in a tight
  copy loop during boot, say) shows over 100% on its own, with its last span
  running past the end of the frame.  That is the model's accounting, shown as
  it is.
- A master's back-to-back charges (2 clocks apart or less) on one scanline
  merge into one span; `len` is the span's extent and `busy` the clocks the
  master was billed inside it, so `busy` can be less than `len`.  A span never
  runs on into the next scanline: a charge across a line's start is cut there.
- Measured waits come in hundredths of a clock; whole clocks are billed and
  the rest carried to the master's next access, as the arbiter carries them,
  so a frame's `busy_clks` add up to what was charged.
- `line` is the scanline (`VC >> 1`, so 0 to 1023 counted in halflines over
  two) the span starts on.  A range keeps the part of each charge that falls
  on its lines: a charge running into the range from the line before it, or
  out of it into the line after, is cut at the range's edge, so `busy_clks`
  counts only the range's own clocks.  Idle spans start again at each
  scanline, so every line of the range has a span starting on it.
- A charge whose master's clock was already at or past the end of the frame
  (a RISC ahead of the 68000 in the last slice) goes to the next frame, on
  that frame's scanline, and is never merged into this frame's spans.  The
  scanline of a charge ahead of the 68000 is the one it lands on once the
  68000 gets there.
- At most 65,536 spans a frame are kept.  A frame that needs more has a
  quarter of its spans joined into their row's previous span, across the
  smallest gaps, each time it runs out (`spans_merged` counts them).  Every
  billed clock still counts in `busy_clks` and shows in its row, and the idle
  row never covers one; the short gaps inside a joined span read as that
  span's, so its `busy` is less than its `len`.
- A charge past the 68000's clock waits for it (its frame and scanline are
  known only then), each in its own place, up to 4,096 waiting at once.  Past
  that, two of a row's neighbouring waiting charges are joined: back-to-back
  ones lose nothing; any other join keeps every clock but not where each was
  billed, and counts in `spans_merged` too.

## CSV

One row per span, sorted by start, idle spans included:

```
frame,master,start,len,busy,line
200,idle,0,188,188,0
200,refresh,188,3,3,0
...
```

`start` is in system clocks (about 26.59 MHz) from the start of the frame:
where the previous `retro_run` frame ended.

## JSON

```json
{"frame":200,"frame_clks":442780,"first_line":0,"last_line":1023,"window_start":0,"window_clks":442780,
"busy_clks":{"m68k":12514,"gpu":4822,"dsp":0,"blitter":36305,"op":62832,"refresh":3459,"idle":349731},
"share_pct":{"m68k":2.83,"gpu":1.09,"dsp":0.00,"blitter":8.20,"op":14.19,"refresh":0.78,"idle":78.99},
"spans_kept":2603,"spans_merged":0,
"span_fields":["master","start","len","busy","line"],
"spans":[
["idle",0,188,188,0],
["refresh",188,3,3,0],
...
]}
```

| Key | Meaning |
|---|---|
| `frame` | the frame recorded (1 = the first after recording started) |
| `frame_clks` | system clocks the frame lasted |
| `first_line`, `last_line` | the scanline range recorded |
| `window_start`, `window_clks` | where the range starts in the frame, and how long it lasts, in clocks |
| `busy_clks` | clocks billed to each master inside the range; `idle` is the range's uncovered clocks |
| `share_pct` | `busy_clks` over `window_clks`, in percent, two decimals |
| `spans_kept`, `spans_merged` | spans listed below; joins that cost a span its exact place (spans joined into a neighbour to stay under the cap, waiting charges joined past 4,096) |
| `span_fields` | the order of each span's fields |
| `spans` | the spans, sorted by start |

## Limits

- It is the emulator's model, not a logic-analyser capture.  Placement inside
  a slice is as fine as the core's own clocks: the 68000's and each RISC's
  position in the slice, the halfline for the OP and refresh.
- It does not show the priority decisions of real arbitration (who waited for
  whom); the bus profiler's `m68k_stalled` and `*_hold` numbers cover what the
  68000 lost.
- Not in savestates.  The `live` buffers (about 3 MB) are allocated only while
  it is on.

## Credit

The idea of a bus ownership view for Jaguar developers comes from jagemu,
described in Budfolk's Atari Jaguar Almanac (atari-jaguar.com).  No code or
data from it is used here.
