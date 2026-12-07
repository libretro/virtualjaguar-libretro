# Virtual Jaguar v3.14.0

The app's picture is sharp again when smoothing is off, JERRY timers count
down when read, and homebrew developers get two new diagnostics: hardware
hazard checks and GameDrive SD card timing measured on a real console.

## App

- The game image honours the scaling filter. With smoothing off, or with
  integer scaling on, the picture uses nearest-neighbour sampling; before, the
  UI renderer's linear sampler blurred it regardless of the setting. A new
  install without a saved shader choice starts with shaders off, so the
  default picture is unfiltered. A preset you selected keeps its own filtering
  (#1236, #1237).
- `--alpine` is accepted, so JagStudio's `build.bat` launches the app instead
  of it exiting with an unknown-option error. Like the original Virtual
  Jaguar's Alpine mode, it boots without the BIOS for that run (#1228, #1245).

## Emulation

- Reads of the JERRY PIT registers (`$F10036`-`$F1003D`) return the live
  counts instead of the programmed reload values, so code that times itself
  with a JERRY timer sees the counter move, as on a real Jaguar (#1226, #1227).

## For homebrew developers

- **Hardware hazards** (`virtualjaguar_hw_hazards`, Diagnostics; off by
  default). *Warn* logs, once per place, code the Atari documentation calls
  unreliable but the core would otherwise run cleanly. *Strict* also behaves
  as the console does. Checks:
  - a flags store in a taken jump's delay slot that switches the GPU/DSP
    register bank (JTRM v8 p.140), and an indexed load/store in a jump's delay
    slot with interrupts enabled (logged only) (#1233);
  - GameDrive calls the real cart hangs on: `GD_FileRead` into an unaligned
    buffer or past the end of the file, `GD_FileOpen` with five files already
    open, and a second `GD_DebugString` with nothing reading USB. Strict halts
    the 68000 there, as the cart does (#1235).
- **GameDrive SD timing** (`virtualjaguar_jgd_sd_timing`; off by default).
  `GD_FileOpen`, `GD_FileSeek`, `GD_FileRead` and `GD_FileWrite` take the time
  measured on an NTSC console's GameDrive (about 305 KB/s for reads), with
  interrupts running during the call. Off, they complete at once as before
  (#1242). A pending wait is not kept in savestates, so loading a state
  (including run-ahead and rewind) finishes the current call at once, and a
  reset no longer carries a pending wait into the next call.
- A native 68000 C debugger sample in `tools/jaguar-toolchain/native-c/` builds with GNU m68k
  cross-tools and has a `make smoke` breakpoint check (#1230). The README and
  website link to JagStudio (#1229).

## Platforms and packaging

- The Windows ARM64 core links with explicit PE exports, picks SIMD tests by
  the compiler's target, and packages only the DLL and its symbols (#1225).
- The core builds for Switch 2 (libounce) in CI. This release has no Switch 2
  download (#1241).

## Compatibility and limitations

Core options and v17 savestates carry over from 3.13.1. Both new options are
off by default; with them off the emulated machine is unchanged apart from the
JERRY timer readback.

The cart boot matrix (155 titles) and the CD boot matrix (28 cases) were
regenerated on this release's build: no title moved backward against v3.13.1,
and none moved forward. The hand-run audio checks against the private ROM set
pass (Skyhammer and Iron Soldier 2 without clipping, Iron Soldier 1 present).
The public regression set (jagniccc, yarc: pixels, determinism, frameskip,
savestate and rewind) passes on Linux x86_64, Linux aarch64 and macOS arm64.

Sparkle and WinSparkle self-update support remains opt-in; the downloads of
this release do not include an updater.

Store availability is separate from this GitHub release. No commercial games
are included; supply your own game files.
