# Hardware hazard checks (`virtualjaguar_hw_hazards`)

For homebrew developers. The option (Diagnostics, default **Off**) logs code that the Atari documentation, or
reports from real consoles, call unreliable on hardware, which this core otherwise runs cleanly. **Warn** logs each
place once and changes nothing. **Strict** also makes the RISC checks fail the way a console can (see the table).
Leave it Off for playing games.

Every line starts with `[hazard]`. A place is logged once per load or reset.

## RISC checks (GPU and DSP)

`src/tom/gpu.c` `gpu_slot_check` / `gpu_flags_redirect`, `src/jerry/dsp.c` `dsp_slot_check` /
`dsp_flags_redirect`. Line format: `[hazard] GPU $PC: ...`.

| Check | Source | Strict |
|---|---|---|
| G_FLAGS/D_FLAGS store in a taken jump's delay slot that switches the register bank | JTRM v8 p.140 ("Lies and Damned Lies": the interrupted instruction "may not get the correct register bank"); #1232, one NTSC console | the target runs once in the old bank, still masked |
| Indexed load/store in a jump's delay slot with interrupts enabled | JTRM v8 p.140 (allegation; failure not described) | warn only |

GameDrive calls that the cartridge hangs on are listed in `docs/jgd-interface-notes.md` (`src/core/jaggd.c`
`JGDHazard`).

## Bus checks (issue #1310)

`src/core/crash_detect.c`, section "bus-level hardware hazard checks". The hooks are
`src/core/jaguar.c` (`BUS_HAZARD_RISC` in `JaguarReadX` / `JaguarWriteX`; `BusHazardM68KRead` in
`m68k_read_memory_8/16`), `src/tom/blitter_mmio.c` (`BusHazardBlit` at blit dispatch) and the `G_FLAGS` /
`D_FLAGS` cases of `GPUWriteLong` (`src/tom/gpu.c`) and `DSPWriteLong` (`src/jerry/dsp.c`) (`BusHazardFlagsWrite`).
Line format:

```
[hazard] DSP $F1B1C4 cycle=26994367: long store to $001000 followed by another external store, ...
```

`cycle` = emulated system clocks since the game was loaded or last reset (`JaguarClockUs()`). Loading a savestate
does not restart it, so lines stay in order, as `frame=` in the deadlock report does. The PC is the instruction that
made the access. The 68000 PC is the instruction start from `pcQueue`.

**All bus checks are warn-only in both Warn and Strict.** None of them changes what the emulated machine does, so
emulation output and determinism are identical with the option Off, Warn or Strict as far as these checks go
(measured: per-frame video+audio hashes of `yarc.j64` and `jagniccc.j64`, 1200 frames, match `develop` in all
three modes. Strict changes `jagniccc` through the existing DSP flags check only, the same as on `develop`).

| # | Check | When it fires | Source | Status |
|---|---|---|---|---|
| 1 | DSP long store with no load after it | A DSP 32-bit store outside JERRY: DRAM (`$000000-$1FFFFF`), cartridge space and TOM (`$800000` up; neither source limits the failure to DRAM). Then the DSP's next access outside JERRY is another store, or no external access follows before the end of the frame. A load clears it. Not checked: JERRY's own space, and `$200000-$7FFFFF` (unpopulated; `JaguarWriteLong` discards a write there). | Issue #1310 ("second word written with the first word's data"). Related but not the same: HBW GPU/DSP #7 (DSP external write must follow an external read that completes; intermittent), `docs/jtrm-errata.md` section C. The PDF was not available to check the exact wording. | **Unconfirmed**, warn only. The model writes both words correctly. |
| 2 | DSP DRAM load never waited for | Not implemented: **follow-up**. | Issue #1310 | **Out of scope for this change.** The core completes every DSP external load inside the LOAD instruction, so no load is ever outstanding outside the optional timing model. "Never waited for" means the destination register is never read before it is overwritten or the DSP stops, so the check needs, after each external DRAM load, the registers every following instruction reads and writes. `DSPExec` dispatches through a computed-goto table and a `switch` (`src/jerry/dsp.c`, the audio-critical hot path), so there is no handler table to swap while the option is on: any hook there costs a branch per DSP instruction with the option Off too. Follow-up: a second, hazard-checking copy of the dispatch loop selected once per `DSPExec` call when the option is on, with a per-opcode table of which of `Rn`/`Rm` each instruction reads and writes, logging through `bus_hazard` (processor, PC, cycle) and covered in `test/test_bus_hazards.c`. No Atari document found that describes the failure. |
| 3 | 68000 read of G_FLAGS | A 68000 byte or word read (longs come as two words) of `$F02100-$F02103`. Disassembler and debugger reads are left out (`m68kBusNoCharge`). | Issue #1310 ("hung test consoles"). Nothing in `docs/jtrm-*.md` or the errata. | **Unconfirmed**, warn only. |
| 4a | Blit with BUSHI during active display | `B_CMD` bit 29 (BUSHI; JTRM v8 p.75, `docs/jtrm-blitter.md`) set when a blit starts while the OP is inside its `[VDB, VDE)` window (`TOMOPLineActive()`, worked out for every halfline, odd ones included, although the OP pass runs on even halflines only). | JTRM v8 TOM bug 24 (p.138): no master may outrank the Object Processor; HBW p.2 #5: horizontal black stripes; SWR PDF p.63: BUSHI should not be used. Errata A3. | Documented hardware bug, **not modeled** (`blitter.c` "Missing: BUSHI"): warn only. |
| 4b | GPU load/store with DMAEN during active display | A GPU access outside its own RAM while `G_FLAGS` bit 15 (DMAEN) is set and the OP window is active. The write that sets the bit is check 4d. | JTRM v8 TOM bug 24 (p.138); HBW p.2 #5; SWR GPU p.45 (PDF p.47): must not be set. Errata A3. | Documented, not modeled: warn only. |
| 4c | DSP load/store with DMAEN | A DSP access outside JERRY while `D_FLAGS` bit 15 is set, at any time (the DSP failure does not depend on the display). | HBW p.2 #4: an external load/store hangs the DSP until reset; SWR DSP p.81 (PDF p.83): must not be set. Errata section C. | Documented, not modeled: warn only. |
| 4d | DMAEN set during active display | A write to `G_FLAGS` or `D_FLAGS` (`GPUWriteLong` / `DSPWriteLong`, so byte and word writes too) that takes bit 15 from clear to set while the OP window is active (`TOMOPLineActive()`, as 4a). The writer is named: the 68000, the GPU or DSP storing to its own flags, or another chip; debugger writes are left out. Reported at the write, so a program that raises the priority during active display is seen even when no external access follows before the window ends (4b fires on the accesses; 4c on any DSP access). Already set, or set outside the window: not reported. | JTRM v8 TOM bug 24 (p.138): no master may outrank the Object Processor, and the bus priority list puts the GPU and the DSP at DMA priority above it (`docs/jtrm-register-map.md`, Bus Priority); HBW p.2 #5 (GPU); SWR GPU p.45 / DSP p.81: must not be set. Errata A3. | Documented, not modeled: warn only. |
| 5 | GPU/DSP data read of cartridge ROM during play | A GPU or DSP read of `$800000-$DFFEFF` once the 68000 has run outside the boot ROM (`$E00000-$E3FFFF`) for 60 frames in a row. Instruction fetches (a word read at the PC) and MOVEI immediates (word reads at the PC and PC + 2) are left out: those are code running from ROM (TOM bug 15, p.137, covers jumps there). Only those exact shapes: a load of data next to the code is still reported. A data load of exactly the next instruction words looks the same as a fetch and is not. CD titles are left out (`$800000` holds the CD BIOS cartridge). | Issue #1310. Nothing in `docs/jtrm-*.md` or the errata. | **Unconfirmed**, warn only. "During play" is a heuristic. |
| 6 | Phrase-mode blit below 8bpp | At blit dispatch, the destination is in phrase mode with pixel size 1, 2 or 4 bpp and an inner count the first write does not finish (`BlitterNeverEnds`, shared with the crash watchdog's `inframe_hang never_ends=1`). | Blitter netlist `INNER.NET` (the inner counter's decrement is `dstxp[0]`), issue #800; `docs/agent/testing.md` (inframe_hang). | Modeled: the emulated blitter hangs until reset, as on hardware. The hazard line adds the processor and PC that started it. |

Each (processor, kind, PC) is logged once; after 64 places one line says the rest are not logged.

## Deadlock report (issue #1310)

Part of the crash watchdog (`virtualjaguar_crash_detect`, default on), not of this option, because a frozen console
is worth a line in any log. `src/core/crash_detect.c` `deadlock_frame`, `CrashDetectSpinFrame`.

```
[CRASH-DETECT] deadlock: Deadlock at cycle 133276765 frame=301: no processor made progress for 300 frames and the
picture is frozen; 68K pc=$001000 running, semaphore/poll loop near $001000, no data read seen (a branch-to-self or
similar); GPU pc=$F03000 stopped (GO clear); DSP pc=$F1B000 stopped (GO clear); blitter idle
```

(one line in the log; wrapped here.)

It fires once, when for 300 frames (the `video_stall` window) the sampled framebuffer hash has not changed AND none
of the 68000, GPU and DSP has made progress. Only presented frames count: a frame whose presentation is skipped
(run-ahead's hidden frames, fast-forward) advances neither count, and its progress (a changed poll value, a pad read)
is seen at the next presented frame. Loading a savestate (a user load, not run-ahead's or netplay rollback's) starts
the report over, and drops a pending DSP long store of check 1. Per processor, sampled at each frame end:

| State | Meaning |
|---|---|
| `stopped (GO clear)` | GPU/DSP not running. |
| `running, no instruction issued (waits on the bus or single-step)` | Flagged running, zero opcodes this frame (the `gpu_wedge` / `dsp_wedge` predicate). |
| `STOP, waits on an interrupt` | 68000 halted in STOP. |
| `running, semaphore/poll loop near $X` | The frame-end PC stays within 64 bytes of `$X`. Up to a quarter of the samples may fall outside (an interrupt handler caught at the frame edge). GPU/DSP also print `imask`. Then what the loop reads (below). |

What a poll loop waits on: for the last 60 frames before the report would fire, the watchdog watches the reads the
spinning processors make (`crashDetectPollWatch`; `m68k_read_memory_*` and `JaguarRead*` hand it address and value,
the read itself unchanged). Reads made from inside the loop's 64-byte window, or within 32 bytes of its sampled code,
are kept, so an interrupt handler's reads do not count. Nor does any read made while a handler runs, however close
it sits: for the 68000, a read at a higher interrupt mask (SR bits 8-10) than the lowest seen at the loop's frame
ends; for the GPU/DSP, a read with IMASK set, or by the instruction still in flight behind the handler's own
IMASK-clearing flags store, which has not retired. A loop that raises its own mask around a read has that read left
out the same way. Instruction fetches are left out: the 68000's go through `m68k_fetch_*` (`m68kFetchIn`), so a
data read next to the code still counts; for the GPU/DSP, a word read at the PC or PC + 2 (opcode, MOVEI immediate).
The first 32 addresses are watched for a change; the line names the first four, `polls $ADDR=$VALUE (unchanged)`
(`and N more` past that), or says that no read was seen. A loop reading more than 32 different addresses has the
rest neither watched nor counted: the line then says `and over 28 more`. A GPU/DSP data read of the two words after
the reading instruction looks the same as a fetch and is left out too (only code reading its own next instruction
words, as data, does that; check 5 has the same limit). A loop that reads a value that changes
(a timer, a frame counter an interrupt bumps) is waiting on something that moves, not deadlocked: that is progress
and re-arms the report. Every 68000 data read is seen. A GPU or DSP read is seen only when it leaves the chip (DRAM,
cartridge, the other chip): a loop on its own local RAM or registers says `no read seen on the bus (polls its own
local RAM or registers)`, and is still taken for a deadlock, so a healthy GPU/DSP wait on its own RAM through 300
frozen frames with no other progress can still be reported.

Any other sample is progress and re-arms the report. So does a read of JOYSTICK/JOYBUTS by the program (68000, GPU or DSP; debugger and disassembler reads do not count) (a title
waiting on the player is not deadlocked) and, for CD titles, a moving CD FIFO. The blitter is reported `hung` when a
never-ending blit holds it (`BlitterIsHung()`), else `idle`. A DSP playing audio keeps moving its PC, so a deadlock
with live audio is reported as `video_stall`, not as a deadlock.

The synthetic raw binary from `test/tools/test_upload_illegal_park` (68000 parked on `BRA.S *` at `$1000`, GPU and
DSP stopped) gives the line above. Quiet on `yarc.j64` and `jagniccc.j64`.

## Tests

`test/test_bus_hazards` (in `make test`): every bus check on its shape and on the legal shape next to it, the
option-off case, once-per-place logging, the display-active flag on odd halflines at both window edges (set through
`VDB`/`VDE` and `TOMExecHalfline`, so the BUSHI and GPU DMAEN active-display branches are covered too), the DMAEN-setting write to `G_FLAGS` and
`D_FLAGS` through the real register write paths (68000, GPU and debugger writers, inside and outside the window), and the
deadlock progress tracker: a changing fifth polled address, a data read next to the loop's code (and the same word
fetched as code), a fired report re-armed by a savestate load, skipped frames after a frozen picture, and the line
for a loop reading more than 32 addresses (captured through the log callback).
