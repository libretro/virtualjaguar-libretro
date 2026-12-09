#!/bin/bash
# corpus_ab_sweep.sh -- A/B two cores across a ROM corpus and report every
# title whose framebuffer stream differs.
#
#   test/tools/corpus_ab_sweep.sh <base-core> <new-core> [rom-dir]
#
# Sweeps cartridges (*.jag, *.j64, *.rom directly in rom-dir) and Jaguar CD
# disc images (*.cue, *.chd, *.cdi up to two levels down, so a corpus laid
# out as <dir>/<title>/<title>.cue is covered). A .chd/.cdi next to a .cue
# with the same name is the same disc and is not swept twice.
#
# Env: FRAMES (default 300 carts, 1800 discs)  frames per run
#      TMO    (default 60 carts, 240 discs)    per-run timeout, seconds
#      CD     (unset)         unset: sweep discs if rom-dir has any;
#                             CD=1: discs are required (error if none);
#                             CD=0: carts only
#      SYSDIR (default test/roms/private)  --system-dir for disc runs (CD
#                             BIOS lookup). Carts get --system-dir only when
#                             SYSDIR is set explicitly: the system dir also
#                             drives cart BIOS and hook-file lookup, so an
#                             implicit one would change cart results
#      AUDIO  (unset)         AUDIO=1 also hashes each frame's audio
#                             (frame_hash_ab --audio-hash); a title then
#                             differs if its video OR audio stream does
#      ARGS   (unset)         extra frame_hash_ab args, e.g. --bios or
#                             "--option virtualjaguar_usefastblitter=disabled"
#
# WHY THE TIMEOUT IS NOT OPTIONAL
#
# At least one ROM in the private corpus (Chroma-Luma Color Pick, issue #659)
# makes retro_run never return -- an unbounded blit, invisible to the crash
# watchdog because every watchdog signature is checked between frames. The
# first version of this sweep had no timeout, wedged on it, and sat there for
# 2h23m emitting nothing. The regression in #641 reached develop because
# "still running" was read as progress rather than as a hang, so the sweep
# that would have caught it never reported.
#
# Hence: every run is bounded, a hang is one visible SKIP line, and progress
# is printed as it goes so an empty tail is distinguishable from a stall.
#
# Compares the FULL hash stream, not a summary. Two cores can agree on the
# transition count and still render different pixels -- that is exactly the
# #641/#632 signature (Super Burnout: 143 transitions on both, different
# frames), so a count comparison would have called that "no change".
set -u

die() { printf 'corpus_ab_sweep: %s\n' "$*" >&2; exit 2; }

BASE=${1:-}; NEW=${2:-}
ROMDIR=${3:-${VJ_ROMS:-test/roms/private}}
[ -n "$BASE" ] && [ -n "$NEW" ] || die "usage: corpus_ab_sweep.sh <base-core> <new-core> [rom-dir]"
[ -f "$BASE" ] || die "base core not found: $BASE"
[ -f "$NEW"  ] || die "new core not found: $NEW"
[ -d "$ROMDIR" ] || die "rom dir not found: $ROMDIR (set VJ_ROMS or pass one)"

HASH_AB=./test/tools/frame_hash_ab
[ -x "$HASH_AB" ] || die "$HASH_AB not built -- see its header for the cc line"

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
# Per-kind defaults; an explicit FRAMES/TMO applies to both kinds. A disc
# spends its first several hundred frames in the boot animation and CD
# loading, so it needs more frames (and wall time) to reach game code.
CART_FRAMES=${FRAMES:-300};  DISC_FRAMES=${FRAMES:-1800}
CART_TMO=${TMO:-60};         DISC_TMO=${TMO:-240}
DISC_SYS=${SYSDIR:-$ROOT/test/roms/private}
CART_SYS=${SYSDIR:-}
CD=${CD:-}
case "$CD" in ""|0|1) ;; *) die "CD must be unset, 0 or 1 (got: $CD)" ;; esac
EXTRA=${ARGS:-}
[ -n "${AUDIO:-}" ] && EXTRA="$EXTRA --audio-hash"
TO=$(command -v gtimeout || command -v timeout) || die "need timeout(1) or gtimeout(1)"

# md5 on macOS, md5sum elsewhere.
if command -v md5 >/dev/null 2>&1; then MD5() { md5 -q "$1"; }
else MD5() { md5sum "$1" | cut -d' ' -f1; }; fi

OUT=$(mktemp -d) || die "mktemp failed"
# EXIT cleans up; INT/TERM must additionally stop, or Ctrl-C kills only the
# current frame_hash_ab and the sweep grinds on through the rest.
trap 'command rm -rf "$OUT"' EXIT
trap 'exit 130' INT TERM

find_roms() {
   find -L "$ROMDIR" -maxdepth 1 -type f \
        \( -iname '*.jag' -o -iname '*.j64' -o -iname '*.rom' \) | sort
}

# Every disc image down to <rom-dir>/<title>/<image>. Prints "D<TAB>path"
# for a duplicate (a .chd/.cdi whose directory holds a .cue of the same
# name), "K<TAB>path" for one to sweep.
classify_discs() {
   find -L "$ROMDIR" -mindepth 1 -maxdepth 2 -type f \
        \( -iname '*.cue' -o -iname '*.chd' -o -iname '*.cdi' \) | sort |
   awk '{ p[NR] = $0; k = tolower($0); e = k; sub(/.*\./, "", e)
          sub(/\.[^.\/]*$/, "", k); key[NR] = k; ext[NR] = e
          if (e == "cue") cue[k] = 1 }
        END { for (i = 1; i <= NR; i++)
                 print ((ext[i] != "cue" && (key[i] in cue)) ? "D" : "K") "\t" p[i] }'
}

DISCS=""; DUPS=""
if [ "$CD" != 0 ]; then
   DISCS=$(classify_discs | awk -F'\t' '$1 == "K" { print $2 }')
   DUPS=$(classify_discs | awk -F'\t' '$1 == "D" { print $2 }')
   [ "$CD" != 1 ] || [ -n "$DISCS" ] || die "CD=1 but no disc images (.cue/.chd/.cdi) under $ROMDIR"
   [ -z "$DISCS" ] || [ -d "$DISC_SYS" ] || die "system dir not found: $DISC_SYS (set SYSDIR)"
fi
# One "kind<TAB>path" line per run: carts first, as before, then discs.
items() {
   find_roms | awk '{ print "cart\t" $0 }'
   [ -z "$DISCS" ] || printf '%s\n' "$DISCS" | awk '{ print "disc\t" $0 }'
}

n_cart=$(find_roms | wc -l | tr -d ' ')
n_disc=0; [ -z "$DISCS" ] || n_disc=$(printf '%s\n' "$DISCS" | wc -l | tr -d ' ')
total=$((n_cart + n_disc))
[ "$total" -gt 0 ] || die "no ROMs found under $ROMDIR"
if [ "$n_disc" -eq 0 ]; then
   echo "corpus_ab_sweep: $total ROMs, $CART_FRAMES frames, ${CART_TMO}s timeout${CART_SYS:+, system dir $CART_SYS}${EXTRA:+, args:$EXTRA}"
else
   [ "$n_cart" -eq 0 ] || echo "corpus_ab_sweep: $n_cart ROMs, $CART_FRAMES frames, ${CART_TMO}s timeout${CART_SYS:+, system dir $CART_SYS}"
   echo "corpus_ab_sweep: $n_disc discs, $DISC_FRAMES frames, ${DISC_TMO}s timeout, system dir $DISC_SYS"
   # Named, not just counted: a disc left out must never go unnoticed.
   [ -z "$DUPS" ] || printf '%s\n' "$DUPS" | while IFS= read -r d; do
      printf 'DUP   %-66s (same disc as its .cue)\n' "$(basename "$d")"
   done
   [ -z "$EXTRA" ] || echo "  args:$EXTRA"
fi
echo "  base: $BASE"
echo "  new:  $NEW"

n_same=0; n_diff=0; n_skip=0; i=0
while IFS=$'\t' read -r kind rom; do
   i=$((i + 1)); b=$(basename "$rom")
   if [ "$kind" = disc ]; then
      FRAMES=$DISC_FRAMES; TMO=$DISC_TMO; set -- --system-dir "$DISC_SYS"
   else
      FRAMES=$CART_FRAMES; TMO=$CART_TMO; set --
      [ -z "$CART_SYS" ] || set -- --system-dir "$CART_SYS"
   fi
   # shellcheck disable=SC2086  # EXTRA is a word list on purpose
   if ! $TO "$TMO" "$HASH_AB" "$BASE" "$rom" --csv "$OUT/b.csv" \
           --frames "$FRAMES" "$@" $EXTRA >/dev/null 2>&1; then
      printf 'SKIP  [%3d/%3d] %-58s (base timeout/fail)\n' "$i" "$total" "${b:0:58}"
      n_skip=$((n_skip + 1)); continue
   fi
   # shellcheck disable=SC2086
   if ! $TO "$TMO" "$HASH_AB" "$NEW" "$rom" --csv "$OUT/f.csv" \
           --frames "$FRAMES" "$@" $EXTRA >/dev/null 2>&1; then
      printf 'SKIP  [%3d/%3d] %-58s (new timeout/fail)\n' "$i" "$total" "${b:0:58}"
      n_skip=$((n_skip + 1)); continue
   fi

   if [ "$(MD5 "$OUT/b.csv")" = "$(MD5 "$OUT/f.csv")" ]; then
      n_same=$((n_same + 1))
   else
      tb=$(awk -F, 'NR>1{if(p!=""&&$6!=p)n++;p=$6}END{print n+0}' "$OUT/b.csv")
      tf=$(awk -F, 'NR>1{if(p!=""&&$6!=p)n++;p=$6}END{print n+0}' "$OUT/f.csv")
      nd=$(paste -d'|' <(awk -F, 'NR>1{print $6}' "$OUT/b.csv") \
                       <(awk -F, 'NR>1{print $6}' "$OUT/f.csv") \
           | awk -F'|' '$1!=$2{n++}END{print n+0}')
      if [ -n "${AUDIO:-}" ]; then
         na=$(paste -d'|' <(awk -F, 'NR>1{print $7}' "$OUT/b.csv") \
                          <(awk -F, 'NR>1{print $7}' "$OUT/f.csv") \
              | awk -F'|' '$1!=$2{n++}END{print n+0}')
         nd="$nd video / $na audio"
      fi
      printf 'DIFF  [%3d/%3d] %-58s transitions %s->%s, %s frames differ\n' \
             "$i" "$total" "${b:0:58}" "$tb" "$tf" "$nd"
      n_diff=$((n_diff + 1))
   fi
   [ $((i % 25)) -eq 0 ] && printf '      ... %d/%d (same=%d diff=%d skip=%d)\n' \
                                   "$i" "$total" "$n_same" "$n_diff" "$n_skip"
done < <(items)

echo "---- identical: $n_same   differing: $n_diff   skipped: $n_skip   (of $total) ----"
# Differences are the point of the run, not a failure; a SKIP is, because it
# means a ROM went unchecked and the result is not the clean sweep it looks
# like.
[ "$n_skip" -eq 0 ] || exit 1
