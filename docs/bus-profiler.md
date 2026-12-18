# Bus profiler (developers)

Shows where a frame's bus time goes: how long the 68000 is held off the bus
and by what (object processor, blitter, GPU/DSP traffic, DRAM refresh), what
the 68000's own slow cycles cost, and which scanline was worst.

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
[bus] 60 frames: 68K held off 23.4% (blitter 8.1% OP 14.2% RISC 0.3% refresh 0.8%), 68K waits ROM 1.2% DRAM 0.3%, GPU bus 2.9%, DSP bus 0.0%, top holder op, worst line 55 (595 clks)
```

Percentages are of the frame's system clocks.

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
 "worst_line":48,"worst_line_clks":354}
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

Holds are charged when they happen and paid by the 68000 a little later, so
`m68k_stalled` in one frame need not equal the sum of that frame's holds.
The arbiter caps what it bills the 68000 (a halfline cannot hold more bus
than it contains, and blit debt stops at one field); the holds are what was
billed after those caps, with a capped halfline split between its holders in
proportion.  A GPU or DSP access counts once, whatever its width.

The summary object has `"summary":true`, `frames`, `avg_frame_clks`,
`avg_clks`, `max_clks` (per-frame maximum of each key), `m68k_stalled_pct`,
`top_holder`, and `worst_frame` with `worst_frame_stalled_clks`.

The [Performance Adviser](perf-advisor.md) reads the profiler's frames and
turns them into per-processor shares and ranked hints.  While it is on it
keeps the profiler running in a quiet mode; the profiler's own output still
follows its own option.  Turning the adviser on or off does not restart a
profile you are running: its totals, frame numbers and file go on.

## Limits

- An accounting of the emulator's model, not a logic-analyser capture.
- `worst_line` covers the per-halfline charges (OP, refresh, RISC); blitter
  holds are per frame only.
- No on-screen overlay yet.

## Credit

The idea of a bus adviser for Jaguar developers comes from jagemu, described
in Budfolk's Atari Jaguar Almanac (atari-jaguar.com).  No code or data from it
is used here.
