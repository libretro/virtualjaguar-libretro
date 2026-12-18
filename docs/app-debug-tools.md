# Debug tools in the standalone app

> Design record: issues #652 (GDB stub) and #833 (app).  The CPU debugger window (68000 / GPU / DSP registers with both
> RISC banks, disassembly, breakpoints, Break / Continue / Step / Step over / Run to cursor) is under **Tools > CPU
> debugger...**; F9 breaks or continues and F10 steps while halted (PR #924).

The app's **Tools** menu is a set of windows over the core's debug interface: Memory viewer and Palette (CLUT) editor,
Symbols, Cheat scanner, Object list (Object Processor), Blitter log, Bus timeline, Textures and an Audio scope.  None of it exists under
RetroArch: the interface is only handed to a frontend that asks for it (`VJ_CAP_DEBUG`, see
[`app-frontend-extension.md`](app-frontend-extension.md)).  Every window is a tool for developers and tinkerers; none
of them changes how the game plays unless you press an edit button.

For writing your own Jaguar code, start at [Homebrew workflow](#homebrew-workflow): start halted, set breakpoints by
name, watch a variable, and let the app reload your program every time you rebuild it.

## Pieces

| | file |
| --- | --- |
| the contract (C89, shared verbatim by core and app) | `src/debug/vj_debug_iface.h` |
| core side | `src/debug/vjdebug.c` (+ the halt pump in `src/debug/gdbtarget.c`, OP snapshot in `src/tom/op.c`, blit log in `src/tom/blitter_mmio.c`, `TexReplaceReload` in `src/tom/texreplace.c`) |
| app side, no ImGui | `app/src/debug/debug_session.{h,cpp}` (the UI thread's object: availability, breakpoints, the watchpoint, the Tools registry), `symbol_store.{h,cpp}` (the program's symbols, shared by every window), `source_listing.{h,cpp}` (an rmac listing and the byte matcher behind the CPU debugger's source lines), `file_watch.{h,cpp}` and `dev_boot.{h,cpp}` (reload-on-rebuild and the command line), `app/src/dev_workflow.cpp` (how a load arms the debugger) |
| app side, the core's half | `app/src/debug/debug_core.{h,cpp}` (owns the core's debug interface and wraps every entry point; emulation thread) and `debug_views.{h,cpp}` (the windows' requests and the buffers the emulation thread fills) |
| app side, ImGui | `app/src/debug/debug_ui.cpp` (Tools menu, halted bar, `addDebugTools`), one `*_ui.cpp` per tool, each with its pure logic beside it (`memory_view`, `cheat_scan`, `op_decode` / `op_view` / `op_render`, `texture_pack`, `blitter_log`, `audio_ring`) |
| a fake core for tests | `app/tests/debug_mock.h` |

## Halt model

All calls are made on the thread that runs `retro_run()` (the UI thread inline, the emulation thread when Settings > Interface > Emulation thread is on): between two `retro_run()` calls, or from inside the halt pump.

1. A breakpoint (or **Break**, F9) makes the core call `GDBHalt()`, which blocks **in place**, deep inside `retro_run()`.
   Every processor is frozen exactly where it stopped.
2. With an app host attached, `GDBHalt()` calls the host's `halt_pump` every iteration.  Threaded, the pump
   (`DebugCore::pump`) serves the debug lane, waits at most 4 ms and returns NONE, so the core's own loop keeps the gdb socket and
   the halt timeout; the UI mirrors the halt once per frame (`DebugSession::syncHalt`) and its verdict (continue F9, step F10)
   is tagged with the halt serial it saw, so a verdict for a halt that is gone is dropped (Detach and the content commands
   are lane posts that decide on the core's real state: "One rule for leaving a halt" below).  Inline the pump runs one UI
   frame (`App::haltedFrame()`: events, ImGui, present -- no emulation step) as before.  A halt gdb or the halt timeout ends is
   closed by `frameEnded()` after the frame, and a STEP the core never re-halted (the stepped instruction ended the frame) is
   closed the same way.
3. While parked, anything that would re-enter the core is held or refused.  Frame-lane commands (option changes, cheats,
   controller, SRAM autosave) wait in the queue and apply after Continue; the halt bar and the Core options tab say so (the
   periodic ones -- the SRAM autosave, the achievements idle -- are coalesced to one queued post each, so a long halt cannot
   grow the queue).  Save/load
   state and boot refuse with a toast.  Open, close, reset and disc changes release the halt first (threaded, the rule below) and then proceed (quit just resumes the core, below);
   inline they keep refusing.  Every UI call into the core (`EmuThread::call`, `advance`) gives up when a halt begins, so
   the window never waits on a parked core.  Audio is paused and cleared on the way out.  Closing the window while halted
   resumes the core (`beginQuit()` ends the pump within one wait; the pump answers CONTINUE and the host stays attached until the content unloads, so a gdb breakpoint that is still armed cannot re-park the core behind a socket with nobody to release it).

**One rule for leaving a halt (#1069, #1081 M1).**  A halt is only ever released with CONTINUE, and the app's host stays
attached while the core is inside `retro_run()`.  The app never answers the pump with DETACH: a DETACH drops the host
*inside* `GDBHalt()`, and when a gdb client's own `Z0` breakpoint is still armed the core hits it again at once and parks
behind the open socket with nobody to pump -- the mirror then reads "not halted", a threaded call waits until gdb continues,
and inline the window freezes.  So, threaded and inline alike:

- **Detach** (the halt bar, the Tools menu, the macOS menu; hardcore does the same): the app's breakpoint list is dropped, its
  entries are disarmed in the core, the pump answers CONTINUE, and the host itself is dropped by `frameEnded()` once the
  frame is over -- outside `retro_run()`, where the silent gdb host is put straight back if the stub is on.  If the core
  halts again before the frame ends (only gdb can cause that now: the app's breakpoints are gone), that halt needs the
  host, so the pending drop is cancelled and the bar shows "HALTED by gdb".  A Break or a new breakpoint before the drop
  has happened keeps the host too (the attach supersedes the drop): Detach, then Break, just works.
- **Reset, Open, Close, a disc change** (`App::releaseForCall`): the same release, but the list and the host are kept.  The
  enabled breakpoints are disarmed so the frame can end even with one in a hot loop, the command runs at the frame
  boundary, and the list is re-armed before the first frame after it (inside the same emulation-thread call for Reset and
  the disc commands, so a breakpoint on boot code fires after a Reset).  Open and Close replace the core, and the list is
  per game, so there is nothing to re-arm; a command that gave up (gdb halted the game again) re-arms from the UI thread.
- The call that follows a release gives up only on a halt NEWER than the one released (`DebugCore::releaseSerial()`), so a
  Detach made while a step is in flight waits for the step's re-halt to be released instead of giving up on it.
- A halt gdb's client holds is released the same way (the app and gdb share the halt: whoever answers first wins); a `Z0`
  in a hot loop then halts again, the content command gives up with "the debugger halted the game again", and the halt bar
  shows it.  Delete the breakpoint in gdb (or continue there) and retry.
- Quitting is unchanged: `abortHalt` answers CONTINUE on every pump until the frame ends and the unload drops the host.
4. Turning RetroAchievements **hardcore** on (from anywhere, including inside a halt) detaches, resumes and closes every
   tool; the Tools menu goes grey with the reason.

Without an attached host and without the GDB socket `GDBHalt()` returns at once, so a stale "break" can never hang the
core.  When the GDB TCP stub is on as well, either side may resume the machine; a TCP client disconnecting clears the
breakpoint tables as before (the app re-applies its list on the next attach).  A headless run has no UI to release a halt:
a halt gdb holds waits for the gdb client or a quit signal (below); a halt the app itself caused is released at once (inline only: with the emulation thread on, the headless loop does not release it).

## Homebrew workflow

The loop the tools are built around: edit, build, and the emulator is already sitting at your `main` with your
breakpoints in place.

```bash
virtualjaguar --break-at-boot --reload-on-change --break main --watch score:2:w game.cof
```

| what | where | command line |
| --- | --- | --- |
| **Break at start**: every load and every Reset halts at the 68000's first instruction, before anything has run.  Set breakpoints, then Continue (F9) | Tools > Break at start | `--break-at-boot` |
| **Reload when the file changes**: a rebuild of the loaded program is loaded by itself | Tools > Reload when the file changes | `--reload-on-change` |
| a breakpoint armed before the first instruction; repeatable | CPU debugger, Symbols | `--break [68k:\|gpu:\|dsp:]ADDRESS\|SYMBOL[+OFFSET]` |
| the memory watchpoint | CPU debugger, Symbols | `--watch ADDRESS\|SYMBOL[:LENGTH][:r\|w\|rw]` |
| take names from this `.cof` / `.abs`, or a `.sym` list | Symbols > Load... | `--symbols FILE` |
| show source lines from this rmac listing (`rmac -l`) | Symbols > Load listing... | `--listing FILE` |
| open the debugger at start | Tools > CPU debugger... | `--show-window cpu` |

The two Tools switches are settings (`debug.break_at_boot`, `debug.reload_on_change` in `config.ini`) and can be chosen
with no game loaded; the command-line forms apply to that run only and are not saved.  A `--headless` run ignores the
saved switches -- a script has no window to press Continue in -- and honours only the flags; it then releases each of
its own halts at once and runs on, which is what the tests use (with `--emu-thread on` a headless run does not release
them, as for any halt the app causes there).

**Break at start.**  The halt is armed on the emulation thread inside the load itself, after the new core is up and
before its first frame (`App::armDebugBootOnCore`), so the program counter is the reset entry: the BIOS's first
instruction when one boots, the program's own entry otherwise.  The CPU debugger opens on it.  It is the same one-shot
the GDB stub's `virtualjaguar_gdb_wait` uses, claimed as the app's own (`DebugCore::haltNextOwned`), so the bar says
"HALTED", not "HALTED by gdb".  RetroAchievements hardcore switches it off with the rest of the tools.

**Breakpoints survive a rebuild.**  Loading the program that is already loaded (Reload, reload-on-change, opening the
same file again) keeps the breakpoint list and the watchpoint, and the CPU debugger, the memory viewer and the Symbols
window stay open where they were.  Every breakpoint remembers the label it was set on, or just after (`main`,
`main+$12`; within $400 bytes), and after the reload it is moved to where that label is in the new build, so a
breakpoint on a function follows the function.  One set at an address with no label nearby stays at its address; one
whose label is gone stays where it was.  The list's green name is what it is tied to.  Loading a *different* program
drops the list, as before.  The list is armed in the new core before its first frame, so a breakpoint in start-up code
is not missed.

An offset into a function is only as good as the code before it: if you changed the lines above a `main+$12`
breakpoint, it now points at different instructions (or between two).  Breakpoints on labels are exact.

**Reload when the file changes.**  The app looks at the loaded file's size and modification time four times a second
and reloads once a changed file has held still for two looks (a linker writes its output in pieces; a missing or empty
file is never loaded).  It is a restart, like Reload: no auto-save is made or resumed.  With the emulation thread off
(inline), a halted core cannot be reloaded from inside its own halt, so the app releases the halt first -- breakpoints
and the watchpoint disarmed in the core, the list kept -- and reloads when the frame ends, a moment later.  If a gdb
client's own breakpoint halts the game again before that, the reload waits until the core next runs.

**Names everywhere.**  With symbols loaded (from the program itself, a `.cof` of the same name beside it, Symbols >
Load..., or `--symbols`) the CPU debugger shows a label in place of the instruction's bytes on the line it names, adds
`; name` to an instruction whose operand is a labelled address (`jsr $802340  ; draw_sprite`), accepts a name in **Go
to** (`main`, `main+$12`) and in the watchpoint box, and the halt bar says where it stopped (`68000 at $802022
main+$12`).  Equates count as names for exact addresses (a hardware register), never as the base of an offset, and an
equate below `$1000` is taken for a constant, not a place.

**Source lines.**  With an rmac listing loaded the CPU debugger shows `game.s:42  move.l (a0)+,(a1)+` beside each
instruction that came from the listing, and a panel under the disassembly with the line for the selected row (else the
program counter) and the lines around it.  See [Source lines](#source-lines).

### Watchpoint

"Who is writing over this variable?"  One watchpoint: a range of bytes and whether to stop on writes, reads or both.
The 68000 halts in the middle of the instruction that touches any byte of the range -- a long write that only overlaps
the last byte counts.  Set it in the CPU debugger's **Watch** row (an address or a symbol, a length, a kind), from a
row's menu in the Symbols window, or with `--watch`.  The halt bar reads "68000 touched $004000"; the CPU debugger's
listing is at the program counter, which has already moved past the instruction's opcode word, so the instruction that
did it is the one just above (step once to finish it).

Limits, all from the core's single slot (`watch_set` in `vj_debug_iface.h`, the same slot the GDB stub's `Z2`/`Z3`/`Z4`
use): **one** watchpoint at a time, and **68000 bus accesses only** -- a write by the GPU, the DSP, the blitter or the
Object Processor does not trigger it.  A gdb client that already holds the slot keeps it (the app's request is refused
and says so).  Detach clears it with the breakpoints; it survives a rebuild like they do.  With the watchpoint unset
nothing is checked: the six 68000 access functions test one flag that is false.

## Memory and the poke policy

`peek` is `JaguarReadByte(..., DEBUGGER)`.  `poke` is all-or-nothing and policy-checked (see `VJ_DBG_POKE_*` in the header):
RAM-like regions are free, ROM and `$DFFF00-$DFFFFF` are never written, other registers need "Allow register writes",
and the six side-effecting registers need a second, separate confirmation.  Register space is written as aligned 16-bit
words.

A `DEBUGGER` read must not act on the machine: a peek of the blitter's registers (`$F02200`-`$F0229F`) does not charge
the 68000 or close the blit's busy window the way a CPU read does (`BlitterReadByte`).

`bus_last` (appended after `watch_clear`; check `size`) copies the bus profiler's last closed frame into a
`vj_debug_bus_frame` and returns 1, or 0 while the profiler is off.  The headless agent session
(`test/tools/vjagent`, [`agent-session.md`](agent-session.md)) is a second host of this interface: it reports it
from `advise`.

## How the windows plug in

`DebugSession` (`debug_session.h`) is the registry.  Each tool file contributes one `DebugProvider` --
`registerTools` (runs once: puts its entry in the Tools menu in place of the greyed placeholder and hooks the
forced-close path) and `draw` (runs every UI frame, also during a halt; the window checks its own open state).
`addDebugTools(App&)` in `debug_ui.cpp` is the single place that lists them, so adding a tool is one `addProvider`
call.  Nothing else in the app calls a tool's draw function.

Every window follows the same rules:

- **Greyed with a reason** when `DebugSession::enabled()` is false: the core did not offer the interface, no game is
  loaded, or RetroAchievements hardcore is on.  The Tools menu shows the reason on its first line.
- **Live refresh at 10 Hz** while the game runs, and **once per request** while it is paused or halted.  Each window
  keeps the `refreshSerial()` it last drew and re-reads when it changes; the serial also bumps after a state load, a
  reset, a content change, a halt and every poke, so a paused game costs nothing and a loaded state shows at once.
- **Opaque, resizable windows** placed through `ui::nextWindow`, text that wraps rather than clips.
- Core calls follow the **Threading** rules below.

Developers can open a window at start-up with `--show-window memory|bitmap|palette|scanner|objects|blitter|bustimeline|textures|scope`
(with `--screenshot PNG` for a picture); it works with the emulation thread on too.

### Threading

Only the thread that runs `retro_run()` calls the core, and no window ever does.  Inline that is the UI thread and the
rules below cost nothing; with the emulation thread on they are what keeps the windows off the core:

- **Periodic readers** (Memory, Palette, the CPU window's registers and disassembly, the Object list, the Blitter log, the Bus timeline,
  the scanner's live column) set a `DebugViews` request -- a memory range, a register set, a disassembly window -- and
  read the buffer the emulation thread filled after the last frame.  A changed request, or a content switch (an epoch
  that bumps when the core hands over a new interface), invalidates its buffer, so a window never draws the previous
  game's bytes.  A paused game still fills: the UI's `wakeViews()` posts one fill to the emulation thread.
- **One-shot actions** (poke, register edit, arm the OP snapshot, enable the blit log, texture pack reload, attach, the
  scanner's 2 MB scan pass) go through `EmuThread::debugCall` and wait at most one frame.  Slower work whose result
  the window picks up later (the CPU window's backwards disassembly walk) is posted (`CoreJob`) instead.
- Break, Step, breakpoints and the GDB stub work with the thread on too: the halt pump runs on the emulation thread
  (`DebugCore`), the UI mirrors the halt once per frame, and every UI call into the core gives up while the core is halted.

## The tools

### Memory viewer and Palette (CLUT)

Memory viewer: a hex / ASCII grid over every bus region the core lists (DRAM, cartridge, BIOS, TOM and JERRY
registers, CLUT, line buffers, GPU and DSP RAM).  Values are big-endian bus order, shown as 8-, 16- or 32-bit cells.  It has
go-to, back, "Follow pointer", an incremental hex / text search, change highlighting between refreshes, an in-place
editor (click a cell, double-click or Enter, type hex) and **Add as cheat** for the selected cell.

The **Bitmap** mode previews graphics at any mapped address, including cartridge, GPU and DSP RAM, through the
same pixel decoder as Object list. Set width, height (0 = complete rows to the region end), 1/2/4/8/16/24 bpp and
Auto (VMODE), CRY, RGB16 or Mixed colour. Indexed depths use the live CLUT at `$F00400`; enter another CLUT address
and press Enter to inspect a staged palette. Rows are tightly packed (sub-byte rows round up to a byte);
Jaguar 24 bpp uses four bytes per pixel. Previews are capped at 4096 by 1024 pixels.

**Guess width / depth** samples at most 64 KiB from the start address. The five buttons rank byte-row similarity,
with a preference for phrase strides and shorter equal-scoring harmonics, and show widths for the selected depth.
The depth hint compares even/odd byte distributions: similar suggests 8 bpp, distinct suggests CRY16;
uniform or ambiguous data is inconclusive. These are heuristics, not format detection.
Left/Right changes width by one pixel (Shift: eight); Up/Down nudges the address by one row (Shift: one phrase).
**Export PNG** writes the current preview to the editable path (initially `<data>/debug/bitmap.png`).
**Open as OP object** opens a synthetic object in Object list for phrase-aligned addresses and whole-phrase widths
within OP size limits; it does not write an object into the game. Width/depth guesses run on request and preview
refreshes run on the emulation thread, including while paused or halted.

The **Palette** window shows the 256 CLUT entries as swatches (CRY or RGB16, your choice, since indexed objects can be
either depending on the video mode), the raw word, and an editor with a colour picker.  The CLUT is mirrored in two tables
(`$F00400` and `$F00600`); an edit writes both.

**Write policy** (enforced by the core's `poke`, so no window can bypass it):

| address | rule |
| --- | --- |
| DRAM, GPU RAM, DSP RAM, line buffers, CLUT | writable |
| cartridge, BIOS | never (read-only) |
| `$DFFF00-$DFFFFF` (BUTCH, the CD registers) | **always blocked**, reads are fine |
| other hardware registers (TOM, GPU / blitter, JERRY) | only with **Allow register writes** ticked; written as aligned 16-bit words |
| `B_CMD` `$F02238`, `G_CTRL` `$F02114`, `D_CTRL` `$F1A114`, `OLP` `$F00020`, `LTXD` `$F1A148`, `RTXD` `$F1A14C` | **always blocked from the app's windows**: writing them starts a blit, starts or stops a processor, moves the object list or pushes serial data.  The core would accept them behind a second `VJ_DBG_POKE_DANGEROUS` flag; no window sets it |

A write is all or nothing: if any byte of the range is refused, no byte is written, and the status line says why.  The
Palette editor also needs the register switch (the same checkbox), to keep a stray click from recolouring the screen.
Reads use the side-effect-free byte path (`JaguarReadByte(..., DEBUGGER)`), so looking never acknowledges a CD or DSP interrupt.

### Cheat scanner

Finds the address of a value that changes while you play.  It snapshots the 2 MB of main RAM, searches 8, 16 or 32-bit
big-endian values (signed or unsigned, aligned or not), and narrows with *Unknown initial value* (first scan only), *Equal*, *Not equal*, *Greater*, *Less*,
*In range*, *Changed*, *Unchanged*, *Increased*, *Decreased*, *Increased by* and *Decreased by*.  Undo steps back one narrowing.  Double-click a
candidate's value to poke it, or **Add as cheat**: the result goes into the Cheats window through the same
`CheatManager` as codes typed by hand, so it can be switched on and off, and hardcore blocks it exactly like any other cheat.
Only the first 1000 candidates are listed; the rest are kept and shown once the search is narrower.

### Symbols

Tools > Symbols... lists the names and hex values from a `.cof` or `.abs` (#1195), with a search box that matches a name
or the digits of a value (`$` or `0x` is optional) and columns that sort.  The symbols come from, in order: a file picked
with Load... (or `--symbols`), the loaded content itself, then a `.cof` with the same name beside the content, which covers running a
`.j64` or `.rom` from the same link.  Reload re-reads after a relink, and so does every load of the program.  The table
is the session's (`SymbolStore`), shared with the CPU debugger's labels and the breakpoints' names; nothing is read until
a window, a breakpoint or the command line asks for it.  A row's menu also sets the watchpoint on that address.

The checkbox in a row sets a breakpoint on the processor that runs the address: `$F03000-$F03FFF` is the GPU,
`$F1B000-$F1CFFF` the DSP, anything else the 68000.  GPU or DSP code run from main RAM needs the row's context menu, which
offers all three, plus the CPU debugger, the memory viewer and copying.  Double-click a name for the CPU debugger.  Odd
values and values past 24 bits cannot be a program counter, so their breakpoint controls are greyed.

The parser (`symbol_table.*`) reads what `rln` writes: 12-byte COFF records with a string table, or 14-byte `.abs` records,
whose names stop at 8 characters.  `rln` keeps a table only with `-s` (globals) or `-l` (locals too).  The header of a
`.cof` linked without them still counts its symbols, so a table missing from the file is reported, not treated as damage.
Standard 18-byte COFF records are accepted too, tested on a synthesized file only.  `$601A` programs are relocated at load,
so their symbols are not read.

A file that is not a `.cof` or `.abs` is read as a plain text list (`parseSymbolList`), one symbol per line, the address
in hex with or without `$` / `0x`: `00802000 start`, `$802010 loop`, `init = $802028`, `msg: 0x80202E`, `BG equ $F00058`
(an equate), and `nm` output (`00004000 b score`: the letter gives text, data or bss).  `;` starts a comment, and lines
starting `#`, `*` or `//` are skipped.  When both words could be hex (`ABCD DEAD`) the address comes first, except after
`equ` / `set`, `=` or a label's `:`, which put the name first (`FACE equ DEAD` is `FACE` = `$DEAD`).  A file with more
lines it cannot read than lines it can, with binary bytes in it, or with more than 1048576 symbols, is not a list.  A `.sym` beside the content is
looked for after a `.cof`.

### Source lines

Symbols > **Load listing...** (or `--listing FILE`) reads an rmac listing, the file `rmac -l` writes (`game.prn` by
default; `-lgame.lst` names it).  With none picked, a `.lst` or `.prn` with the content's name beside it is used.  The
Symbols window's status line says what was read ("44 source lines, 92 bytes of code from game.prn"), and **Reload**
reads it again after a rebuild, as every load of the program does.

The CPU debugger then shows, beside each instruction that came from the listing, the file, line and source text
(`game.s:14  jsr init`; the tooltip has the full line), and a panel under the disassembly with that line and up to three
either side of it, for the selected row or, with none selected, the program counter.  A macro's expanded line is shown with the
number of the line that invoked it (marked `+` in the panel); an included file's lines show that file's name.  In a small window the panel gives way to the
disassembly.

**Matched by content, not by address.**  An rmac listing gives each line's location within its section, not where the
code ends up: the linker moves the text, and code a program copies into GPU RAM (`$F03000-$F03FFF`) or DSP RAM
(`$F1B000-$F1CFFF`) runs at an address the listing never mentions (a `.org` there only changes the labels).  So the
matcher (`source_listing.*`) indexes the bytes each line emitted, in runs of contiguous code, and a row is looked up by
the bytes the CPU debugger already read for it: the row's own instruction plus the rows before and after it, compared
along the run.  Bytes the listing could not know (`xx`, a relocated address or a forward reference) match anything, and a
line is only named when at least four known bytes agree.  The same code in two places in the listing (a macro used
twice, a copied routine) is reported as "the same code is in 2 places" unless the listing's own location equals the
address, which settles code that runs where it was assembled.  A patched byte breaks the match for that instruction only.

What is read: the numbered rows (line number, location, up to 10 bytes per row with continuation rows for longer
data), the macro (`@`), `rept` (`#`) and false-conditional (`-`) tags, page headers (`\f`, title, source name and
subtitle) and the unpaginated `-l*` form.  An included file is recognised when its line numbers restart at 1
after an `.include` line and end when the includer's numbering continues.  rmac lists a line once it has read the next
one, so a page header names the file of the line after the page's first row, and the parser takes it as that; a header
also names the source when the listing has another name (`-lNAME`).  One case only a header can settle: an include on
line K of a file of exactly K lines, whose includer goes on with the number the included file's next line would have.
Without a header in the way (`-l*`) those lines stay with the included file.  Equates (`=00F00058`) and `ds` space carry
no code.  The test fixture (`app/tests/fixtures/listing`) is written by hand to the column layout in rmac's
`listing.c`, not produced by rmac itself; a listing from a real rmac build that does not parse is a bug worth filing with
the file attached.

### Object list

Decodes the display list the Object Processor walked.  The core arms a one-shot capture and, at the top of the next field
(before the OP rewrites `HEIGHT`, `DATA` and `REMAINDER` while it draws), reads the **whole** list from DRAM: links followed,
both arms of every branch object, each object once, up to 1024.  The window shows every object (bitmap, scaled bitmap, GPU,
branch, stop) with its fields decoded per the JTRM, renders bitmap objects (1, 2, 4, 8, 16 and 24 bpp; CRY, RGB16 or
mixed; the CLUT for indexed ones; TRANS and REFLECT honoured) into a zoomable preview, outlines the selected object over
the game picture, exports a bitmap to PNG, and has a pixel painter that writes RAM only (never registers, whatever the
Memory window's switch says).  **Live** re-arms at the refresh cadence; **Arm snapshot** takes one now (a paused game needs a
frame to complete it, so the window offers *Step a frame*).

Fallback: if the core returns no snapshot (an older core, or no list yet), the window walks the list from `OLP` through DRAM
instead and dims those rows: they are read after the frame, so `HEIGHT` / `DATA` may already be advanced.

### Blitter log

The last 256 blitter launches the core logged (command, A1 / A2 base, flags, pixel and step, `B_COUNT`, which engine ran it,
the frame), newest first, with a decode of the selected launch and the live blitter registers.  The core only logs while the
window is open.  *Freeze* stops the list updating; launches that scroll out of the ring between refreshes are counted as missed.

### Bus timeline

Who owned the main bus when, in the newest frame: one row per master (68000, GPU, DSP, blitter, OP, DRAM refresh,
idle) over a scanline range, a colored bar per span with its start, length, billed clocks and scanline on hover, and
each master's share of the range below.  The core records only while the window is open and not collapsed
(`bus_timeline_enable`, ahead of the core option); *Freeze* holds the picture and *Zoom* widens the rows.  Every span is a charge of the DRAM Timing
model, so set DRAM Timing to `measured` or the rows read idle.  What a span means and the same data as CSV / JSON:
[`bus-timeline.md`](bus-timeline.md).

### Textures

A browser for the core's texture dump (`virtualjaguar_texdump`, `docs/texture-dump.md`).  It turns dumping on, shows the
tiles the game has copied (thumbnail, size, bpp, first frame, palette sightings), exports a tile's PNG, and **replaces** its art:
the PNG you choose is copied into `<system>/vj_texpacks/<CRC32>/<hash16>.png`, the replacement option is enabled, and the core
re-reads the packs (`texreplace_reload`).  Dumps go to `<system>/vj_texdump/<CRC32>/`.

Scope and limits: only what the **blitter copies as 16 bpp source windows** is captured and replaceable (sprites, tiles,
UI).  Anything the GPU computes (Doom's texture mapper, most 3D) is out of scope, as it is for the dump itself.  Replacement
art must be an 8-bit PNG of exactly the tile's size (or exactly twice it with Internal Resolution at 2x).  The list is read from the manifest about once a second (and after a state load or
reset), not on every frame.

### Audio scope

Left and right waveforms and peak meters of the audio block the core produces, tapped in the app before volume and mute.
App only: nothing is recorded and the core is not involved; while the window is closed the tap is one flag test per audio block.

### Hardware-state dump (Tools > Dump hardware state)

`hw_dump()` (appended to `struct vj_debug_iface`) returns the whole machine decoded into named fields, as text or JSON:
TOM video mode and timing with the derived line and field rates, the display list walked from `OLP` with loop detection,
the blitter, JERRY timers and I2S, interrupt routing, both GPU/DSP register banks and the 68000.  It only reads, so it
can be called every frame without changing the emulation.  **Tools > Dump hardware state** takes one at the next frame
boundary (or at once while halted) and writes it as JSON to `debug/<game>_hw_frame<N>.json` in the app's data folder
(the same folder as the Objects window's PNG export); a toast names the file.  The item is greyed out when the core has
no `hw_dump` or the debug tools are off.  `test/tools/vjbench --dump-hw N` writes the same dump from the command line.
Fields and guarantees: [`hw-state-dump.md`](hw-state-dump.md).

## Break, continue, step (F9, F10)

**F9** breaks into the game at the next instruction of the 68000 (or continues when already halted); **F10** steps one
instruction while halted (it does nothing otherwise).  The Tools menu and a "HALTED" bar over the picture show the same
actions plus **Detach debugger**, which clears every breakpoint and the watchpoint and resumes (with the GDB stub enabled the silent host is back one frame
later, see below).  While halted the tool windows keep drawing and
refreshing, so you can read memory, palette and registers of the frozen machine.  Breakpoints are per game: they are dropped when
a different game loads, and kept -- moved to their symbols -- when the same program is loaded again
([Homebrew workflow](#homebrew-workflow)).

## Hardcore (RetroAchievements)

Hardcore turns the whole Tools menu off: the entries grey out with "RetroAchievements hardcore is on", every open window
closes, the session detaches and any halt resumes.  Turning hardcore on from inside a halt does the same.  The scanner's
cheats are ordinary cheats, so the Cheats window's own hardcore block applies to them too.

Hardcore also locks the GDB stub (`virtualjaguar_gdb_stub`) to `disabled`: the lock is applied at the next load, because the
core reads the stub options only then.  **Turning hardcore on while the stub is enabled reloads the game** (a restart is
what hardcore needs anyway, and the reload is the only way the lock reaches the core and the socket closes); the log says
`[ach] hardcore on: reloading the game to close the GDB stub`.  If hardcore turns off mid-game the stub stays disabled until
the next load.

## Several app instances

Each process has its own session and windows.  The system folder (and with it `vj_texdump` / `vj_texpacks`) is shared between
copies, so the Textures window **disables dumping in extra copies** (instance 2 and up) to stop two processes writing one
manifest; browsing and replacing still work there.  Memory, scanner, objects, blitter and scope are per process and need no care.

## With the external GDB stub

The built-in debugger and the GDB TCP stub (`virtualjaguar_gdb`) share one set of halt machinery and one breakpoint table.
`attach()` initialises the tables **without a socket**, so the app works with the option off; with it on, both can be used:
either side may resume a halted machine, and a GDB client disconnecting clears the table (the app re-applies its list on the next
attach).  With no app host and no GDB client attached, a halt returns at once and can never hang the core.

Whenever the stub is enabled the app keeps a **silent host** attached (logged as `[debug] gdb host attached (silent)`): it
never halts anything by itself, it only makes a GDB halt visible -- the halt bar says "HALTED by gdb", F9 continues, calls
into the core give up instead of hanging, and quitting resumes the core.  It is attached on the emulation thread inside the load,
before the first frame.  Two consequences:

- **`virtualjaguar_gdb_wait`** parks the boot even before a GDB client connects; the UI stays
  live, the halt bar shows it, and F9 (or **Detach**) continues.  A client that connects later asks `?` and gets `S05`.
- **Detach debugger** drops every app breakpoint and, once the frame is over, the host; with the stub still enabled the
  silent host comes back before the next frame (it re-attaches on the emulation thread, so a gdb breakpoint is never
  missed).  Pressed while a gdb client holds a halt, it continues that halt ("One rule for leaving a halt" above): a `Z0`
  the client left armed halts the core again at once, and the app shows that halt too.  Detach
  does not close the stub; turn the option off and reload for that.  Breakpoints you want after a Detach are set again.
- **Quitting** resumes the core with the host kept attached (a gdb breakpoint hit again on the way out is answered
  at once), then closes the socket.  A **headless** run that gdb holds halted
  waits for the gdb client or a quit signal: SIGINT or SIGTERM ends it cleanly (exit 0, the socket closed); a second
  signal kills it at once, in case the core is wedged.
- **While halted, `rc_client_idle` does not run** (it is a frame-lane post, coalesced to one in the queue): the
  RetroAchievements pings and retries resume after Continue.  A halted game is not being played, hardcore never
  coexists with a halt (it locks the stub and detaches), and nothing is evaluated on frozen memory, so nothing is lost.

## Cost when you are not looking

Detached, nothing on a per-instruction or per-pixel path looks at the interface: attaching stores a pointer, and the
instruction hooks stay the shipped GDB `gdbArmed*` gates.  The only new always-present work is one global test per
`OPProcessList` call and one per blitter launch, both a plain load and branch.  All tool state is host-transient: no savestate
field, nothing the emulated machine can observe (the core test hashes the frame and all of main RAM with every tool on and off).

## Testing

`debug_session_unit` (logic against the mock; label `emu_thread`: the verdict serial, `frameEnded`, detach and quit mid-halt, the lane
order of Detach and Attach) and `debug_e2e` (real core, inline); `debug_views_unit` (the request table, the buffers and
the epoch, under ThreadSanitizer too) and `debug_views_threaded` (the real core on the emulation thread: the views equal
a `debugCall` peek, a paused request fills with no frame run, the first read after a reload is the new ROM, inline and
threaded give the same Dram view).

The halt on the emulation thread: `emu_thread_unit` (`testCallGivesUp`, `testAdvanceGivesUp`, `testServeDebugLane`),
`emu_commands_unit` (`testDebugLaneWait`) and `debug_e2e_threaded` (the real core on a threaded `EmuThread`, wired as `App`
wires it: break, step, continue, detach, hardcore and quit mid-halt, every UI operation within 50 ms while the core is parked,
the 3 s join, and -- sections 13 and 14 -- a Detach and a Reset while a gdb client holds a `Z0` halt in a hot loop, threaded
and inline: the re-hit stays visible, the Reset returns, an app breakpoint survives a Reset).  `debug_session_unit` pins the
rule against the mock (a Detach inside a halt answers CONTINUE and drops the host at the frame end, a new halt cancels the
drop, a release keeps and re-arms the list, the release serial).  The GDB stub: `gdb_threaded_halt` (a gdb client finds the headless app halted at boot, reads memory and
continues; SIGTERM mid-halt exits cleanly; `gdb_inline_halt(_hardcore)` run the same inline), `debug_on_threaded`,
`gdb_enabled(_threaded)` (the silent host attaches at load), `gdb_hardcore_locked_*` and `gdb_hardcore_flip_*` (hardcore locks the
stub; a mid-game flip reloads).

The developer loop: `debug_dev_unit` (the symbol store on synthesized tables, the watchpoint, a list carried across a
rebuild and moved to its symbols, the boot halt the app owns, the file watch, the command line), `dev_workflow_e2e` (the real app, headless: the halt before the first frame with
the frame hash unchanged, breakpoints by name, address and offset, `--symbols` with a `.cof` and a `.sym` list, `--listing`, the watchpoint by name), `debug_listing_unit` (the listing parser on the fixtures, paginated and `-l*`, includes and macros, and the matcher: relocated code, a copy in GPU RAM, duplicated code, a patched byte), `debug_symbols_unit` (also the `.sym` list formats), and the core's `test/test_debug_iface.c` part W (a write watch around the stack halts with the
watched address, and never again once cleared).

Per tool, a unit test over the pure logic
(`debug_memory_unit`, `debug_scan_unit`, `debug_op_unit`, `debug_texture_unit`, `debug_blitter_unit`, `debug_bus_timeline_unit`), a headless ImGui smoke test
of each window over the mock (`debug_memory_ui_smoke`, `debug_scan_ui_smoke`, `debug_cpu_ui_smoke` section 5c: source lines on relocated 68000 code with no core call) and end-to-end runs on the public `yarc.j64`
(`debug_scan_e2e`, `debug_op_e2e`: at least one bitmap object comes from the core's snapshot itself); and the core's
`test/test_debug_iface.c`.
