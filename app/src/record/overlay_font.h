// Fonts for overlay text (#1272): stb_truetype (Dear ImGui's imstb_truetype.h, compiled again here with STBTT_STATIC like imgui_draw.cpp does,
// so the two copies cannot clash) over the bundled font or a TrueType file the user picked.
//
// UNTRUSTED FONTS.  stb_truetype's own header says it must not read untrusted fonts: it trusts offsets and counts in the file.  A user font
// therefore goes through validateFontBytes() first, which checks every table, the loca table against the glyf table, the cmap subtables the
// library reads (formats 4, 12 and 13), and rejects composite glyphs that name anything but a plain glyph, and the font is held in a buffer
// followed by 640 KiB of zeros, which is more than the library can read past any table it was shown.  Not guaranteed: it is not FreeType,
// not fuzzed.  PostScript-outline OpenType (.otf with CFF), collections (.ttc) and files over 16 MiB are refused with a plain message.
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
