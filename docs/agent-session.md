# Agent session (`vjagent`)

`test/tools/vjagent` boots a ROM with no window and no sound device, keeps the
machine alive, reads **one command per line** on stdin and answers each with
**exactly one JSON object on one line** on stdout.  It is meant for agents and
scripts that need to drive a debugger: stop at a breakpoint, look at
registers, memory and hardware state, step, poke, take a screenshot, carry on.
Refs #1312.

It is built on the shared test harness (`test/harness/`), like `vjbench`
([`headless-benchmark.md`](headless-benchmark.md)), and talks to the core only
through the debug interface the standalone app uses
(`src/debug/vj_debug_iface.h`, [`app-debug-tools.md`](app-debug-tools.md)),
which the core hands over on the private frontend channel
([`app-frontend-extension.md`](app-frontend-extension.md)).  So it works with
a plain `make` core and with a `TEST_EXPORTS=1` core alike.

## Build and run

```sh
make -j4                        # the core (a plain build is enough)
make test/tools/vjagent         # the tool

test/tools/vjagent ./virtualjaguar_libretro.so test/roms/yarc.j64 <<'EOF'
run 60
break gpu f03192
continue
regs gpu
dis gpu f03188 6
quit
EOF
```

| Argument | Meaning |
|---|---|
| `core` `rom` | Positional: the core library, then the ROM |
| `--budget N` | Frames `continue`, `step` and `until` may run before giving up (default 600) |
| `--press FRAME:BUTTON[:HOLD]` | Scripted input exactly as `vjbench` takes it.  Repeatable |
| `--option KEY=VALUE` | Set a core option.  Repeatable |
| `--load-state FILE` | Restore a save state right after the ROM loads |
| `--bios` | Boot through the BIOS instead of HLE |
| `--system-dir DIR` | Where the BIOS is looked up (default `/tmp`) |
| `--poke-regs` | Let `write` reach hardware registers (see [Poke policy](#poke-policy)) |
| `--poke-dangerous` | ...and the six side-effecting ones.  Needs `--poke-regs` |

Like `vjbench`, the tool sets `virtualjaguar_dram_timing=measured` unless an
`--option` says otherwise (the bus numbers that `advise` reports are zero
without it), and switches the bus profiler on: it points `VJ_BUS_PROFILE` at a
temporary file it removes on exit, or honours a `VJ_BUS_PROFILE` you exported
and leaves that file in place.

Exit status: 0 after `quit` or end of input; 1 when the core does not load
the ROM or does not hand over its debug interface (one
`{"ok":false,"cmd":"ready",...}` line is printed); 2 for a usage error (no
stdout at all).  Core and harness chatter goes to stderr: stdout carries
protocol lines only.

## Protocol

- The first line is `{"ok":true,"cmd":"ready",...}` with `core_version`,
  `rom`, `dram_timing`, `budget`, `poke` (`ram`, `regs` or `dangerous`) and the
  [position](#position) fields.  Wait for it before sending anything.
- After that, every command line gets exactly one reply line.  Blank lines and
  lines starting with `#` get none.
- Success: `{"ok":true,"cmd":"<command>",...}`.  Failure:
  `{"ok":false,"cmd":"<command>","error":"<message>"}`; the session goes on.
- Commands and CPU names are case-insensitive.  **Addresses and values are
  hex** (`802000`, `$802000` and `0x802000` are the same), **counts are
  decimal**.  Addresses are 24-bit (`$000000`-`$FFFFFF`).
- Hex in replies is upper case: addresses six digits, 32-bit values eight.
- CPUs: `m68k` (also `68k`, `68000`, `cpu`), `gpu`, `dsp`.

### Position

Replies that move or stop the machine, plus `ready` and `state`, end with the
same fields:

```json
"frame":60,"halted":true,"target":"gpu","reason":"breakpoint",
"pc":{"m68k":"80213C","gpu":"F03192","dsp":"F1B000"},
"running":{"gpu":true,"dsp":false},"fb_hash":"e827a168409ff063"
```

- `frame` is the number of frames the core has **finished**.  When `halted`
  is true the machine is stopped *inside* frame `frame + 1`.
- `target`/`reason` are `null` when not halted.  Reasons: `breakpoint`,
  `step`, `watchpoint` (adds `watch_addr`), `user`.
- `fb_hash` is the FNV-1a 64 hash of the last frame presented, computed
  exactly as `vjbench` does (seeded with width and height, the X byte masked);
  `null` before the first frame.

### Stopping: `stop`, `frames_run`

`run`, `continue`, `step` and `until` reply when the machine stops, with
`stop` saying why and `frames_run` how many frame ends passed since the
command:

| `stop` | Meaning |
|---|---|
| `frames` | `run N` finished its N frames |
| `budget` | `continue`/`step`/`until` ran out of frames (`--budget`, or the command's own `FRAMES`) |
| `breakpoint`, `watchpoint`, `user` | the machine halted for that reason |
| `step` | a `step` finished its N instructions |

## Commands

| Command | Does | Reply (besides `ok`, `cmd`) |
|---|---|---|
| `state` | Where the machine is | position, `breakpoints`, `watch`, `pad` (the `pad` hold per port, hex; 0000 once a timed hold has run out) |
| `break CPU ADDR` | Set a breakpoint (68000: even address; 64 at most) | `breakpoints` |
| `break` | List breakpoints | `breakpoints`: `[{"cpu":"gpu","addr":"F03192"}]` |
| `break clear [CPU ADDR]` | Clear all, or one | `breakpoints` |
| `continue [FRAMES]` | Run until a breakpoint/watchpoint or the budget | `stop`, `frames_run`, position |
| `run N` | Run N frames.  Breakpoints still stop it | `stop`, `frames_run`, position |
| `step CPU [N]` | Execute N instructions (default 1) of that CPU | `stop`, `frames_run`, `cpu`, `steps` (done), position |
| `until CPU ADDR [FRAMES]` | Run until that CPU reaches ADDR (temporary breakpoint) | `stop`, `frames_run`, `cpu`, `addr`, `reached`, position |
| `regs CPU` | Registers | 68000: `pc`, `sr`, `d[8]`, `a[8]`, `usp`, `ssp`, `ccr{t,s,ipl,x,n,z,v,c}`.  GPU/DSP: `pc`, `flags`, `ctrl`, `bank`, `running`, `z`, `c`, `n`, `imask`, `r[32]` (active bank), `alt[32]` (the other bank) |
| `set CPU REG VALUE` | Write a register | `cpu`, `reg`, `value` |
| `dis CPU ADDR N` | Disassemble N instructions (1-512) | `lines`: `[{"addr","bytes","text"}]` |
| `mem ADDR LEN` | Read LEN bytes (1-65536) | `addr`, `len`, `hex` |
| `write ADDR HEXBYTES` | Write bytes (all or nothing, [poke policy](#poke-policy)) | `addr`, `len` |
| `watch ADDR LEN r\|w\|rw` | Set the 68000 watchpoint (one slot) | `watch` |
| `watch` / `watch clear` | Show / clear it | `watch` (`null` when none) |
| `hw` | A few decoded Tom, Jerry, GPU, DSP and blitter registers | `tom`, `gpu`, `dsp`, `blitter`, `jerry` ([below](#hw)) |
| `advise` | Bus profiler numbers for the last finished frame | [below](#advise) |
| `shot FILE` | Save the last presented frame: `.png` gives PNG, anything else PPM (P6). A byte of FILE that is not UTF-8 shows as U+FFFD in replies | `file`, `format`, `width`, `height`, `fb_hash` |
| `pad PORT BUTTONS [FRAMES]` | Hold buttons on pad 0 or 1 from the next frame on | `port`, `buttons`, and `frames`, `from_frame`, `through_frame` when FRAMES is given |
| `help` | List commands | `commands`, `cpus`, `numbers`, `doc` |
| `quit` (`exit`) | End the session (also at end of input).  Takes no arguments: `quit x` is an error and the session goes on | `frame` |

`set` register names: 68000 `d0`-`d7`, `a0`-`a7` (`sp` = `a7`), `pc`, `sr`,
`usp`, `ssp`.  GPU/DSP `r0`-`r31` (the active bank), `b0r0`-`b0r31` and
`b1r0`-`b1r31` (a bank by number), `pc`, `flags`.

### Halting and stepping

A breakpoint, watchpoint or step stops the core **inside** `retro_run()`:
the halted CPU is parked before the instruction at its `pc`, the other two
are frozen where they were.  While halted, every inspecting command (`regs`,
`mem`, `dis`, `hw`, `state`, `write`, `set`...) answers at once; the
resuming commands (`continue`, `run`, `step`, `until`) let it go on.

- `step CPU N` on the CPU that is halted steps it N instructions.  On another
  CPU (or when not halted) it arms a stop before that CPU's next instruction,
  resumes, and then steps.  A CPU that never runs (the DSP in many games)
  never gets there: the step ends with `stop: "budget"`.
- If a breakpoint on another CPU fires before the step finishes, the step is
  abandoned: the reply says `stop: "breakpoint"` with the `steps` done so far.
  The stop the step had armed is then dropped silently when it comes, unless
  it comes at one of your breakpoints or at the address an `until` waits for:
  then it is that stop.
- `until` uses a temporary breakpoint (unless you already have one there) and
  removes it when it stops, whatever the reason; `reached` says whether it got
  there.
- A step can land where it started: `jr Z, -1` (a wait loop) jumps to itself.
- The watchpoint is the 68000's only (the core watches 68000 bus accesses);
  GPU, DSP, blitter and OP accesses do not trigger it.
- `run N` counts frame ends, so `run 1` while halted finishes the frame in
  progress.

### Input

`pad PORT BUTTONS [FRAMES]` sets what pad `PORT` (0 or 1) holds for the
frames that start from now on.  `BUTTONS` are joined with `+` or `,`
(`a+up`), or `none` to release; names as `--press`: `up down left right a b c
pause option 0`-`6`.  With `FRAMES` the buttons are released after that many
frames, without it they stay held.  `pad 0 b 5` after frame 39 presses B in
frames 40-44, the same as `vjbench --press 40:b:5`.  The rule is the same while
halted: the frame in progress read its input before any processor ran, so the
hold starts with the next frame (`pad 0 b 5` halted in frame 40 holds 41-45,
`from_frame` and `through_frame` in the reply).  `--press` events still apply
alongside.

### Poke policy

`write` goes through `vj_debug_iface::poke`: RAM-like regions are always
writable, cartridge ROM and `$DFFF00`-`$DFFFFF` never, register space needs
`--poke-regs`, and B_CMD, G_CTRL, D_CTRL, OLP, LTXD and RTXD also need
`--poke-dangerous`.  A refused write changes nothing and the error says which
rule refused it.

### hw

`hw` reads only what can be read without disturbing the machine:

- `tom`: `memcon1`, `memcon2`, `hc`, `hc_half`, `vc`, `field` (live while
  halted mid-frame), `olp` (object list pointer), `int1_enable` (the low byte
  of INT1), `pit_readback`.  Tom's write-only registers (VMODE, VDB/VDE, BG,
  ...) read back as MEMCON1 on the bus, so they are not shown.
- `gpu`, `dsp`: `pc`, `ctrl`, `flags` and their decoded bits: `go`,
  `single_step`, `int_latches`, `bus_hog`, `version`, `imask`, `int_enable`,
  `regpage`, `dmaen`, `bank`.  For the DSP, bit 5 of `int_latches` and
  `int_enable` is interrupt 5, which lives in bit 16 of D_CTRL / D_FLAGS.
- `blitter`: `launches` and `last`, the newest launch from the core's blit
  log (`seq`, `frame`, `cmd` with `srcen`, `dsten`, `dsta2`, `patdsel`,
  `gourd`, `lfu`, `inner`, `outer`, A1/A2 `base`, `flags`, `bpp`, `pixel`,
  `engine`).  The blitter's own registers are not read: reading them on the
  bus would close the blit's busy window.
- `jerry`: `jint` (the interrupt control register).

`mem` and `dis` read through `vj_debug_iface::peek` / `disasm_risc`, which never
change the machine.  The few registers whose live read has a side effect
(UART `ASIDATA`/`ASISTAT` at `$F10030`, the joystick at `$F14000`, the EEPROM
strobes, the GameDrive SPI data register, and BUTCH's `DSCNTRL` at `$DFFF04` on
the 16-bit path) are answered from side-effect-free copies of the same state:
`mem F10030 2` shows the waiting byte without draining it.  `dis` follows the
24-bit bus across `$FFFFFF` to `$000000`, as the processors' fetches do.

### advise

`advise` returns the bus profiler's numbers for the last frame it closed
(`profile_frame` counts from 0, so it is `frame - 1` between frames):
`frame_clks`, per-category `clks` and `count` (the same categories and numbers
as the bus profiler's JSONL line, [`bus-profiler.md`](bus-profiler.md)),
`share_pct` per bus master, `m68k_stalled_pct`, `top_holder`, `worst_line` and
`worst_line_clks`.  It reads them through `vj_debug_iface::bus_last`.

`advice` is an empty list and `adviser` is `"none"` for now: the bus adviser
(#1308) plugs in at `advise_hook()` in `test/tools/vjagent.c` (marked
`TODO(#1308)`), which receives the same frame and appends its findings.  The
per-field metrics (68000/GPU/DSP instruction and stall counts, blits per field
and clocks per blit, OP objects per line), the cost-ranked hints with their
estimated savings, and the log/JSON/vjbench outputs belong to that adviser
(PR #1316) and arrive in this reply when it lands, not here.

## Determinism

The session does not change what the emulated machine does.  Stopping,
stepping, inspecting, taking screenshots and `advise` leave the emulation
exactly as a straight run: `test/tools/vjagent_test.sh` runs a session that
stops at GPU and 68000 breakpoints, single-steps both, sets a watchpoint,
reads memory across RAM, Tom, the blitter and Jerry, and then finishes 120
frames; its bus profile (per-frame JSONL) is byte-identical to `vjbench
--warmup 0 --frames 120`, and its `fb_hash` equals a plain `run 120`.  A `pad`
session matches `vjbench --press` the same way.  `write` and `set` change the
machine on purpose.

## Testing

`test/tools/vjagent_test.sh [core]` (in `make test`) uses the in-tree
`test/roms/yarc.j64`, so it never skips.  It checks that every reply is one
JSON line with `ok` and `cmd`, each command's keys, error replies, the poke
policy, that `shot` writes a PNG that decodes and a PPM, the determinism
comparison above, a rejected ROM and usage errors.
