# Hardware hazard checks (`virtualjaguar_hw_hazards`)

For homebrew developers. Code the Atari documentation calls unreliable on a real console usually runs cleanly in
this core, so a bug that only shows on hardware is hard to find here. This option watches for those code shapes.

| value | what it does |
| --- | --- |
| Off (default) | nothing; no per-instruction cost on the default DSP path |
| Warn | logs each place once per rule (`[hazard]` lines at warning level); emulation output is unchanged |
| Strict | logs, and where the hardware failure is well described also makes it fail the way the console does |

Each line names the processor, the PC, the emulated clock cycle (system clock ticks run since the core was loaded; not reset by a reset or a savestate load), how many
instructions that processor had run (delay-slot instructions included), and the rule. The cycle is the processor's own place in the running slice; a GPU
run the Object Processor makes inline from a halfline event, outside any slice, is stamped at that event plus the GPU's
progress since the slice ended, earlier inline runs from that event included, so the stamps keep rising.

```
[hazard] GPU $F0310A (cycle 1203456, instruction 1802): moveq overwrites r0 right after a divide into it: ...
```

A place is a PC and a rule. One instruction that breaks two rules gets one line for each, because each line names
a different cause: an `mmult` right after a register write, with an external load also pending, logs rules 4 and 5.
The same rule at the same PC is logged once. At most 64 places are logged per processor between resets; after that one
line says the rest are not.

## What is checked

| # | rule | GPU | DSP | strict | source |
| --- | --- | --- | --- | --- | --- |
| 1 | flags store in a taken jump's delay slot that switches the register bank | yes | yes | target runs once in the old bank | JTRM v8 p.140 (#1233) |
| 2 | indexed load/store in a jump's delay slot with interrupts enabled | yes | yes | warn only | JTRM v8 p.140 (#1233) |
| 3 | `move`/`moveq` to a register a load or divide is still writing | yes | yes | divide: the quotient wins | TOM/JERRY bug 13, JTRM v8 p.136; p.35 |
| 4 | a register write between two `mmult`s | yes | yes | warn only | JTRM v8 p.140 (unconfirmed) |
| 5 | `mmult` while an external load is still pending | yes | yes | warn only | JTRM v8 p.140 (unconfirmed); Software Reference |
| 6 | GPU/DSP started before its flags register was ever written | yes | yes | warn only | JTRM v8 p.59, pp.108-109 |
| - | GameDrive calls the cartridge hangs on | | | halts | `src/core/jaggd.c` (#1235) |

Rules 3-6 are #1309. Detail:

**3. Bug 13, "Scoreboard failure on successive writes".** The scoreboard protects reads, not writes (v8 p.35: "No
score-board protection applies to writes"), so when two instructions write one register and the first finishes later,
the first one's result lands last. `move`/`moveq` write their destination without reading it, so nothing holds them
behind a load or divide still writing it (`move rN,rN` reads rN and is not reported). Reported when the previous
instruction was a load or a `div` into that register, or -- with GPU/DSP pipeline timing on -- when the model's
scoreboard still has a load or divide pending for it.

Only loads and divides count, on the GPU and the DSP alike. This is narrower than "a move after any write to that
register" on purpose: bug 13 needs a write that finishes after a later instruction's, and only the scoreboard-held
results do that. These are not reported ([`gpu-timing-spec.md`](gpu-timing-spec.md)):
- ALU results (`add`, shifts, `sat*`, the moves themselves) and `mult`/`imult`: written back in the stage after
  execute, ahead of the next instruction's; the write-write is resolved by write-back priority (R1, R2).
- `imacn`/`resmac`: the sequence is atomic with the next instruction (R1).
- `mmult`: one atomic sequence whose sum is written like `resmac`'s when it ends (R17).

Bug 13's wording covers any two writes to one register, so a move after an ALU or multiply write could be read into
it. Those are intentionally not covered: on the timing the repo documents they cannot finish after the next
instruction's write, so a check for them would only log moves that are fine on the hardware.
The pipeline model tracks a pending result by register number only. If a flags store switches the register bank
while a result is pending, the move in the other bank writes a different register and is not reported: each switch
made with the checks on records the bank of what is still pending. With the checks off a switch only sets a flag (no
scan); if the option is then turned on, what is still pending is treated as of an unknown bank and not reported, so a
result from before the switch is never read against the wrong bank.
The pipeline model does not scoreboard a `div` in a taken jump's delay slot. The checks keep that one divide (its
register, in its bank, and when it is due) so a move into it a few instructions later is still reported; an
instruction that reads the register first waits for the quotient and ends it.
- External load right before: this core already makes the load data land last, in every mode (#811). The log says so.
  An external load further back is reported as pending (warn only), like a local one.
- Divide right before: strict puts the quotient back after the move, as the hardware would (16 ticks of divide,
  R15, against a one-tick move). Off and warn keep the move's value, as before.
- Local load, or anything further back (pipeline model only): warn only. Whether a local load's three-tick write-back
  lands after the move is not settled by the repo's docs.

**4. Register write between two `mmult`s.** v8 p.140 ("Lies and Damned Lies") lists MMULT spacing only as an
allegation, and the repo's docs do not give the window, so this is warn only and read narrowly: straight-line code
(no `jump`/`jr` between) with a register write after one `mmult` and before the next. `mmult` writing its own
destination and stores (which write no register) do not count.

**5. `mmult` with an external load pending.** Same p.140 allegation; the Software Reference's rule list also says no
LOAD before MMULT ([`jtrm-errata.md`](jtrm-errata.md) section C). Pending means the previous instruction was an external
(main bus) load, or the pipeline model still has one outstanding. Warn only: the wrong result is not described.

**6. Stale interrupt enables.** G_FLAGS bits 4-8 (D_FLAGS bits 4-8 and 16) enable the interrupts. If nothing has
written the flags register since reset when GO is set, the enables are whatever the boot left there until the program
writes them. The manual gives no reset value (this core starts them at 0), so this is warn only. Any write counts,
whatever its width or who made it. With the boot ROM on, the boot code's own writes count, so this fires mostly with the
BIOS skipped; a loaded savestate counts as written.

## Which instructions count as "previous"

Checks 3-5 compare each instruction with the one before it in program order. That includes the instruction in a taken
jump's delay slot: it is compared with the jump, and the jump's target with it. The history starts over when an
interrupt is taken (the handler's first instruction did not follow the interrupted one), when GO starts the processor,
and when the option is changed (an instruction run with the checks off is not remembered).

## Savestates

The per-instruction state is not saved, so the savestate format is unchanged. In strict mode a run slice that would
end right after a `div` followed by a `move`/`moveq` into its register runs that one more instruction, the way the core already finishes a load before a slice ends
(#811), so the quotient restore never has to cross a slice boundary or a savestate. Off and warn never extend a slice.
Code outside local RAM is read for this without side effects (main RAM, cartridge, $E00000); where it cannot be (I/O
space) the slice is not extended. An interrupt taken between the `div` and the move ends that: the handler's first
instruction waits for the next slice.
The logged-place table is not saved either: after a load a place may be logged again.
The pipeline model is not in the state either, so a load or divide it still has pending at a load came from the run
before it: check 3 and the `mmult` external-load check do not report it against the loaded program (nor read the bank
it was tagged with). What the loaded program issues itself is reported as usual.

## Gaps

- Check 3 strict covers only the instruction right after a `div`; a later move inside the divide's 16 ticks is logged
  (pipeline model on) but not changed.

## For tests

`gpu_hazard_places[8]` / `dsp_hazard_places[8]` (test ABI) count the places logged per kind since reset: 0 rule 2,
1 rule 1, 2 rule 3, 3 rule 4, 4 rule 5, 5 rule 6. See `test/test_gpu_ops.c` and `test/test_dsp_unit.c`
(`test_risc_hazards_1309`, `test_risc_hazards_review`).
