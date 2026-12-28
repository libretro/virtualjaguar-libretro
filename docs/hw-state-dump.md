# Hardware-state dump

A one-shot picture of the whole machine, decoded into named fields: TOM's
video mode and timing, the Object Processor's display list, the blitter,
JERRY's timers, interrupts and I2S, the GPU and DSP (both register banks),
the 68000, and how interrupts are routed between them.  Plain text to read,
JSON for tools.  It is the same idea as a development emulator's
`--dump-hw`: run to a frame, then ask "what state is the hardware in?"
(issue #1324).

## Getting one

From the command line, with the headless benchmark
([`headless-benchmark.md`](headless-benchmark.md)):

```sh
make && make test/tools/vjbench
test/tools/vjbench ./virtualjaguar_libretro.so game.j64 --warmup 0 --frames 300 \
    --dump-hw 120                                   # text, on stderr
test/tools/vjbench ./virtualjaguar_libretro.so game.j64 --warmup 0 --frames 300 \
    --dump-hw 120 --dump-hw-format json --dump-hw-out hw.json
```

`--dump-hw N` dumps the machine as frame `N` left it (frame 1 is the first
frame the core runs, the same numbering as `--press`; `0` dumps right after
the ROM loads).  `--frames`/`--warmup` must cover frame `N`.  The benchmark
report still goes to stdout (or `--out`) and is byte-identical to a run
without `--dump-hw`.

In the standalone app: **Tools > Dump hardware state** writes the JSON dump
to `debug/<game>_hw_frame<N>.json` in the app's data folder
([`app-debug-tools.md`](app-debug-tools.md)).

From a frontend: the app debug interface
([`app-debug-tools.md`](app-debug-tools.md), `src/debug/vj_debug_iface.h`)
has

```c
int (*hw_dump)(char *out, unsigned max, unsigned flags);   /* flags: VJ_DBG_HWDUMP_JSON */
```

appended at the end of `struct vj_debug_iface` (check `size` covers it).  It
has `snprintf` semantics: call it with `(NULL, 0, flags)` for the length,
then again with a buffer of length + 1.  The output is always NUL-terminated
when `max > 0`; a return `>= max` means it was cut.  It returns
`VJ_DBG_ERR_STATE` when no content is loaded.  Like every other entry point
it is called on the emulation thread, between two `retro_run()` calls.

Inside the core the dump is `VJHwDump()` in `src/debug/hwdump.c`.

## Read-only

The dump never changes the machine, so a run with dumps is bit-identical to
one without.  It reads the register *storage* directly and never goes
through a bus read handler, because several of those have side effects:

| register | what its read handler would do |
|---|---|
| blitter `B_CMD` / `A1_PIXEL` mirror | charge bus time, return the status word |
| `G_FLAGS` / `D_FLAGS` | write the live Z/C/N flags back into the stored word |
| `D_CTRL` | run the HLE `DSPGO` auto-clear |
| 68000 `SR` (`m68k_get_reg`) | rewrite `regs.sr` (`MakeSR`) |
| `HC`, `VC`, the PIT counters | compute a live value from the scheduler |
| any bus byte | feed the trace and blit-memo hooks |

The GPU, DSP and JERRY values come from small pure accessors added for this
(`GPUDbgGetRegs`, `DSPDbgGetRegs`, `JERRYDbgGetState`); the scheduler is only
searched (`GetCallbackTime`), never changed.

`test/test_hw_dump.c` proves it three ways: a save state taken before a
dump is byte-identical to one taken after it; 120 frames with a text and a
JSON dump after every frame give the same chain of frame hashes and the same
main RAM as 120 frames without the debug interface; and
`test/tools/vjbench_test.sh` checks the benchmark report, `video_hash`
included, is identical with and without `--dump-hw`.

## Formats

**Text**: one `[section]` per block, `key value` per line, sub-objects
indented under `name:`.  Register values are `$hex`; flag sets are names
joined by `|` (`-` when none); display-list objects are one line each.

**JSON**: one object, one member per section, every section on its own
line.  Every number is a plain JSON number (decimal), including registers
and addresses; 64-bit values (data registers, object phrases) are strings
`"0x0123456789ABCDEF"` because a JSON number cannot hold 64 bits exactly.
Rates and times (`line_rate_hz`, `halfline_us`, ...) always use `.` as the
decimal point, whatever `LC_NUMERIC` the host process has set; the dump does
not change the process locale.  Flag sets are arrays of names; booleans are `true`/`false`.

`meta.format_version` is 1.  Fields may be added without raising it; it is
raised when a field is removed or changes meaning.

## Sections

### `meta`

`format_version`, `frame` (the debug interface's frame counter: `retro_run`
calls since the content loaded), `video_standard` (`NTSC`/`PAL`),
`system_clock_hz` (26 590 906 NTSC, 26 593 900 PAL; every derived rate below
uses it).

### `tom`

* `video` -- `VMODE` decoded: `video_enable`, `mode` (`CRY16`, `RGB24`,
  `DIRECT16`, `RGB16`, or `CRY16+RGB16 (VARMOD)`), `bits_per_pixel`,
  `genlock`, `incen`, `binc`, `csync`, `bgen`, `varmod`, `pwidth_clocks`
  (system clocks per pixel) and `pixel_clock_hz`; `output_width` /
  `output_height` are the size the renderer outputs.
* `timing` -- `HC`/`VC` as stored, split into counter, half-line bit and
  field bit; `HP` -> `halfline_clocks` (`HP + 1`), `halfline_us`,
  `line_rate_hz` (`clock / (2 * halfline_clocks)`); `VP` -> `field_halflines`
  (`VP + 1`), `interlaced` (odd count), `field_rate_hz`
  (`clock / (halfline_clocks * field_halflines)`); then the raw blank, sync
  and display window registers `HBB` .. `VI`.
* `border` -- `BORD1`, `BORD2`, the 8-bit `red` / `green` / `blue`, and `BG`.
* `object_processor` -- `OLP` (as the OP reads it, word-swapped), `OBF` and
  `obf_flag` (its bit 0, the flag a branch with `cc` 3 tests; no other bit is
  defined), and `current_object`: the raw phrase latched in `OB0`-`OB3` (the
  last GPU or stop object the OP reached).  `current_object_decoded` decodes
  it the way the `op_list` walk decodes an object's first phrase: `type`,
  then `ypos` (all but stop), and by type `height`, `data`, `link` (bitmap,
  scaled), `data` (gpu, bits 14-63 shifted down), `cc`, `condition`, `link`
  (branch), `interrupt` (stop).  OB holds only the first phrase, so a
  bitmap's second-phrase fields (`xpos`, `depth`, ...) are not there.
* `memory` -- the raw `MEMCON1` and `MEMCON2` words, each followed by its
  fields (docs/jtrm-register-map.md, JTRM Rev 8 pp.10-11):
  * `MEMCON1`: `romhi` (bit 0), `romwidth` (bits 1-2) and `rom_width_bits`
    (8, 16, 32, 64), `romspeed` (bits 3-4), `dramspeed` (bits 5-6),
    `fastrom` (bit 7), `rom_clocks` (the ROM cycle the emulator charges:
    10/8/6/5 by `romspeed`, 2 with `fastrom`; `src/core/bus_arbiter.c`),
    `iospeed` (bits 11-12), `cpu32` (bit 14).
  * `MEMCON2`: `cols0` (bits 0-1) and `dram0_columns` (256, 512, 1024,
    2048), `dwidth0` (bits 2-3) and `dram0_width_bits` (8, 16, 32, 64), the
    same four for bank 1 (`cols1`, `dram1_columns`, `dwidth1`,
    `dram1_width_bits`, bits 4-7), `refrate` (bits 8-11), `bigend`
    (bit 12), `hilo` (bit 13).
* `pit` -- TOM's timer: `prescaler`, `divider`, `enabled` (prescaler != 0),
  `rate_hz` (`clock / ((prescaler + 1) * (divider + 1))`).

### `op_list`

The display list walked from `OLP` through memory the way the OP fetches it
(DRAM, cartridge, boot ROM; anything else is reported, not read):

* every object once, **both arms of every branch** (the OP takes one per
  half-line), the fall-through arm listed first;
* at most `limit` (512) objects; `truncated: true` says more were reachable;
* `objects`, and `loop_edges`: how many links close a cycle.  A cycle is not
  an error in itself (a list that branches back to its top every half-line is
  normal), but a cycle with no branch or stop on it would hang the OP.

Each element of `list` has `obj` (its index), `address`, `type` (`bitmap`,
`scaled`, `gpu`, `branch`, `stop`, `undefined` for types 5-7, `unreadable`
when the phrase is not in readable memory) and, by type:

| type | fields |
|---|---|
| bitmap, scaled | `ypos`, `height`, `data` (address), `xpos` (signed), `depth`, `bpp`, `pitch`, `dwidth`, `iwidth`, `palette_index`, `reflect`, `rmw`, `trans`, `release`, `firstpix`, `link`; scaled adds `hscale`, `vscale`, `remainder` |
| gpu | `ypos`, `data` (bits 14-63, shifted down), `next` (the following phrase) |
| branch | `ypos`, `cc`, `condition` (`ypos==vc`, `ypos>vc`, `ypos<vc`, `obf_set`, `second_half`; cc 0 with `ypos` $7FF is `always`, since the OP takes it on every line), `next` (fall-through), `link` (taken) |
| stop | `interrupt` |
| undefined | `ypos`, `next` (the following phrase: the OP skips types 5-7 and goes on there) |

`bpp` is the bits per pixel of `depth`: 1, 2, 4, 8, 16, then 24 for depth 5
(24-bit RGB, stored 32 bits per pixel), and 0 for 6 and 7, which the OP has
no rendering path for (`src/tom/op.c`; docs/jtrm-object-processor.md lists
0-5 only).

Every successor has a `*_obj` (the index it resolved to, `-1` when the walk
stopped before it) and a `*_loop` flag (the edge closes a cycle).  A zero
pointer ends the list, as in the OP (`while (op_pointer)` in `src/tom/op.c`):
an `OLP` of 0 gives an empty `list`, and a zero `link` or `next` keeps its
value with `*_obj` -1; address 0 is never read as an object.  Only `stop`
(and `unreadable`) ends an arm; the undefined types do not.  The raw
phrases are `p0` (and `p1`, `p2`).  Link decoding is the OP's own, including
its mirror rule for bitmap links between $200000 and $7FFFFF (`src/tom/op.c`).

The list is read **after** the frame: the OP rewrites `HEIGHT`, `DATA` and
`REMAINDER` of bitmap objects while it draws, so those show the end-of-field
values.  The app's Object list window takes its snapshot at the top of the
field instead.

### `blitter`

* `a1` -- `base`, `flags` decoded (`pitch_phrases`, `pixel_bpp`, `zoffs`,
  `width` from the E/M encoding, `xadd` `phrase`/`pixel`/`zero`/`increment`,
  `yadd1`, `xsign_sub`, `ysign_sub`), the clip window, pixel pointer `x`/`y`
  and its fractions, step, fractional step, increment and fractional
  increment.
* `a2` -- `base`, `flags` (plus `mask_enable`), mask, pixel pointer, step.
* `command` -- `b_cmd`, its `bits` by name (`SRCEN` .. `SRCSHADE`), `lfu`
  and `lfu_function`, `zmode`, `destination` (`A1`/`A2`), `mode` (`phrase` or
  `pixel`, from the destination's `XADDCTL`), `b_count` with `inner_count` /
  `outer_count` (0 means 65536).
* `data` -- `srcd`, `dstd`, `dstz`, `srcz1`, `srcz2`, `patd` (64 bit),
  `iinc`, `zinc`, `stop`.  The intensity and Z registers written as
  `B_I0`-`B_I3` / `B_Z0`-`B_Z3` are folded into these, as on the chip.
* `state` -- `hung` (the sticky flag set when a blit that can never end was
  started: `B_CMD` then reads busy until reset) and `busy_clocks` (system
  clocks the blitter timing model still has the blitter busy for; 0 with
  `virtualjaguar_blitter_timing` off).

Registers are shown as last written; the blitter does not write most of
them back while it runs.

### `jerry`

* `timer1`, `timer2` -- `prescaler`, `divider`, `rate_hz`
  (`clock / ((prescaler + 1) * (divider + 1))`), `running` (an expiry is
  scheduled) and `next_expiry_us` (`-1` when stopped).
* `i2s` -- `sclk`, `smode` and its bits (`internal_clock`, `wsen`, `rising`,
  `falling`, `everyword`), `bit_clock_hz` (`clock / (2 * (SCLK + 1))` when
  JERRY drives the clock), `sample_rate_hz` (`clock / (64 * (SCLK + 1))`, or
  44100 when an external source -- the CD -- drives it), `running`,
  `next_word_us`, and the last `ltxd` / `rtxd` words.

### `interrupts`

* `m68k` -- `mask` (SR interrupt mask), `ipl_requested` (the level the
  68000 is being asked for), `stopped` (in `STOP`).
* `tom_int1` -- `enabled` and `pending` sources (`video`, `gpu`, `op`,
  `pit`, `jerry`) and `asserting` (an enabled source is pending, so TOM holds
  the 68000's interrupt line).
* `jerry_jint` -- `enabled` and `pending` (`external`, `dsp`, `timer1`,
  `timer2`, `async_serial`, `sync_serial`).
* `gpu`, `dsp` -- `imask` (inside a handler), `enabled` and `latched`
  sources.  GPU: `cpu`, `dsp`, `pit`, `op`, `blitter`.  DSP: `cpu`, `i2s`,
  `timer1`, `timer2`, `ext0`, `ext1`; DSP ints 2 and 3 are named after the
  JERRY timer that fires them (timer 1, timer 2), the same names as the
  `jerry` section and `jerry_jint`, although the emulator's `DSPIRQ_TIMER0`/
  `DSPIRQ_TIMER1` count them from 0.

### `gpu`, `dsp`

`running`, `pc`; `flags` as a `G_FLAGS`/`D_FLAGS` read returns it (live
Z/C/N merged in, the write-only interrupt-clear bits 9-13 as 0) and decoded
(`z`, `c`, `n`, `imask`, `int_enabled`, `regpage`, `dmaen`); `active_bank`
(1 when `REGPAGE` is set and `IMASK` is not); `ctrl` decoded (`go`,
`single_step`, `int_latched`, `bus_hog`, `version`); the matrix, endian,
divide and (GPU) `hidata` / (DSP) `mod`, `machi`, `acc_lo` registers; and
`bank0`, `bank1`: r0-r31 of each bank.

### `m68k`

`pc`, `sr` (built from the CPU's flag variables, without the `MakeSR` write)
and its bits, `stopped`, `usp`, `ssp`, and `d0`-`d7`, `a0`-`a7` (`a7` is the
current stack pointer).  In JSON the registers are the arrays `d` and `a`.

## Limits

* A dump sees the machine **between frames**.  `HC`, `VC` and the PIT
  counters are the stored values, not live counters; a mid-frame view needs
  a breakpoint (`vj_debug_iface.halt_next`) first, and `hw_dump` works from
  the halt pump too.
* Hardware registers that the emulator does not keep (the OP's live `DATA`
  counter, the blitter's inner state mid-blit) are not shown; see
  [`jtrm-object-processor.md`](jtrm-object-processor.md) for what `OB0`-`OB3`
  latch.
* The display list is walked from memory as it is now; a list the game
  rewrites during the frame shows its final contents.

## Test

`test/test_hw_dump.c` (`make test`, needs a `TEST_EXPORTS=1` core): the
`snprintf` contract, every section in both formats, balanced JSON, values
against `get_regs()` and poked registers, the display-list walk on crafted
lists (a self-loop, a two-bitmap cycle, 600 objects against the 512 limit,
an unreadable `OLP`, a zero `OLP` and zero links, undefined types followed
by real objects), JSON numbers under a decimal-comma locale (when one is
installed; skipped otherwise), and the read-only checks above.
