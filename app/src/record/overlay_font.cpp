#include "record/overlay_font.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>

#include "record/path_utf8.h"

// Dear ImGui's copy of stb_truetype, a second time and static, exactly as imgui_draw.cpp does it.
#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace vj::rec {

extern const unsigned char kBundledFontData[];   // overlay_font_data.cpp (generated at configure time)
extern const size_t kBundledFontSize;

namespace {

uint32_t be16(const unsigned char* p) { return (uint32_t(p[0]) << 8) | p[1]; }
uint32_t be32(const unsigned char* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

struct Table {
    size_t off = 0, len = 0;
    bool have = false;
};

Table findTable(const unsigned char* d, size_t size, uint32_t numTables, const char* tag)
{
    Table t;
    for (uint32_t i = 0; i < numTables; ++i) {
        const unsigned char* r = d + 12 + size_t(i) * 16;
        if (std::memcmp(r, tag, 4) == 0) {
            t.off = be32(r + 8);
            t.len = be32(r + 12);
            t.have = true;
            (void)size;
            return t;
        }
    }
    return t;
}

}  // namespace

std::string validateFontBytes(const unsigned char* d, size_t size)
{
    if (!d || size < 12) return "That file is too small to be a font.";
    if (size > kFontMaxBytes) return "That font file is bigger than 16 MiB.";
    const uint32_t tag = be32(d);
    if (tag == 0x4F54544Fu) return "This is a PostScript-outline OpenType font; pick a TrueType (.ttf) font.";
    if (tag == 0x74746366u) return "Font collections (.ttc) are not supported; pick a single .ttf font.";
    if (tag != 0x00010000u && tag != 0x74727565u) return "That is not a TrueType font.";
    const uint32_t numTables = be16(d + 4);
    if (numTables == 0 || numTables > 64 || 12 + size_t(numTables) * 16 > size) return "The font's table list is damaged.";
    for (uint32_t i = 0; i < numTables; ++i) {
        const unsigned char* r = d + 12 + size_t(i) * 16;
        const size_t off = be32(r + 8), len = be32(r + 12);
        if (off > size || len > size - off) return "The font has a table that runs past the end of the file.";
    }
    const Table head = findTable(d, size, numTables, "head"), maxp = findTable(d, size, numTables, "maxp"),
                cmap = findTable(d, size, numTables, "cmap"), loca = findTable(d, size, numTables, "loca"),
                glyf = findTable(d, size, numTables, "glyf"), hhea = findTable(d, size, numTables, "hhea"),
                hmtx = findTable(d, size, numTables, "hmtx");
    if (!glyf.have || !loca.have) return "The font has no TrueType outlines (glyf); pick another font.";
    if (!head.have || !maxp.have || !cmap.have || !hhea.have || !hmtx.have) return "The font is missing a table it needs.";
    if (head.len < 54 || maxp.len < 6 || hhea.len < 36 || cmap.len < 4) return "The font has a table that is too short.";
    const uint32_t upem = be16(d + head.off + 18);
    if (upem < 16 || upem > 16384) return "The font's units per em is out of range.";
    const uint32_t locaFmt = be16(d + head.off + 50);
    if (locaFmt > 1) return "The font's glyph index format is not known.";
    const uint32_t numGlyphs = be16(d + maxp.off + 4);
    if (numGlyphs == 0) return "The font has no glyphs.";
    const size_t entry = locaFmt ? 4 : 2;
    if (loca.len < (size_t(numGlyphs) + 1) * entry) return "The font's glyph index table is too short.";
    const uint32_t longMetrics = be16(d + hhea.off + 34);
    if (longMetrics == 0 || longMetrics > numGlyphs) return "The font's metrics count is out of range.";
    if (hmtx.len < size_t(longMetrics) * 4 + size_t(numGlyphs - longMetrics) * 2) return "The font's metrics table is too short.";
    // loca: ascending offsets inside glyf.
    size_t prev = 0;
    for (uint32_t i = 0; i <= numGlyphs; ++i) {
        const size_t o = locaFmt ? be32(d + loca.off + size_t(i) * 4) : size_t(be16(d + loca.off + size_t(i) * 2)) * 2;
        if (o < prev || o > glyf.len) return "The font's glyph index table is damaged.";
        prev = o;
    }
    // cmap: the subtables the library walks.
    const uint32_t nsub = be16(d + cmap.off + 2);
    if (nsub > 64 || 4 + size_t(nsub) * 8 > cmap.len) return "The font's character map is damaged.";
    for (uint32_t i = 0; i < nsub; ++i) {
        const size_t so = be32(d + cmap.off + 4 + size_t(i) * 8 + 4);
        if (so > cmap.len || cmap.len - so < 4) return "The font's character map is damaged.";
        const unsigned char* s = d + cmap.off + so;
        const uint32_t fmt = be16(s);
        const size_t room = cmap.len - so;
        if (fmt == 4) {
            if (room < 16) return "The font's character map is damaged.";
            const size_t segX2 = be16(s + 6);
            if (16 + segX2 * 4 > room) return "The font's character map is damaged.";
        } else if (fmt == 12 || fmt == 13) {
            if (room < 16) return "The font's character map is damaged.";
            const size_t groups = be32(s + 12);
            if (groups > (room - 16) / 12) return "The font's character map is damaged.";
        }
    }
    return std::string();
}

struct FontFace::Impl {
    std::vector<unsigned char> own;         // padded copy (user fonts)
    const unsigned char* data = nullptr;    // own, or the bundled bytes
    stbtt_fontinfo info;
    uint32_t numGlyphs = 0;
    std::vector<uint8_t> unsafeGlyph;       // composite glyphs that name anything but a plain glyph
    std::map<uint64_t, Glyph> cache;
    Glyph tmp;
};

FontFace::FontFace(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}
FontFace::~FontFace() = default;

static void markUnsafeComposites(const unsigned char* d, uint32_t numTables, uint32_t numGlyphs, std::vector<uint8_t>& unsafe)
{
    const Table head = findTable(d, 0, numTables, "head"), loca = findTable(d, 0, numTables, "loca"), glyf = findTable(d, 0, numTables, "glyf");
    const uint32_t locaFmt = be16(d + head.off + 50);
    auto off = [&](uint32_t i) { return locaFmt ? size_t(be32(d + loca.off + size_t(i) * 4)) : size_t(be16(d + loca.off + size_t(i) * 2)) * 2; };
    auto isComposite = [&](uint32_t g) {
        const size_t a = off(g), b = off(g + 1);
        return b - a >= 10 && (int16_t)be16(d + glyf.off + a) < 0;
    };
    unsafe.assign(numGlyphs, 0);
    for (uint32_t g = 0; g < numGlyphs; ++g) {
        if (!isComposite(g)) continue;
        const size_t a = off(g), b = off(g + 1);
        size_t p = a + 10;
        bool more = true, bad = false;
        int parts = 0;
        while (more && !bad) {
            if (p + 4 > b || ++parts > 64) { bad = true; break; }
            const uint32_t flags = be16(d + glyf.off + p), comp = be16(d + glyf.off + p + 2);
            if (comp >= numGlyphs || comp == g || isComposite(comp)) { bad = true; break; }
            p += 4 + ((flags & 1) ? 4 : 2);                 // ARG_1_AND_2_ARE_WORDS
            if (flags & 8) p += 2;                          // WE_HAVE_A_SCALE
            else if (flags & 0x40) p += 4;                  // X_AND_Y_SCALE
            else if (flags & 0x80) p += 8;                  // TWO_BY_TWO
            more = (flags & 0x20) != 0;                     // MORE_COMPONENTS
        }
        if (bad) unsafe[g] = 1;
    }
}

namespace {

std::unique_ptr<FontFace::Impl> makeImpl(const unsigned char* data, uint32_t numGlyphs)
{
    auto i = std::make_unique<FontFace::Impl>();
    i->data = data;
    i->numGlyphs = numGlyphs;
    return i;
}

}  // namespace

std::unique_ptr<FontFace> FontFace::bundled()
{
    auto impl = makeImpl(kBundledFontData, 0);
    if (!stbtt_InitFont(&impl->info, kBundledFontData, 0)) return nullptr;   // cannot happen: the bytes are ours
    return std::unique_ptr<FontFace>(new FontFace(std::move(impl)));
}

std::unique_ptr<FontFace> FontFace::fromBytes(const std::vector<unsigned char>& bytes, std::string& err)
{
    err = validateFontBytes(bytes.data(), bytes.size());
    if (!err.empty()) return nullptr;
    auto impl = makeImpl(nullptr, 0);
    impl->own.assign(bytes.size() + kFontPadBytes, 0);
    std::memcpy(impl->own.data(), bytes.data(), bytes.size());
    impl->data = impl->own.data();
    if (!stbtt_InitFont(&impl->info, impl->data, 0)) {
        err = "The font could not be read.";
        return nullptr;
    }
    const uint32_t numTables = be16(impl->data + 4);
    const Table maxp = findTable(impl->data, bytes.size(), numTables, "maxp");
    impl->numGlyphs = be16(impl->data + maxp.off + 4);
    markUnsafeComposites(impl->data, numTables, impl->numGlyphs, impl->unsafeGlyph);
    return std::unique_ptr<FontFace>(new FontFace(std::move(impl)));
}

std::unique_ptr<FontFace> FontFace::fromFile(const std::string& path, std::string& err)
{
    std::ifstream f(pathFromUtf8(path), std::ios::binary);
    if (!f) {
        err = "The font file cannot be opened.";
        return nullptr;
    }
    std::vector<unsigned char> bytes;
    char buf[1 << 14];
    while (f.read(buf, sizeof buf) || f.gcount() > 0) {
        bytes.insert(bytes.end(), buf, buf + f.gcount());
        if (bytes.size() > kFontMaxBytes) {
            err = "That font file is bigger than 16 MiB.";
            return nullptr;
        }
    }
    return fromBytes(bytes, err);
}

FontFace::VMetrics FontFace::metrics(int emPx) const
{
    int a = 0, d = 0, g = 0;
    stbtt_GetFontVMetrics(&impl_->info, &a, &d, &g);
    const float s = stbtt_ScaleForMappingEmToPixels(&impl_->info, float(std::max(emPx, 1)));
    VMetrics m;
    m.ascent = int(std::lround(a * s));
    m.descent = int(std::lround(d * s));
    m.lineGap = int(std::lround(g * s));
    return m;
}

bool FontFace::hasGlyph(uint32_t cp) const
{
    if (cp > 0x10FFFF) return false;
    const int g = stbtt_FindGlyphIndex(&impl_->info, int(cp));
    if (g <= 0) return false;
    if (impl_->numGlyphs && uint32_t(g) >= impl_->numGlyphs) return false;
    if (g < int(impl_->unsafeGlyph.size()) && impl_->unsafeGlyph[size_t(g)]) return false;
    return true;
}

const FontFace::Glyph& FontFace::glyph(uint32_t cp, int emPx)
{
    emPx = std::max(1, std::min(emPx, 4096));
    const uint64_t key = (uint64_t(emPx) << 32) | cp;
    auto it = impl_->cache.find(key);
    if (it != impl_->cache.end()) return it->second;
    if (impl_->cache.size() > 6000) impl_->cache.clear();   // bounded: a text full of different characters cannot grow it for ever
    Glyph g;
    const float s = stbtt_ScaleForMappingEmToPixels(&impl_->info, float(emPx));
    if (hasGlyph(cp)) {
        const int gi = stbtt_FindGlyphIndex(&impl_->info, int(cp));
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&impl_->info, gi, &adv, &lsb);
        g.advance = int(std::lround(adv * s));
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBox(&impl_->info, gi, s, s, &x0, &y0, &x1, &y1);
        const long long w = (long long)x1 - x0, h = (long long)y1 - y0;
        if (w > 0 && h > 0 && w <= 4 * emPx + 64 && h <= 4 * emPx + 64) {
            g.x0 = x0;
            g.y0 = y0;
            g.w = int(w);
            g.h = int(h);
            g.cov.assign(size_t(w) * size_t(h), 0);
            stbtt_MakeGlyphBitmap(&impl_->info, g.cov.data(), g.w, g.h, g.w, s, s, gi);
        }
    } else {
        // The fallback: a hollow box on the baseline, for a character the font does not have.
        g.box = true;
        g.advance = std::max(2, int(std::lround(emPx * 0.62)));
        const int bh = std::max(3, int(std::lround(emPx * 0.72))), bw = std::max(3, g.advance - 2 * std::max(1, int(std::lround(emPx * 0.06))));
        const int t = std::max(1, int(std::lround(emPx / 14.0)));
        g.w = bw;
        g.h = bh;
        g.x0 = (g.advance - bw) / 2;
        g.y0 = -bh;
        g.cov.assign(size_t(bw) * size_t(bh), 0);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x)
                if (y < t || y >= bh - t || x < t || x >= bw - t) g.cov[size_t(y) * size_t(bw) + size_t(x)] = 255;
    }
    return impl_->cache.emplace(key, std::move(g)).first->second;
}

}  // namespace vj::rec
