#!/bin/sh
# Rebuild src/bios/budboot/budboot.c from src/bios/budboot/budboot.asm.
#
# Upstream builds budboot with its own assembler (jagasm -fr).  This script
# uses GNU binutils for m68k instead, which every Linux distribution ships
# (Debian/Ubuntu: apt-get install binutils-m68k-linux-gnu), after a
# mechanical syntax conversion (rmac2gas.py).  Set M68K_PREFIX for another
# toolchain triplet.
#
# Usage: tools/budboot/build.sh            (run from the repository root)
set -eu

PREFIX="${M68K_PREFIX:-m68k-linux-gnu-}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SRC="$ROOT/src/bios/budboot/budboot.asm"
OUT="$ROOT/src/bios/budboot/budboot.c"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

python3 "$HERE/rmac2gas.py" "$SRC" > "$TMP/budboot.gas.s"
"${PREFIX}as" -m68000 --register-prefix-optional --bitwise-or \
    -o "$TMP/budboot.o" "$TMP/budboot.gas.s"
"${PREFIX}ld" -Ttext=0xE00000 -e 0xE00000 --oformat binary \
    -o "$TMP/budboot.bin" "$TMP/budboot.o"
"${PREFIX}ld" -Ttext=0xE00000 -e 0xE00000 \
    -o "$TMP/budboot.elf" "$TMP/budboot.o"
PARK="$("${PREFIX}nm" "$TMP/budboot.elf" | awk '$3 == "L_rejected_halt" { print toupper($1) }')"

if [ -z "$PARK" ]; then
    echo "build.sh: no L_rejected_halt symbol in the assembled image; $OUT left as it was" >&2
    exit 1
fi

# Generate beside the other temporaries and move into place only on success,
# so a failure never leaves the tracked budboot.c truncated.
python3 "$HERE/bin2c.py" "$TMP/budboot.bin" "$PARK" > "$TMP/budboot.c"
mv "$TMP/budboot.c" "$OUT"
echo "wrote $OUT ($(wc -c < "$TMP/budboot.bin") bytes of code, park PC \$$PARK)"
