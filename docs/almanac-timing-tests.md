# Almanac timing tests

`test/test_almanac_timing.c` compares the bus timing model
(`src/core/bus_arbiter.c`) with real-hardware figures published in Budfolk's
Atari Jaguar Almanac. It is a standalone unit test that links `bus_arbiter.c`
directly, like `test/test_dram_timing.c`, and runs as part of `make test`. No
emulator code was changed for it.

```bash
make TEST_EXPORTS=1 test/test_almanac_timing && ./test/test_almanac_timing
```

## Source, credit and licence

The figures come from **Budfolk's Atari Jaguar Almanac**,
<https://atari-jaguar.com/>, whose texts and measurements are licensed
**CC BY 4.0** (the site's footer: "Texts and measurements: CC BY 4.0, please
credit Budfolk's Atari Jaguar Almanac."; the "Use and credit" section of
`/sources/index.html` says the same). They were retrieved on 2026-12-16 from
`/hardware/bus.html` and `/hardware/measurements.html`, whose tables the site
also serves as `/ai/measurements.json`.

`test/almanac_timing.h` holds the figures used, each with its page, its
conditions and whether the source presents it as measured or only states it.
It holds measurements only. Nothing was taken from the site's emulator or
tools.

The source says of its measurements: most come from one German console running
at 60 Hz, 54 of the test programs were repeated on a first-edition NTSC console
with the same timings within a few percent, and the unit is the 26.59 MHz
system clock on a quiet bus unless a load is named.

## Standing of these figures

The Almanac is one independent source next to the project's own references. It
does not override the JTRM, `docs/jtrm-*.md` or the probe data behind
*DRAM Timing = measured*; `AGENTS.md` still requires a hardware-accuracy
decision to be verified against those. A disagreement recorded here is a
pointer to look at, not a verdict on either side.

Two of the figures (the DRAM page cycle and the row change) are stated by the
source as "Atari's timing, not a measurement". They equal the JTRM MEMCON1
table the *enabled* mode is built from, so they confirm a transcription, not
the hardware.

## What is pinned

Measured figures are compared within 10 %, the same tolerance for all of them.
The source's two consoles agree within a few percent and the measured mode was
fitted to a third console with other test programs. The largest deviation that
passes is 7 %; the smallest recorded disagreement is 33 %.

| id | published | emulator | mode | how the model is driven |
|---|---|---|---|---|
| `line_sysclks` | 1690 clocks a scanline | 1690 | any | two NTSC halflines, as `jaguar.c` computes the halfline window |
| `dram_page_phrase` | 2 clocks on the open row | 2 | enabled | GPU DRAM access less the row-change overhead, all four DRAMSPEED settings |
| `dram_row_change` | 3 to 7 clocks added | 3 to 7 | enabled | row-change overhead over the four DRAMSPEED settings |
| `cart_read_time` | 10, 8, 6, 5 (Skunkboard), 2 (FASTROM); 10 for commercial carts | the same | enabled | ROM access cost per MEMCON1 ROMSPEED / FASTROM setting |
| `cart_step_*` | 2.04, 2.04, 1.02, 3.06 | 2, 2, 1, 3 | enabled | measured textured-pixel cost between two read-time settings against the step of the model's ROM cycle |
| `m68k_nop` | 10.3 | 10.83 | measured | datasheet time + 1 fetch from DRAM |
| `m68k_add_l` | 18.5 | 18.83 | measured | datasheet time + 1 fetch from DRAM |
| `m68k_dram_read` | 40.9 | 41.49 | measured | `move.l (a0)+,d1`: + 1 fetch, 2 reads, data in another DRAM row |
| `m68k_dram_write` | 45.0 | 45.67 | measured | `move.l d1,(a0)+`: + 1 fetch, 2 writes, data in another DRAM row |
| `m68k_read_vc` | 41.1 | 43.79 | measured | `move.w VC,d1`: + 3 fetches, 1 read of a TOM register |
| `m68k_cart_bus_cycle` | 18.5 | 19.80 | measured | one 68000 bus cycle to the cartridge at MEMCON1 `$1865` (published long word read 72.1 less word read 53.6) |
| `op_phrase_16bpp` | 3 per phrase | 3.20 | measured | OP charge for the 80 phrases of a 320-pixel 16-bpp line |
| `tom_dram_load_68k_runs` | 25.3 to 26.0 | 27 | measured | GPU load from DRAM beside a running 68000: the opcode's clock plus the arbiter's charge |

All values are system clocks. The rows `m68k_nop` to `m68k_read_vc` are per
instruction with the code in DRAM and the display off.

Assumptions built into the mapping, to weigh the result by:

- The 68000 rows add the arbiter's wait to the datasheet time the source lists
  as "nominal". The instruction's bus cycles are issued in the order the 68000
  core issues them; the core itself is not linked.
- `m68k_dram_read` and `m68k_dram_write` put code and data in different DRAM
  rows, so the model charges two row changes per instruction. The source does
  not say where its data was. With the data in the code's row the model gives
  32.49 for the read, which would not match.
- `m68k_cart_bus_cycle` takes the difference of two published figures of one
  test loop, assuming the long word read differs from the word read by one bus
  cycle only.
- `op_phrase_16bpp` feeds the arbiter 2 clocks per phrase, which is what
  `jaguar.c` does for every phrase the object processor reads. That constant
  is mirrored in the test.

## Known gaps

Printed by the test as `KNOWN GAP` lines; they do not fail it. If a change
brings one within tolerance, the test prints a `NOTE` asking for it to become
a check.

| id | published | emulator | what differs |
|---|---|---|---|
| `dram_page_bytes` | 2048 bytes ("the same 2 KB page", stated, not measured) | 4096 | the measured mode treats 4096 bytes as one DRAM row for the 68000 |
| `op_phrase_16bpp`, enabled mode | 3 per phrase | 2 | the enabled mode charges the JTRM page cycle; the measured mode passes |
| `m68k_dram_read`, enabled mode | 40.9 | 24 | the enabled mode adds no 68000 wait on DRAM; the measured mode passes |
| `tom_dram_load` | 16.3 (18.3 between two pages) | 6 enabled, 27 measured | GPU load from DRAM on an idle bus: the opcode's clock plus the arbiter's charge; the emulator tracks no DRAM row for the GPU, and the measured mode has one figure, fitted beside a running 68000 |
| `tom_dram_store` | 4.2 | 6 enabled, 27 measured | the emulator charges a store like a load |
| `tom_cart_load` | 24.4 (5-clock Skunkboard) | 6 enabled, 27 measured | GPU long load from the cartridge; the measured mode is 11% over, one point outside the tolerance |
| `op_line_320x16bpp` | about 260 a line | not driven | the line total needs the object list walk in `op.c`, which the test does not link |
| `bus_priority` | refresh > OP > Jerry > 68000 in an interrupt > Tom > blitter > 68000 | not driven | the arbiter has no priority table to query; the order is applied in `jaguar.c` and `blitter_mmio.c`. The interrupt rank lasts until the handler's RTE, as measured (`test_irq_cascade`, cascade 7) |

The GPU rows were the large ones: the measured mode charged a GPU access to
DRAM or ROM 55 clocks (`gpu_pct` 1100), more than twice the published figure
with the 68000 running. The probe and the published table agree with each
other. The probe's console ran a four-instruction GPU loop at 7 clocks a turn
in its own RAM and 30 with one DRAM load in it, so a load adds about 23. The
55 came from fitting that loop's rate through a pipeline model that let two
loads share the bus (`gpu.c`, `GPUPipeMemAccess`), which the netlist runs in
`docs/gpu-timing-verilator-results.md` rule out: back-to-back external loads
take 6.00 clocks each with a 2-clock memory cycle, one bus transaction at a
time. With the gateway holding the bus for the whole transaction the same
loop fits at 26 clocks a load (`gpu_pct` 520), and `tom_dram_load_68k_runs`
is a check. The idle-bus figure and the store remain gaps: the measured mode
has one GPU figure for every access.

The DSP had the same fault and has the same fix (`dsp.c`, `DSPPipeMemAccess`).
The probe's console ran the loop at 41 clocks a turn with one DRAM long load
from the DSP, so a long costs 37 clocks beside the gateway's 4 (`dsp_pct`
460; it was 1105, 88 clocks a long). The DSP is not in this test, but the
source agrees in size: an I2S interrupt handler takes 38 to 42 clocks, and 67
with a sample load from DRAM in it, on a quiet bus. `test_dsp_unit` runs the
probe's loop and `test_dram_timing` pins the cost.

## Not used

Figures of the source that the bus model has no counterpart for were left out:
blitter costs per pixel, interrupt latencies, the Jerry tables and the
display-on columns (those need the object processor's list walk).
