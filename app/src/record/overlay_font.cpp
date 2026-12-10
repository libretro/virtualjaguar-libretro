#include "record/overlay_font.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>

#include "record/overlay_file.h"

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
    int chosenFmt = -1;   // the subtable stb_truetype will use: the LAST record that is Microsoft Unicode (3, 1 or 10) or any Unicode platform (0)
    for (uint32_t i = 0; i < nsub; ++i) {
        const size_t so = be32(d + cmap.off + 4 + size_t(i) * 8 + 4);
        if (so > cmap.len || cmap.len - so < 4) return "The font's character map is damaged.";
        const unsigned char* s = d + cmap.off + so;
        const uint32_t fmt = be16(s);
        const uint32_t plat = be16(d + cmap.off + 4 + size_t(i) * 8), enc = be16(d + cmap.off + 4 + size_t(i) * 8 + 2);
        if ((plat == 3 && (enc == 1 || enc == 10)) || plat == 0) chosenFmt = int(fmt);
        const size_t room = cmap.len - so;
        if (fmt == 4) {
            if (room < 16) return "The font's character map is damaged.";
            const size_t segX2 = be16(s + 6);
            if (16 + segX2 * 4 > room) return "The font's character map is damaged.";
        } else if (fmt == 0) {
            if (room < 262) return "The font's character map is damaged.";
        } else if (fmt == 6) {
            if (room < 10 || 10 + size_t(be16(s + 8)) * 2 > room) return "The font's character map is damaged.";
        } else if (fmt == 2) {
            return "The font's character map uses an old format (2) that is not supported.";
        } else if (fmt == 12 || fmt == 13) {
            if (room < 16) return "The font's character map is damaged.";
            const size_t groups = be32(s + 12);
            if (groups > (room - 16) / 12) return "The font's character map is damaged.";
        }
    }
    if (chosenFmt < 0) return "The font has no Unicode character map.";
    if (chosenFmt != 0 && chosenFmt != 4 && chosenFmt != 6 && chosenFmt != 12 && chosenFmt != 13) return "The font's Unicode character map is in a format that is not supported.";
    return std::string();
}

struct FontFace::Impl {
    std::vector<unsigned char> own;         // padded copy (user fonts)
    const unsigned char* data = nullptr;    // own, or the bundled bytes
    stbtt_fontinfo info;
    uint32_t numGlyphs = 0;
    std::vector<uint8_t> unsafeGlyph;       // glyphs stb_truetype must not be given (scanGlyphs)
    std::map<uint64_t, Glyph> cache;
    size_t cacheBytes = 0;
    uint64_t rasterized = 0;
    Glyph tmp;
};

FontFace::FontFace(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}
FontFace::~FontFace() = default;

// Which glyphs stb_truetype may be asked to draw.  stb trusts the glyph data completely, so every glyph is walked here, the way stb walks it
// (imstb_truetype.h, stbtt__GetGlyphShapeTT), and a glyph that stb would mishandle is marked unsafe: the font still loads, that glyph is drawn
// as the fallback box and stb never sees its bytes.
//   simple glyph:    the header, the end points (strictly rising), the instructions, the flags with their repeats, and every x and y
//                    coordinate must lie inside the glyph's bytes; at most kMaxPoints points; a contour that starts on an off-curve point
//                    needs a second point (stb reads one past it).
//   composite glyph: every component needs ARGS_ARE_XY_VALUES (without it stb does not skip the arguments and walks the wrong bytes: the
//                    glyph can then name itself); it must lie inside the glyph's bytes and name an existing, safe glyph; at most 16 components
//                    and kMaxDepth levels of composites (stb recurses without a limit); a cycle is unsafe.
// A glyph is safe only when everything it reaches is.  The walk has a step budget so a hostile font cannot make loading slow.
constexpr int kMaxPoints = 12000, kMaxDepth = 3, kMaxComponents = 16;
constexpr long kScanBudget = 400000;

struct GlyphScan {
    const unsigned char* d;
    uint32_t numGlyphs;
    uint32_t locaFmt;
    Table loca, glyf;
    std::vector<uint8_t> state;   // 0 unknown, 1 safe, 2 unsafe, 3 being walked
    std::vector<uint8_t> height;  // composite levels below a safe glyph
    long budget = kScanBudget;

    size_t off(uint32_t i) const { return locaFmt ? size_t(be32(d + loca.off + size_t(i) * 4)) : size_t(be16(d + loca.off + size_t(i) * 2)) * 2; }

    bool simple(const unsigned char* g, size_t len, int nc) const
    {
        if (nc == 0) return true;
        if (10 + size_t(nc) * 2 + 2 > len) return false;
        const unsigned char* endPts = g + 10;
        uint32_t prev = be16(endPts);
        for (int i = 1; i < nc; ++i) {
            const uint32_t e = be16(endPts + size_t(i) * 2);
            if (e <= prev) return false;
            prev = e;
        }
        const size_t n = size_t(prev) + 1;
        if (n > size_t(kMaxPoints)) return false;
        const size_t ins = be16(g + 10 + size_t(nc) * 2);
        size_t p = 10 + size_t(nc) * 2 + 2 + ins;
        if (p > len) return false;
        std::vector<uint8_t> fl(n);
        uint8_t flags = 0;
        int repeat = 0;
        for (size_t i = 0; i < n; ++i) {
            if (repeat == 0) {
                if (p >= len) return false;
                flags = g[p++];
                if (flags & 8) {
                    if (p >= len) return false;
                    repeat = g[p++];
                }
            } else {
                --repeat;
            }
            fl[i] = flags;
        }
        for (size_t i = 0; i < n; ++i) p += (fl[i] & 2) ? 1 : ((fl[i] & 16) ? 0 : 2);
        if (p > len) return false;
        for (size_t i = 0; i < n; ++i) p += (fl[i] & 4) ? 1 : ((fl[i] & 32) ? 0 : 2);
        if (p > len) return false;
        size_t start = 0;
        for (int c = 0; c < nc; ++c) {
            const size_t end = be16(endPts + size_t(c) * 2);
            if (!(fl[start] & 1) && end - start + 1 < 2) return false;   // an off-curve start needs the next point
            start = end + 1;
        }
        return true;
    }

    bool composite(const unsigned char* g, size_t len, int depth, int& level)
    {
        size_t p = 10;
        bool more = true;
        int parts = 0;
        level = 0;
        while (more) {
            if (p + 4 > len || ++parts > kMaxComponents) return false;
            const uint32_t flags = be16(g + p), comp = be16(g + p + 2);
            p += 4;
            if (!(flags & 2)) return false;
            p += (flags & 1) ? 4 : 2;
            if (flags & 8) p += 2;
            else if (flags & 0x40) p += 4;
            else if (flags & 0x80) p += 8;
            if (p > len || comp >= numGlyphs) return false;
            if (!walk(comp, depth + 1)) return false;
            level = std::max(level, int(height[comp]) + 1);
            if (level > kMaxDepth) return false;
            more = (flags & 0x20) != 0;
        }
        return true;
    }

    bool walk(uint32_t g, int depth)
    {
        if (state[g] == 1) return true;
        if (state[g] == 2 || state[g] == 3) return false;
        if (depth > kMaxDepth + 1 || --budget < 0) return false;   // (not remembered: another route may reach it more shallowly)
        state[g] = 3;
        const size_t a = off(g), b = off(g + 1);
        bool ok = true;
        int level = 0;
        if (b > a) {
            const size_t len = b - a;
            const unsigned char* gd = d + glyf.off + a;
            if (len < 10) ok = false;
            else {
                const int nc = int16_t(be16(gd));
                if (nc >= 0) ok = simple(gd, len, nc);
                else ok = composite(gd, len, depth, level);
            }
        }
        state[g] = ok ? 1 : 2;
        height[g] = uint8_t(ok ? level : 0);
        return ok;
    }
};

static void scanGlyphs(const unsigned char* d, uint32_t numTables, uint32_t numGlyphs, std::vector<uint8_t>& unsafe)
{
    GlyphScan sc;
    const Table head = findTable(d, 0, numTables, "head");
    sc.d = d;
    sc.numGlyphs = numGlyphs;
    sc.locaFmt = be16(d + head.off + 50);
    sc.loca = findTable(d, 0, numTables, "loca");
    sc.glyf = findTable(d, 0, numTables, "glyf");
    sc.state.assign(numGlyphs, 0);
    sc.height.assign(numGlyphs, 0);
    unsafe.assign(numGlyphs, 0);
    for (uint32_t g = 0; g < numGlyphs; ++g) {
        if (sc.state[g] == 0) sc.walk(g, 0);
        if (sc.state[g] != 1) unsafe[g] = 1;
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
    scanGlyphs(impl->data, numTables, impl->numGlyphs, impl->unsafeGlyph);
    return std::unique_ptr<FontFace>(new FontFace(std::move(impl)));
}

std::unique_ptr<FontFace> FontFace::fromFile(const std::string& path, std::string& err)
{
    std::vector<unsigned char> bytes;
    if (!readRegularFile(path, kFontMaxBytes, "font", bytes, err)) return nullptr;
    return fromBytes(bytes, err);
}

size_t FontFace::retainedBytes() const { return impl_->own.size(); }
size_t FontFace::cacheBytes() const { return impl_->cacheBytes; }
uint64_t FontFace::rasterized() const { return impl_->rasterized; }

size_t FontFace::unsafeGlyphCount() const
{
    size_t n = 0;
    for (uint8_t u : impl_->unsafeGlyph) n += u;
    return n;
}

int FontFace::advance(uint32_t cp, int emPx)
{
    emPx = std::max(1, std::min(emPx, kFontMaxEm));
    if (!hasGlyph(cp)) return std::max(2, int(std::lround(emPx * 0.62)));
    const float s = stbtt_ScaleForMappingEmToPixels(&impl_->info, float(emPx));
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(&impl_->info, stbtt_FindGlyphIndex(&impl_->info, int(cp)), &adv, &lsb);
    return int(std::lround(adv * s));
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
    emPx = std::max(1, std::min(emPx, kFontMaxEm));
    const uint64_t key = (uint64_t(emPx) << 32) | cp;
    auto it = impl_->cache.find(key);
    if (it != impl_->cache.end()) return it->second;
    if (impl_->cacheBytes > kGlyphCacheBytes) {   // bounded by size: a text full of different characters, or a huge em, cannot grow it
        impl_->cache.clear();
        impl_->cacheBytes = 0;
    }
    Glyph g;
    ++impl_->rasterized;
    auto makeBox = [&]() {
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
    };

    const float s = stbtt_ScaleForMappingEmToPixels(&impl_->info, float(emPx));
    if (hasGlyph(cp)) {
        const int gi = stbtt_FindGlyphIndex(&impl_->info, int(cp));
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&impl_->info, gi, &adv, &lsb);
        g.advance = int(std::lround(adv * s));
        // The box comes from the points themselves, never from the header's bounding box: stb draws into the bitmap without checking that the
        // outline stays inside it, so a header that lies (a fuzzed font) would have it write outside the bitmap.
        stbtt_vertex* verts = nullptr;
        const int nv = stbtt_GetGlyphShape(&impl_->info, gi, &verts);
        if (nv > 0 && verts) {
            int minx = 32767, miny = 32767, maxx = -32768, maxy = -32768;
            for (int i = 0; i < nv; ++i) {
                const stbtt_vertex& v = verts[i];
                minx = std::min<int>(minx, v.x);
                maxx = std::max<int>(maxx, v.x);
                miny = std::min<int>(miny, v.y);
                maxy = std::max<int>(maxy, v.y);
                if (v.type == STBTT_vcurve) {
                    minx = std::min<int>(minx, v.cx);
                    maxx = std::max<int>(maxx, v.cx);
                    miny = std::min<int>(miny, v.cy);
                    maxy = std::max<int>(maxy, v.cy);
                }
            }
            const int x0 = int(std::floor(minx * s)) - 1, x1 = int(std::ceil(maxx * s)) + 1;
            const int y0 = int(std::floor(-maxy * s)) - 1, y1 = int(std::ceil(-miny * s)) + 1;
            const long long w = (long long)x1 - x0, h = (long long)y1 - y0;
            if (w > 0 && h > 0 && w * h > (long long)kGlyphMaxBytes) {   // a crafted outline: its box would be huge, so it is drawn as the fallback box
                makeBox();
            } else if (w > 0 && h > 0 && w <= 4 * emPx + 64 && h <= 4 * emPx + 64) {
                g.x0 = x0;
                g.y0 = y0;
                g.w = int(w);
                g.h = int(h);
                g.cov.assign(size_t(w) * size_t(h), 0);
                stbtt__bitmap bm;
                bm.w = g.w;
                bm.h = g.h;
                bm.stride = g.w;
                bm.pixels = g.cov.data();
                stbtt_Rasterize(&bm, 0.35f, verts, nv, s, s, 0.0f, 0.0f, x0, y0, 1, nullptr);
            }
        }
        if (verts) stbtt_FreeShape(&impl_->info, verts);
    } else {
        makeBox();
    }
    impl_->cacheBytes += g.cov.size() + sizeof(Glyph) + 48;
    return impl_->cache.emplace(key, std::move(g)).first->second;
}

}  // namespace vj::rec
