# Virtual Jaguar v3.17.0

This release expands the homebrew development and debugging tools, improves desktop behavior, and fixes music timing in the experimental Measured mode.

## Development and debugging

- Per-processor hot-spot profiling and a performance adviser (#1322, #1316).
- GPU/DSP instruction traces with stall gaps, bus ownership timeline, per-access traces and DRAM page counters (#1327, #1329, #1319).
- Hardware hazard checks, deadlock reports and hardware-state dumps (#1317, #1318, #1328).
- GDB stub stepping, register inspection and breakpoints, RMAC source listings, and a JSON-lines `vjagent` debug session (#1330, #1321, #1320).
- GPU/DSP microbenchmark scheduling and validation improvements (#1373, #1374).

## Emulation and desktop

- Correct Cybermorph and BattleSphere music with Measured timing (#1365).
- Improve polling-loop detection and timeline capture across state restores (#1335, #1336, #1338).
- Improve hidden-window pacing, debugger halt state, bus capture and object highlighting. Add tray and update settings (#1349, #1350).
- Register ROM, ABS and COF file types on macOS (#1366).

## Distribution and testing

- Signed Sparkle and WinSparkle downloads for stable and nightly builds, with protected update publication (#1341, #1352, #1357).
- Improve installer rolling-channel resolution, WinGet qualification on x64 and ARM64, and Scoop manifest alignment (#1351, #1371, #1375).
- Require observed automatic frameskip in public ROM regression tests (#1372).
- Updated documentation and website, with Jaguar CD and RetroArch guides and the stable desktop release highlighted (#1332, #1354, #1369).

## Release qualification

- Regenerated all 155 cartridge rows and 28 CD boot cases. Both compatibility matrices show zero backward moves versus v3.16.0. CD cases that initially hit the wall-clock cap under concurrent host load were remeasured with the same 3000-frame budget and a 300-second cap; pre-existing failures remain recorded.
- The local core regression suite passed with three optional corpus/tool checks skipped. The acid suite matched all 152 baseline cases (149 passed, three known failures), with zero regressions. Private-ROM audio clipping and presence checks passed.
- Fixed a Store-build recording test configuration, a headless playlist modal hang, and installer profile readability during Mac App Store qualification. The affected app tests passed on both macOS architectures.
