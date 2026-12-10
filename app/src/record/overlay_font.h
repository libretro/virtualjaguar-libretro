// Fonts for overlay text (#1272): stb_truetype (Dear ImGui's imstb_truetype.h, compiled again here with STBTT_STATIC like imgui_draw.cpp does,
// so the two copies cannot clash) over the bundled font or a TrueType file the user picked.
//
// UNTRUSTED FONTS.  stb_truetype's own header says it must not read untrusted fonts: it trusts offsets and counts in the file.  A user font
// therefore goes through three layers before stb sees a byte of it:
//   1. validateFontBytes(): the table directory, every table inside the file, the loca table against glyf, hmtx, and the cmap subtables
//      the library reads (formats 0, 4, 6, 12, 13; format 2 is refused);
//   2. a glyph scan (overlay_font.cpp, scanGlyphs) that walks every glyph the way stb does and marks the ones stb would mishandle (composites
//      without ARGS_ARE_XY_VALUES, cycles, nesting beyond 3 levels, point and flag data that runs past the glyph, a lone off-curve start
//      point).  Such a glyph is drawn as the fallback box; stb is never given it;
//   3. the font is held in a copy followed by 640 KiB of zeros, so a read past a table lands in zeros.
// This is a hand-written check, not a proof: it is fuzzed (record_overlay_fuzz, a deterministic mutation loop, and once under ASan + UBSan) but
// it is not FreeType.  PostScript-outline OpenType (.otf with CFF), collections (.ttc) and files over 16 MiB are refused with a plain message.
// The bundled font is ours and is not checked.
//
// A FontFace is not thread safe (it caches glyph bitmaps): one thread at a time.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vj::rec {

constexpr size_t kFontMaxBytes = 16u << 20;
constexpr size_t kFontPadBytes = 640u << 10;
constexpr int kFontMaxEm = 2400;                       // the size asked for is capped at this many pixels (an ordinary glyph is about that high at most)
constexpr size_t kGlyphMaxBytes = 8u << 20;            // one glyph's coverage bitmap is at most this big (a normal glyph at the largest size, 2400, is about 1.2 x 2400 pixels square = 8 MB; a larger outline, which only a crafted font has, is drawn as the box)
constexpr size_t kGlyphCacheBytes = 24u << 20;         // the glyph cache is emptied when it holds more than this

// "" when `data` is a TrueType font the library may read, else why not.
std::string validateFontBytes(const unsigned char* data, size_t size);

class FontFace {
public:
    struct Glyph {
        int advance = 0;            // pixels to the next glyph
        int x0 = 0, y0 = 0;         // the bitmap's top left from the pen, y up is negative (y = 0 is the baseline)
        int w = 0, h = 0;
        std::vector<uint8_t> cov;   // w * h coverage 0..255
        bool box = false;           // the fallback box for a character the font lacks
    };
    struct VMetrics {
        int ascent = 0, descent = 0, lineGap = 0;   // pixels; descent is negative
        int lineHeight() const { return ascent - descent + lineGap; }
    };

    ~FontFace();
    FontFace(const FontFace&) = delete;
    FontFace& operator=(const FontFace&) = delete;

    static std::unique_ptr<FontFace> bundled();   // never fails; a new object each call (they share the font's bytes)
    static std::unique_ptr<FontFace> fromFile(const std::string& path, std::string& err);   // bounded read, validated
    static std::unique_ptr<FontFace> fromBytes(const std::vector<unsigned char>& bytes, std::string& err);   // validated

    VMetrics metrics(int emPx) const;
    // The advance (pixels to the next glyph) without drawing the glyph: the same value glyph(cp, emPx).advance has.
    int advance(uint32_t cp, int emPx);
    size_t retainedBytes() const;    // the font data this object keeps for itself (0 for the bundled font, which is shared)
    size_t cacheBytes() const;       // what the glyph cache holds now (never more than kGlyphCacheBytes plus one glyph)
    uint64_t rasterized() const;     // glyph bitmaps made so far (cache misses), for tests
    // Glyphs the scan refused (they are drawn as the fallback box).
    size_t unsafeGlyphCount() const;
    bool hasGlyph(uint32_t cp) const;
    // The glyph for `cp` at an em height of emPx pixels: its coverage and advance, or the fallback box when the font has none (or the
    // glyph was refused).  The reference stays valid until the next call.
    const Glyph& glyph(uint32_t cp, int emPx);

    struct Impl;   // (opaque)

private:
    explicit FontFace(std::unique_ptr<Impl> i);
    std::unique_ptr<Impl> impl_;
};

}  // namespace vj::rec
