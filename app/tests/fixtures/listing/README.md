Listings for `app/tests/debug_listing_test.cpp` (#1313).

`game.prn` is laid out the way `rmac -l` writes a listing, column for column, but it was **written by
`make_listing.py`, not by rmac**: no Jaguar toolchain was at hand when it was made.  The layout follows rmac's
`listing.c` / `listing.h` at the commit pinned in `tools/jaguar-toolchain/PIN` (mwenge/rmac `50e66ea`):

- line number `%5d` at column 0 (blank inside a macro expansion, and on the very last line of the input, where
  `listeol()` runs at end of file without the line number having moved on);
- location `%08X` at column 7, printed only when the line emitted or reserved something; the section's own counter, so
  the GPU code after `.org $F03000` keeps counting from the 68000 code before it (`d_org` only sets `orgaddr` for
  GPU / DSP);
- the emitted bytes at column 17, two hex digits each, ten per row, with `xx` for a byte a fixup fills in; longer
  lines continue on rows with only the location and the bytes;
- `=%08X` at column 16 for an equate; the tag at column 38 (`@` macro expansion, `.` macro definition); the source at
  column 40, tabs kept;
- each page: a form feed (after the first), a blank line, the header
  `"%-40s%-20s Page %-4d    %s %s        RMAC %d.%d.%02d (%s)"` naming the file, the subtitle, a blank line.

`game-nopage.lst` is the same listing as `-l*` writes it (no pages).  `game.s` and `jaguar.inc` are its source.  The
opcodes are what the instructions assemble to as far as hand assembly goes; the tests only need them to be the bytes
the listing claims.  To check against the real assembler: `rmac -l game.s` and compare columns with `game.prn`.

Regenerate with `python3 make_listing.py .` from this folder.
