// Overlay text (#1272): UTF-8 text laid out left to right, line by line, into a straight-alpha bitmap.
//
// What it does: UTF-8 (an ill-formed byte becomes U+FFFD), "\n" starts a line (at most kOverlayMaxLines; the rest is dropped), "\t" is four
// spaces, other control characters are skipped, a character the font has no glyph for is a hollow box.  What it does not: shaping, bidirectional
// text, combining marks, kerning.  A text whose lines are wider or taller than maxW x maxH is cut there (the bitmap never exceeds it).
// Glyph coverage comes from stb_truetype in floating point, so edge pixels may differ by a count or two between CPUs: tests check bounds,
// coverage and solid regions, not hashes.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "record/overlay_blend.h"
#include "record/overlay_font.h"
#include "record/overlay_types.h"

namespace vj::rec {

struct TextStyle {
    int emPx = 16;                    // font size: the em height in pixels
    int padPx = 0;                    // blank border around the text (filled with the background)
    uint32_t color = 0xFFFFFFFFu;     // AARRGGBB
    uint32_t background = 0;          // AARRGGBB; alpha 0 = transparent
    int maxW = 1 << 14, maxH = 1 << 14;
};

// The code points of a UTF-8 string (ill-formed bytes -> U+FFFD), at most `maxCps` of them.
std::vector<uint32_t> utf8ToCodepoints(const std::string& s, size_t maxCps);

// Draws `text`; `out` is empty when the text has nothing to show (empty, or only blanks).
void renderText(FontFace& font, const std::string& text, const TextStyle& st, Bitmap& out);

}  // namespace vj::rec
