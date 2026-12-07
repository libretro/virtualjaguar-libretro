# Virtual Jaguar v3.15.0

DRAM Timing gains a third setting, *Measured*, whose bus costs were fitted to
probe runs on a real NTSC Jaguar. It is experimental and off by default; with
it off, emulation is the same as 3.14.0.

## Emulation

- **DRAM Timing = Measured** (`virtualjaguar_dram_timing=measured`; the default
  stays *disabled*). The existing *enabled* setting charges bus time from the
  documented DRAM cycle lengths. *Measured* replaces those with costs fitted to
  bus-probe cartridges run on one NTSC console (#1243, contributed by
  slaapliedje; reviewed and extended in #1246):
  - a 68000 bus cycle costs by where it goes: cartridge ROM by ROMSPEED, DRAM
    by fetch, read or write, plus a penalty when the cycle changes DRAM row;
  - a taken branch pays for the prefetch it throws away;
  - a blit stalls the 68000 for its measured duration (a fill about 2.2 system
    clocks a phrase, a copy 11.4, a copy that also reads its destination 13.7),
    and the GPU waits a running blit out. This works without also turning
    Blitter Timing on;
  - GPU and DSP accesses to ROM and DRAM take 68000 bus time, and those
    processors read the horizontal counter and the timers at their own position
    in the frame.
- Limits of this mode: the constants come from one NTSC console, and PAL is not
  fitted. Like *enabled*, it switches DSP Idle-Loop Fast-Forward off and costs
  performance. It is a setting for timing investigation, not a recommended
  default.
- A console reset now clears the 68000 bus-stall debt that DRAM Timing and
  Blitter Timing keep. A blit or object-processor charge still owed when the
  reset arrived could hold the 68000 off the start of the new boot, by up to a
  field. With both options off there is never any debt, so nothing changes.

## Tests and packaging

- The 68000 PC profiler that came in with the Measured work (`VJ_PCPROF`) is
  compiled only into trace builds (`make TEST_EXPORTS=1`). Its tables, about
  1.5 MB, are no longer part of the shipped core.
- GL qualification accepts colour-adjustment presets whose default parameters
  are identity (color-mangler, image-adjustment) rendering the same picture as
  shaders off. Since 3.14.0 samples the game image nearest-neighbour, that is
  the correct result, and it had failed the Linux run of the 3.14.0 release
  build (#1250). The two test-pattern presets, which pass the picture through
  at their default selector, join that list.

## Compatibility and limitations

Core options carry over from 3.14.0. Savestates stay at v17: states from
3.14.0 load, and states written by this release end with an extra block that
holds the Measured mode's bus position, so run-ahead, rewind and netplay stay
deterministic in that mode.

The cart boot matrix (155 titles) and the CD boot matrix (28 cases) were
regenerated on this release's build: no title moved backward against v3.14.0,
and none moved forward. The hand-run audio checks against the private ROM set
pass (Skyhammer and Iron Soldier 2 without clipping, Iron Soldier 1 present),
at the default setting and with DRAM Timing set to Measured. With DRAM Timing
disabled, all 160 ROMs of the private corpus produce the same picture and
sound as the 3.14.0 build, frame for frame over 600 frames. A state saved by
3.14.0 loads and runs in this build.

Known limitation of Measured mode, found by a second cart sweep run with it
on: every row classifies as it does at the default setting except the nine
dumps the boot ROM rejects (real BIOS only). At the default setting the boot
ROM shows its red reject screen and halts. In Measured mode the one dump
checked further (Iron Soldier (1994) [a1]) shows the same full reject screen,
but the 68000 does not reach the boot ROM's halt within 3000 frames; the other
eight had not reached it when their runs ended at 1300 frames. Carts the boot
ROM accepts start later in Measured mode than at the default setting (frame
761 instead of 492 for one title).

Sparkle and WinSparkle self-update support remains opt-in; the downloads of
this release do not include an updater.

Store availability is separate from this GitHub release. No commercial games
are included; supply your own game files.
