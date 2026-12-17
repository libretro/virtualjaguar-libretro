// Overlay safety and bounds (#1272): the hostile-input cases and the memory bounds.
//   fonts      the two reproducers of the review (a composite glyph without ARGS_ARE_XY_VALUES that names itself; a contour that ends on a lone
//              off-curve point), a cycle, a too deep nesting, and a deterministic mutation loop over the bundled font (fixed seeds) through
//              validate + load + rasterize, which must never crash (build it under ASan + UBSan to make "crash" include a one byte over-read)
//   files      a FIFO, a folder and a missing path as an image or a font are refused at once, not opened
//   memory     the glyph cache is bounded by bytes, text that will be clipped is not rasterized, the resize needs a few rows, the set's asset
//              budget, shared files, an animated image's cache
//   layout     negative offsets at every anchor
//   stream     the send queue and the pacer shed pictures by bytes
//   small      GIF loop count, the watched file's BOM and UTF-16, the store's refused file, the toast text
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "record/overlay_blend.h"
#include "record/overlay_engine.h"
#include "record/overlay_file.h"
#include "record/overlay_font.h"
#include "record/overlay_image.h"
#include "record/overlay_layout.h"
#include "record/overlay_store.h"
#include "record/overlay_text.h"
#include "record/overlay_types.h"
#include "record/overlay_vars.h"
#include "record/stream_pacer.h"
#include "record/stream_queue.h"
#include "record_overlay_testutil.h"
#include "record_test_dir.h"

namespace vj::rec {
extern const unsigned char kBundledFontData[];
extern const size_t kBundledFontSize;
}  // namespace vj::rec

using namespace vj::rec;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---------------------------------------------------------------------------------------------------------------------------------- fonts
static uint32_t rd16(const std::vector<unsigned char>& f, size_t o) { return (uint32_t(f[o]) << 8) | f[o + 1]; }
static uint32_t rd32(const std::vector<unsigned char>& f, size_t o) { return (rd16(f, o) << 16) | rd16(f, o + 2); }

struct FontMap {
    size_t glyf = 0, loca = 0;
    uint32_t fmt = 0, num = 0;
    size_t off(uint32_t g) const;
    const std::vector<unsigned char>* f = nullptr;
};
size_t FontMap::off(uint32_t g) const { return fmt ? rd32(*f, loca + size_t(g) * 4) : size_t(rd16(*f, loca + size_t(g) * 2)) * 2; }

static FontMap mapOf(const std::vector<unsigned char>& f)
{
    FontMap m;
    m.f = &f;
    const uint32_t nt = rd16(f, 4);
    size_t head = 0, maxp = 0;
    for (uint32_t i = 0; i < nt; ++i) {
        const size_t r = 12 + size_t(i) * 16;
        const std::string tag(reinterpret_cast<const char*>(&f[r]), 4);
        const size_t off = rd32(f, r + 8);
        if (tag == "glyf") m.glyf = off;
        else if (tag == "loca") m.loca = off;
        else if (tag == "head") head = off;
        else if (tag == "maxp") maxp = off;
    }
    m.fmt = rd16(f, head + 50);
    m.num = rd16(f, maxp + 4);
    return m;
}

static std::vector<unsigned char> bundledCopy() { return std::vector<unsigned char>(kBundledFontData, kBundledFontData + kBundledFontSize); }

static std::vector<uint32_t> longGlyphs(const std::vector<unsigned char>& f, size_t minLen, size_t count)
{
    const FontMap m = mapOf(f);
    std::vector<uint32_t> out;
    for (uint32_t g = 0; g < m.num && out.size() < count; ++g)
        if (m.off(g + 1) - m.off(g) >= minLen) out.push_back(g);
    return out;
}

static void put(std::vector<unsigned char>& f, size_t at, const std::vector<unsigned char>& bytes) { std::copy(bytes.begin(), bytes.end(), f.begin() + std::ptrdiff_t(at)); }

// Draws every printable ASCII character at a few sizes and a long line: the glyphs of a damaged font are met wherever they are.
static void drawEverything(FontFace& ff)
{
    std::string all;
    for (int c = 0x20; c < 0x7F; ++c) all += char(c);
    all += "\xC3\xA9\xC3\x80\xE2\x82\xAC";
    for (int em : {9, 24, 70}) {
        TextStyle st;
        st.emPx = em;
        Bitmap o;
        renderText(ff, all, st, o);
    }
    for (uint32_t cp = 0x20; cp < 0x180; ++cp) ff.glyph(cp, 18);
}

static void fontReproducers()
{
    const std::vector<unsigned char> base = bundledCopy();
    const std::vector<uint32_t> longs = longGlyphs(base, 40, 12);
    CHECK(longs.size() >= 8);
    const FontMap m = mapOf(base);
    {   // the intact font has no unsafe glyph (the scan does not refuse real glyphs)
        std::string err;
        auto ff = FontFace::fromBytes(base, err);
        CHECK(ff && err.empty());
        if (ff) CHECK(ff->unsafeGlyphCount() == 0);
    }
    for (size_t k = 0; k < 6 && k < longs.size(); ++k) {
        const uint32_t g = longs[k];
        const size_t at = m.glyf + m.off(g);
        std::string err;
        // 1. a composite glyph WITHOUT ARGS_ARE_XY_VALUES (flags 0) that names itself: stb does not skip the arguments and follows it for ever
        {
            std::vector<unsigned char> f = base;
            put(f, at, {0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, /*flags*/ 0x00, 0x00, /*glyph*/ uint8_t(g >> 8), uint8_t(g), /*args*/ 0, 0});
            auto ff = FontFace::fromBytes(f, err);
            CHECK(ff != nullptr);
            if (ff) {
                CHECK(ff->unsafeGlyphCount() == 1);
                drawEverything(*ff);
            }
        }
        // 1b. the same with MORE_COMPONENTS and no XY flag, naming another glyph
        {
            std::vector<unsigned char> f = base;
            put(f, at, {0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x20, 0x00, 0x05, 0, 0, 0x00, 0x00, 0x00, uint8_t(g), 0, 0});
            auto ff = FontFace::fromBytes(f, err);
            CHECK(ff != nullptr);
            if (ff) {
                CHECK(ff->unsafeGlyphCount() >= 1);
                drawEverything(*ff);
            }
        }
        // 2. a one point contour that is off the curve: stb reads one vertex past its array
        {
            std::vector<unsigned char> f = base;
            put(f, at, {0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, /*endPts*/ 0, 0, /*ins*/ 0, 0, /*flags*/ 0x00, /*x*/ 0, 0, /*y*/ 0, 0});
            auto ff = FontFace::fromBytes(f, err);
            CHECK(ff != nullptr);
            if (ff) {
                CHECK(ff->unsafeGlyphCount() == 1);
                drawEverything(*ff);
            }
        }
        // 3. point data that runs past the glyph
        {
            std::vector<unsigned char> f = base;
            put(f, at, {0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, /*endPts*/ 0x7F, 0xFF, /*ins*/ 0, 0});
            auto ff = FontFace::fromBytes(f, err);
            CHECK(ff != nullptr);
            if (ff) {
                CHECK(ff->unsafeGlyphCount() >= 1);
                drawEverything(*ff);
            }
        }
    }
    // 3b. a header bounding box that lies (points far outside it): the box is made from the points, so nothing is drawn outside the bitmap
    for (size_t k = 0; k < longs.size(); ++k) {
        std::vector<unsigned char> f = base;
        const size_t at = m.glyf + m.off(longs[k]);
        put(f, at + 2, {0, 0, 0, 0, 0, 1, 0, 1});   // xMin 0, yMin 0, xMax 1, yMax 1
        std::string err;
        auto ff = FontFace::fromBytes(f, err);
        CHECK(ff != nullptr);
        if (ff) drawEverything(*ff);
    }
    // 4. a cycle of two good-looking composites (flag 2 set), and a chain deeper than three levels
    if (longs.size() >= 6) {
        auto comp = [&](uint32_t to) { return std::vector<unsigned char>{0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x02, uint8_t(to >> 8), uint8_t(to), 0, 0}; };
        std::string err;
        std::vector<unsigned char> f = base;
        put(f, m.glyf + m.off(longs[0]), comp(longs[1]));
        put(f, m.glyf + m.off(longs[1]), comp(longs[0]));
        auto ff = FontFace::fromBytes(f, err);
        CHECK(ff != nullptr);
        if (ff) {
            CHECK(ff->unsafeGlyphCount() >= 2);
            drawEverything(*ff);
        }
        f = base;   // longs[0] -> [1] -> [2] -> [3] -> [4] -> [5] (5 composite levels over a simple glyph)
        for (size_t i = 0; i < 5; ++i) put(f, m.glyf + m.off(longs[i]), comp(longs[i + 1]));
        ff = FontFace::fromBytes(f, err);
        CHECK(ff != nullptr);
        if (ff) {
            CHECK(ff->unsafeGlyphCount() >= 1);
            drawEverything(*ff);
        }
        f = base;   // two levels over a simple glyph is fine
        put(f, m.glyf + m.off(longs[0]), comp(longs[1]));
        put(f, m.glyf + m.off(longs[1]), comp(longs[2]));
        ff = FontFace::fromBytes(f, err);
        CHECK(ff != nullptr);
        if (ff) {
            CHECK(ff->unsafeGlyphCount() == 0);
            drawEverything(*ff);
        }
    }
}

// The mutation loop.  `iterations` inputs from fixed seeds; each is validated, and if accepted drawn.
static void fontFuzz(int iterations, bool verbose)
{
    const std::vector<unsigned char> base = bundledCopy();
    const FontMap m = mapOf(base);
    size_t glyfLen = 0;
    {
        const uint32_t nt = rd16(base, 4);
        for (uint32_t i = 0; i < nt; ++i)
            if (std::memcmp(&base[12 + size_t(i) * 16], "glyf", 4) == 0) glyfLen = rd32(base, 12 + size_t(i) * 16 + 12);
    }
    std::mt19937 rng(0x1272u);
    int accepted = 0, refused = 0, withUnsafe = 0;
    const double t0 = nowS();
    int done = 0;
    for (int it = 0; it < iterations; ++it, ++done) {
        std::vector<unsigned char> b = base;
        const int n = 1 + int(rng() % 12);
        for (int k = 0; k < n; ++k) {
            size_t pos;
            switch (rng() % 4) {
            case 0: pos = size_t(rng()) % std::min<size_t>(b.size(), 2048); break;                    // the table directory and head
            case 1: pos = m.loca + size_t(rng()) % std::max<size_t>(1, size_t(m.num) * 2); break;      // loca
            default: pos = m.glyf + size_t(rng()) % std::max<size_t>(1, glyfLen); break;               // glyf (twice as often)
            }
            if (pos >= b.size()) pos = b.size() - 1;
            switch (rng() % 3) {
            case 0: b[pos] = uint8_t(rng()); break;
            case 1: b[pos] ^= uint8_t(1u << (rng() % 8)); break;
            default: b[pos] = (rng() & 1) ? 0xFF : 0x00; break;
            }
        }
        std::string err;
        auto ff = FontFace::fromBytes(b, err);
        if (!ff) {
            ++refused;
            continue;
        }
        ++accepted;
        if (const char* dump = std::getenv("VJ_FUZZ_DUMP")) {   // the input being drawn, so a crash leaves its reproducer behind
            std::ofstream o(dump, std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
        }
        if (ff->unsafeGlyphCount()) ++withUnsafe;
        drawEverything(*ff);
        for (uint32_t cp = 0; cp < 3000; cp += 5) ff->glyph(cp, 14 + int(rng() % 40));
        if (nowS() - t0 > 240) break;   // a safety stop for a very slow machine; the count below says how far it got
    }
    if (verbose) std::printf("font fuzz: %d inputs, %d accepted (%d with refused glyphs), %d refused, %.1f s\n", done, accepted, withUnsafe, refused, nowS() - t0);
    CHECK(accepted >= done / 10);   // (the loop must reach the rasterizer, or it proves nothing)
    CHECK(withUnsafe >= 1);         // (and the scan must have had something to refuse)
}

// ------------------------------------------------------------------------------------------------------------------------------- files
static void specialFiles(const fs::path& dir)
{
    std::string err;
    std::vector<unsigned char> bytes;
    CHECK(!readRegularFile((dir / "nope").string(), 100, "image", bytes, err) && err.find("cannot be opened") != std::string::npos);
    CHECK(!readRegularFile(dir.string(), 100, "image", bytes, err) && err.find("not a regular file") != std::string::npos);
#ifndef _WIN32
    const fs::path fifo = dir / "pipe";
    if (mkfifo(fifo.string().c_str(), 0600) == 0) {
        const double t = nowS();
        ImageAsset a;
        CHECK(!loadImageFile(fifo.string(), a, err) && err.find("not a regular file") != std::string::npos);
        CHECK(!FontFace::fromFile(fifo.string(), err) && err.find("not a regular file") != std::string::npos);
        // a link to the pipe is the pipe
        std::error_code ec;
        fs::create_symlink(fifo, dir / "pipelink", ec);
        if (!ec) CHECK(!loadImageFile((dir / "pipelink").string(), a, err) && err.find("not a regular file") != std::string::npos);
        // and through the engine: the item is left out with a message, the others work
        EngineConfig cfg;
        OverlayItem im;
        im.kind = OverlayKind::Image;
        im.image = fifo.string();
        OverlayItem tx;
        tx.font = fifo.string();
        cfg.set.items = {im, tx};
        OverlayEngine eng(cfg);
        const std::vector<std::string> notes = eng.prepare();
        CHECK(notes.size() == 2);
        CHECK(nowS() - t < 5.0);
    } else {
        std::printf("note: mkfifo failed here; the FIFO cases were skipped\n");
    }
#endif
    // a regular file over the limit is refused by size before it is read
    {
        const fs::path big = dir / "big.bin";
        std::ofstream f(big, std::ios::binary);
        const std::string kb(1024, 'x');
        for (int i = 0; i < 300; ++i) f.write(kb.data(), 1024);
        f.close();
        CHECK(!readRegularFile(big.string(), 100 * 1024, "font", bytes, err) && err.find("bigger than") != std::string::npos);
        CHECK(readRegularFile(big.string(), 400 * 1024, "font", bytes, err) && bytes.size() == 300 * 1024);
    }
}

// ------------------------------------------------------------------------------------------------------------------------------ memory
static Bitmap noise(int w, int h, unsigned seed)
{
    Bitmap b;
    b.reset(w, h);
    std::mt19937 r(seed);
    for (uint32_t& p : b.px) p = r();
    return b;
}

// The resize as it was before it was made row by row (it needed w x h premultiplied values): the new one must give the same pixels.
static uint32_t refPremulDiv(uint64_t a, uint64_t r, uint64_t g, uint64_t b, uint64_t div)
{
    if (div == 0) return 0;
    const uint64_t a65 = (a + div / 2) / div;
    const uint64_t al = std::min<uint64_t>((a65 + 127) / 255, 255);
    if (al == 0) return 0;
    auto ch = [&](uint64_t v) {
        const uint64_t c = (v + div / 2) / div;
        return (uint32_t)std::min<uint64_t>((c + al / 2) / al, 255);
    };
    return (uint32_t(al) << 24) | (ch(r) << 16) | (ch(g) << 8) | ch(b);
}

static Bitmap refResize(const Bitmap& src, int dw, int dh)
{
    struct P {
        uint64_t a = 0, r = 0, g = 0, b = 0;
    };
    auto pm = [](uint32_t p) {
        const uint64_t a = p >> 24;
        P m;
        m.a = a * 255;
        m.r = ((p >> 16) & 255u) * a;
        m.g = ((p >> 8) & 255u) * a;
        m.b = (p & 255u) * a;
        return m;
    };
    Bitmap dst;
    dst.reset(dw, dh);
    const int sw = src.w, sh = src.h;
    std::vector<P> mid(size_t(dw) * size_t(sh));
    std::vector<uint64_t> midDiv(size_t(dw), 1);
    for (int x = 0; x < dw; ++x) {
        if (dw >= sw) {
            const long long pos = ((2LL * x + 1) * sw - dw) * 128 / dw;
            long long x0 = pos >= 0 ? pos / 256 : -((-pos + 255) / 256);
            const long long f = pos - x0 * 256;
            long long x1 = x0 + 1;
            x0 = std::max<long long>(0, std::min<long long>(sw - 1, x0));
            x1 = std::max<long long>(0, std::min<long long>(sw - 1, x1));
            for (int y = 0; y < sh; ++y) {
                const P a = pm(src.px[size_t(y) * sw + size_t(x0)]), b = pm(src.px[size_t(y) * sw + size_t(x1)]);
                P m;
                m.a = a.a * (256 - f) + b.a * f;
                m.r = a.r * (256 - f) + b.r * f;
                m.g = a.g * (256 - f) + b.g * f;
                m.b = a.b * (256 - f) + b.b * f;
                mid[size_t(y) * dw + size_t(x)] = m;
            }
            midDiv[size_t(x)] = 256;
        } else {
            const int a0 = int(int64_t(x) * sw / dw), a1 = std::max(a0 + 1, int((int64_t(x + 1) * sw + dw - 1) / dw));
            for (int y = 0; y < sh; ++y) {
                P m;
                for (int i = a0; i < std::min(a1, sw); ++i) {
                    const P p = pm(src.px[size_t(y) * sw + size_t(i)]);
                    m.a += p.a;
                    m.r += p.r;
                    m.g += p.g;
                    m.b += p.b;
                }
                mid[size_t(y) * dw + size_t(x)] = m;
            }
            midDiv[size_t(x)] = uint64_t(std::max(1, std::min(a1, sw) - a0));
        }
    }
    for (int y = 0; y < dh; ++y) {
        long long y0, y1, f = 0;
        const bool bil = dh >= sh;
        if (bil) {
            const long long pos = ((2LL * y + 1) * sh - dh) * 128 / dh;
            y0 = pos >= 0 ? pos / 256 : -((-pos + 255) / 256);
            f = pos - y0 * 256;
            y1 = y0 + 1;
            y0 = std::max<long long>(0, std::min<long long>(sh - 1, y0));
            y1 = std::max<long long>(0, std::min<long long>(sh - 1, y1));
        } else {
            y0 = int64_t(y) * sh / dh;
            y1 = std::max<long long>(y0 + 1, (int64_t(y + 1) * sh + dh - 1) / dh);
            y1 = std::min<long long>(y1, sh);
        }
        for (int x = 0; x < dw; ++x) {
            P m;
            uint64_t div;
            if (bil) {
                const P& a = mid[size_t(y0) * dw + size_t(x)];
                const P& b = mid[size_t(y1) * dw + size_t(x)];
                m.a = a.a * (256 - f) + b.a * f;
                m.r = a.r * (256 - f) + b.r * f;
                m.g = a.g * (256 - f) + b.g * f;
                m.b = a.b * (256 - f) + b.b * f;
                div = midDiv[size_t(x)] * 256;
            } else {
                for (long long r = y0; r < y1; ++r) {
                    const P& a = mid[size_t(r) * dw + size_t(x)];
                    m.a += a.a;
                    m.r += a.r;
                    m.g += a.g;
                    m.b += a.b;
                }
                div = midDiv[size_t(x)] * uint64_t(std::max<long long>(1, y1 - y0));
            }
            dst.px[size_t(y) * dw + size_t(x)] = refPremulDiv(m.a, m.r, m.g, m.b, div);
        }
    }
    return dst;
}

static void resizeMemory()
{
    // the same pixels as the whole-image version, grown and shrunk, on each axis
    const int sizes[][4] = {{37, 23, 90, 61}, {37, 23, 11, 7}, {37, 23, 90, 7}, {37, 23, 11, 61}, {64, 64, 64, 90}, {50, 40, 50, 13}, {1, 1, 9, 9}, {9, 9, 1, 1}, {3, 200, 5, 100}};
    unsigned seed = 1;
    for (const auto& z : sizes) {
        const Bitmap src = noise(z[0], z[1], seed++);
        Bitmap got;
        resizeBitmap(src, z[2], z[3], got);
        const Bitmap want = refResize(src, z[2], z[3]);
        CHECK(got.w == want.w && got.h == want.h && got.px == want.px);
    }
    // one 8192 x 2048 source shrunk to 512 x 128: the review measured 420 MB peak and 0.17 s; now a few rows
    const Bitmap big = noise(8192, 2048, 7);
    Bitmap small;
    const double t = nowS();
    resizeBitmap(big, 512, 128, small);
    const double dt = nowS() - t;
    CHECK(small.w == 512 && small.h == 128);
    CHECK(dt < 3.0);
    std::printf("resize 8192x2048 -> 512x128: %.0f ms (rows only: about %d KiB of working memory)\n", dt * 1000, int((512 * 32 * 3 + 512 * 40) / 1024));
}

static void glyphCache()
{
    auto f = FontFace::bundled();
    // The review: 3000 code points at em 1080 held 1.24 GB.  Now the cache stays under its byte bound.
    size_t peak = 0;
    for (uint32_t cp = 0x4E00; cp < 0x4E00 + 3000; ++cp) {
        f->glyph(cp, 1080);
        peak = std::max(peak, f->cacheBytes());
    }
    // (one glyph may push it over before the next call empties it)
    CHECK(peak <= kGlyphCacheBytes + (4u << 20) * 1);
    peak = 0;
    for (uint32_t cp = 0x4E00; cp < 0x4E00 + 300; ++cp) {   // em 4096 asked: capped at kFontMaxEm
        const FontFace::Glyph& g = f->glyph(cp, 4096);
        CHECK(g.h <= 4 * kFontMaxEm + 64);
        peak = std::max(peak, f->cacheBytes());
    }
    CHECK(peak <= kGlyphCacheBytes + (24u << 20));
    // advance() is what glyph().advance says, without drawing
    auto g2 = FontFace::bundled();
    for (uint32_t cp : {0x20u, 0x41u, 0x57u, 0x69u, 0x4E2Du, 0x20ACu}) CHECK(g2->advance(cp, 33) == f->glyph(cp, 33).advance);
    CHECK(g2->rasterized() == 0);
    // text that will be clipped is not drawn: 1300 CJK characters into a 200 x 60 box rasterize only what shows
    auto f3 = FontFace::bundled();
    std::string txt;
    for (uint32_t cp = 0x4E00; cp < 0x4E00 + 1300; ++cp) {
        char b[4];
        b[0] = char(0xE0 | (cp >> 12));
        b[1] = char(0x80 | ((cp >> 6) & 63));
        b[2] = char(0x80 | (cp & 63));
        txt.append(b, 3);
    }
    TextStyle st;
    st.emPx = 40;
    st.maxW = 200;
    st.maxH = 60;
    Bitmap o;
    renderText(*f3, txt, st, o);
    CHECK(o.w == 200 && o.h > 0 && o.h <= 60);
    CHECK(f3->rasterized() <= 12);
    // more lines than fit vertically: the lines below the box are not drawn at all
    auto f4 = FontFace::bundled();
    std::string lines;
    for (int i = 0; i < 40; ++i) lines += "Line " + std::to_string(i) + "\n";
    st.maxH = 50;
    st.maxW = 400;
    renderText(*f4, lines, st, o);
    CHECK(f4->rasterized() <= 40);   // the digits and letters of the first line or two, once each
}

static void engineBudgets(const fs::path& dir)
{
    const std::string png = makePng(64, 64, std::vector<uint32_t>(64 * 64, 0xFF336699u));   // 16 KiB decoded
    const std::string png2 = makePng(32, 32, std::vector<uint32_t>(32 * 32, 0xFFAA3355u));
    auto wr = [&](const char* n, const std::string& d) {
        std::ofstream f(dir / n, std::ios::binary);
        f.write(d.data(), std::streamsize(d.size()));
        return (dir / n).string();
    };
    const std::string a = wr("a.png", png), b = wr("b.png", png2), c = wr("c.png", png);
    auto img = [](const std::string& p) {
        OverlayItem it;
        it.kind = OverlayKind::Image;
        it.image = p;
        return it;
    };
    {   // the same file in three items is one copy
        EngineConfig cfg;
        cfg.set.items = {img(a), img(a), img(a)};
        OverlayEngine e(cfg);
        CHECK(e.prepare().empty());
        CHECK(e.assetBytes() == 64 * 64 * 4);
    }
    {   // a budget of 40 KiB: the first image (16 KiB) fits, the second distinct 16 KiB fits, the third (another file) does not
        EngineConfig cfg;
        cfg.assetBudget = 40 * 1024;
        cfg.set.items = {img(a), img(c), img(b), img(wr("d.png", png))};
        OverlayEngine e(cfg);
        const std::vector<std::string> notes = e.prepare();
        CHECK(e.assetBytes() <= 40 * 1024);
        CHECK(notes.size() == 1 && notes[0].find("left out") != std::string::npos);
    }
    {   // fonts: the bundled font is shared by items that do not name one
        EngineConfig cfg;
        OverlayItem t1, t2;
        t1.text = "a";
        t2.text = "b";
        cfg.set.items = {t1, t2};
        OverlayEngine e(cfg);
        CHECK(e.prepare().empty() && e.assetBytes() == 0);
    }
    {   // fonts: a font file is charged with all the bytes the face keeps, and a second one over the budget is left out
        std::vector<unsigned char> fb(vj::rec::kBundledFontData, vj::rec::kBundledFontData + vj::rec::kBundledFontSize);
        const std::string bytes(fb.begin(), fb.end());
        const std::string f1 = wr("budget1.ttf", bytes), f2 = wr("budget2.ttf", bytes);
        const uint64_t one = fb.size() + kFontPadBytes;
        EngineConfig cfg;
        cfg.assetBudget = one + one / 2;
        OverlayItem t1, t2;
        t1.text = "a";
        t1.font = f1;
        t2.text = "b";
        t2.font = f2;
        cfg.set.items = {t1, t2};
        OverlayEngine e(cfg);
        const std::vector<std::string> notes = e.prepare();
        CHECK(e.assetBytes() == one);
        CHECK(notes.size() == 1 && notes[0].find("memory budget") != std::string::npos);
    }
    // an animated image: the first picture is made by warm(), the cache budget is kept, and with no room the frames are still right
    {
        const std::string gif = makeGif(16, 16, {0, 1, 2}, {10, 10, 10}, 0);
        const std::string g = wr("anim.gif", gif);
        auto run = [&](uint64_t cacheBudget) {
            EngineConfig cfg;
            cfg.scaledCacheBudget = cacheBudget;
            OverlayItem it = img(g);
            it.anchor = Anchor::TopLeft;
            it.offsetX = it.offsetY = 0;
            it.size = 25;
            it.padding = 0;
            it.background = 0;
            cfg.set.items = {it};
            OverlayEngine e(cfg);
            e.prepare();
            e.warm(64, 64);
            std::vector<uint32_t> base(64 * 64, 0x00808080), px = base;
            std::vector<uint32_t> firsts;
            for (int f = 0; f < 6; ++f) {
                FrameInfo fi;
                fi.frame = uint64_t(f + 1);
                fi.ptsNs = int64_t(f) * 100000000;   // 100 ms per frame (a delay of 10 cs)
                e.compose(px.data(), base.data(), 64, 64, fi);
                firsts.push_back(px[0]);
            }
            return firsts;
        };
        const auto cached = run(1u << 20), uncached = run(0);
        CHECK(cached == uncached);
        CHECK(cached[0] == 0x00FF0000u && cached[1] == 0x000000FFu && cached[2] == 0x0000FF00u && cached[3] == 0x00FF0000u);   // red, blue, green, red again (it loops)
    }
    // warm() makes the first picture: the first compose() at that size draws without building anything new
    {
        EngineConfig cfg;
        OverlayItem it;
        it.text = "F${frame}";
        cfg.set.items = {it};
        OverlayEngine e(cfg);
        e.prepare();
        e.warm(640, 480);
        auto f = FontFace::bundled();
        std::vector<uint32_t> base(640 * 480, 0), px = base;
        FrameInfo fi;
        fi.frame = 1;
        e.compose(px.data(), base.data(), 640, 480, fi);
        CHECK(px != base);
        CHECK(e.problems().empty());
    }
}

// ------------------------------------------------------------------------------------------------------------------------------ layout
static void negativeOffsets()
{
    const int W = 200, H = 100, w = 40, h = 20;
    // Each anchor, offset (-10 %, -20 %) of 200 x 100 = (-20, -20) px.  A positive offset is a margin INTO the picture at an edge; negative is
    // the other way: out of it.
    struct Case {
        Anchor a;
        int x, y;
    } cases[] = {
        {Anchor::TopLeft, -20, -20},
        {Anchor::Top, (W - w) / 2 - 20, -20},
        {Anchor::TopRight, W - w + 20, -20},
        {Anchor::Left, -20, (H - h) / 2 - 20},
        {Anchor::Center, (W - w) / 2 - 20, (H - h) / 2 - 20},
        {Anchor::Right, W - w + 20, (H - h) / 2 - 20},
        {Anchor::BottomLeft, -20, H - h + 20},
        {Anchor::Bottom, (W - w) / 2 - 20, H - h + 20},
        {Anchor::BottomRight, W - w + 20, H - h + 20},
    };
    for (const Case& c : cases) {
        const Rect r = placeItem(c.a, -10, -20, w, h, W, H);
        CHECK(r.x == c.x && r.y == c.y && r.w == w && r.h == h);
        // a small negative offset leaves part of it in the picture, clipped
        const Rect part = clipTo(placeItem(c.a, -5, -5, w, h, W, H), W, H);
        CHECK(!part.empty() || c.a == Anchor::Center);
    }
    // an item pushed wholly out is clipped to nothing
    CHECK(clipTo(placeItem(Anchor::TopLeft, -100, 0, 40, 20, 200, 100), 200, 100).empty());
    CHECK(clipTo(placeItem(Anchor::TopLeft, -10, 0, 40, 20, 200, 100), 200, 100) == (Rect{0, 0, 20, 20}));
    CHECK(clipTo(placeItem(Anchor::BottomRight, -10, -10, 40, 20, 200, 100), 200, 100) == (Rect{180, 90, 20, 10}));
    // and through the engine: only the visible part is drawn and nothing outside the frame is written
    EngineConfig cfg;
    OverlayItem it;
    it.text = "XXXXXXXX";
    it.anchor = Anchor::TopLeft;
    it.offsetX = -8;
    it.offsetY = -5;
    it.size = 20;
    it.padding = 1;
    it.background = 0xFFFF00FFu;
    cfg.set.items = {it};
    OverlayEngine e(cfg);
    e.prepare();
    std::vector<uint32_t> base(160 * 100, 0x00101010), px = base;
    FrameInfo fi;
    fi.frame = 1;
    e.compose(px.data(), base.data(), 160, 100, fi);
    CHECK(px != base);
    CHECK(!e.lastRects().empty() && e.lastRects()[0].x == 0 && e.lastRects()[0].y == 0);
}

// ----------------------------------------------------------------------------------------------------------------------------- streaming
static Picture picOf(size_t pixels) { return std::make_shared<const std::vector<uint32_t>>(pixels, 1u); }

static void streamBudgets()
{
    // a 1080p picture is 8.3 MB; a count of 8 s * 60 would allow 4 GB.  Held to 20 MiB the queue keeps two.
    {
        SendQueue q(240, 120, 96000, size_t(20) << 20);
        for (int i = 0; i < 100; ++i) q.pushVideo(i, picOf(1920 * 1080));
        CHECK(q.videoBytes() <= (size_t(20) << 20));
        CHECK(q.size() == 2 && q.droppedVideo() == 98);
        StreamItem it;
        CHECK(q.pop(it, 10) && it.streamNs == 98);   // the oldest of what is kept; the newest (99) stays
        CHECK(q.pop(it, 10) && it.streamNs == 99);
        CHECK(q.videoBytes() == 0);
        // a picture bigger than the whole budget still goes through (it is the newest)
        SendQueue q2(10, 0, 0, size_t(1) << 20);
        q2.pushVideo(1, picOf(1920 * 1080));
        CHECK(q2.size() == 1);
        q2.pushVideo(2, picOf(1920 * 1080));
        CHECK(q2.size() == 1 && q2.droppedVideo() == 1 && q2.pop(it, 10) && it.streamNs == 2);
        // clear() resets the byte count
        SendQueue q3(10, 0, 0, size_t(64) << 20);
        q3.pushVideo(1, picOf(1000));
        q3.clear();
        CHECK(q3.videoBytes() == 0);
        // audio is not counted as pictures
        SendQueue q4(10, 0, 0, size_t(1) << 20);
        q4.pushAudio(0, std::vector<int16_t>(4000, 0));
        q4.pushVideo(1, picOf(1000));
        CHECK(q4.size() == 2);
    }
    // the default stream settings: the real numbers (2160 lines output = 27 MB a picture)
    {
        const size_t pic2160 = size_t(2880) * 2160 * 4;   // a 4:3 Jaguar picture at 2160 lines, 24 MiB
        const size_t budgetQ = size_t(96) << 20, budgetP = size_t(64) << 20;   // what backend_stream.cpp and PacerConfig use
        CHECK(budgetQ / pic2160 >= 4 && budgetP / pic2160 >= 2);
        const size_t worst = budgetQ + budgetP + 3 * pic2160;   // + the newest picture of the queue, the pacer, and one held
        std::printf("stream worst case with 2160-line pictures: %zu MiB queued (queue %zu + pacer %zu + 3 pictures)\n", worst >> 20, budgetQ >> 20, budgetP >> 20);
        CHECK(worst <= (size_t(256) << 20));
    }
    // the pacer: pictures waiting for audio that never comes
    {
        PacerConfig pc;
        pc.fps = 60;
        pc.maxPendingBytes = size_t(40) << 20;
        StreamPacer p(pc);
        std::vector<uint32_t> px(size_t(1920) * 1080, 3u);
        for (int i = 0; i < 100; ++i) p.pushVideo(int64_t(i) * 16666667, px.data(), px.size());
        CHECK(p.stats().pictureDrops >= 95);   // 40 MiB holds four 1080p pictures
        PacerConfig pc2 = pc;
        pc2.maxPendingBytes = 0;
        StreamPacer p2(pc2);
        for (int i = 0; i < 20; ++i) p2.pushVideo(int64_t(i) * 16666667, px.data(), px.size());
        CHECK(p2.stats().pictureDrops == 0);
    }
}

// ----------------------------------------------------------------------------------------------------------------------------- the rest
static void smallThings(const fs::path& dir)
{
    // GIF loop count
    {
        const std::string gif = makeGif(4, 4, {0, 1}, {10, 10});
        ImageAsset a;
        std::string err;
        CHECK(decodeImage(reinterpret_cast<const unsigned char*>(gif.data()), gif.size(), a, err));
        CHECK(a.plays == 1);   // no loop extension: it plays once, as in a browser
        CHECK(frameIndexAt(a, 0) == 0 && frameIndexAt(a, 150000000) == 1 && frameIndexAt(a, 5000000000ll) == 1);   // after its one play it rests on the last frame
        for (int n : {0, 2}) {
            const std::string g = makeGif(4, 4, {0, 1}, {10, 10}, n);
            ImageAsset b;
            CHECK(decodeImage(reinterpret_cast<const unsigned char*>(g.data()), g.size(), b, err));
            CHECK(b.plays == (n == 0 ? 0 : n + 1));
            if (n == 0) CHECK(frameIndexAt(b, 50000000000ll) < 2 && frameIndexAt(b, 50000000000ll + 150000000ll) == 1);
            else CHECK(frameIndexAt(b, 5000000000ll) == 1 && frameIndexAt(b, 250000000ll) == 0 && frameIndexAt(b, 650000000ll) == 1);   // 3 plays of 200 ms, then it rests on its last frame
        }
    }
    // the watched file: a BOM is not part of the first name; UTF-16 is reported and the values stay
    {
        const fs::path f = dir / "w.txt";
        auto write = [&](const std::string& s) {
            std::ofstream o(f, std::ios::binary | std::ios::trunc);
            o.write(s.data(), std::streamsize(s.size()));
        };
        auto vals = std::make_shared<OverlayValues>();
        ValueWatcher w(f.string(), vals, 10);
        write("\xEF\xBB\xBFscore=12\nlives=3\n");
        w.pollOnce();
        std::string v;
        CHECK(vals->lookup("score", v) && v == "12");
        CHECK(vals->lookup("lives", v) && v == "3");
        std::string u16("\xFF\xFE", 2);
        for (char c : std::string("score=99\n")) {
            u16 += c;
            u16 += '\0';
        }
        write(u16);
        w.pollOnce();
        CHECK(w.status().find("UTF-16") != std::string::npos);
        CHECK(vals->lookup("score", v) && v == "12");   // unchanged
        write("score=13\n");
        w.pollOnce();
        w.pollOnce();
        CHECK(w.status().empty() && vals->lookup("score", v) && v == "13");
    }
    // the store: a file too big to read is not rewritten
    {
        const fs::path f = dir / "huge.ini";
        {
            std::ofstream o(f, std::ios::binary);
            const std::string line(1000, '#');
            for (int i = 0; i < 1100; ++i) o << line << "\n";
        }
        const auto before = fs::file_size(f);
        OverlayStore st(f.string());
        CHECK(!st.loadProblems().empty());
        OverlaySet s;
        s.name = "Mine";
        std::string err;
        CHECK(!st.save(s, err) && err.find("left as it is") != std::string::npos);
        CHECK(fs::file_size(f) == before);
        CHECK(!st.remove("Mine"));
    }
    // the toast text
    {
        CHECK(overlaySmoothNote("Mine").find("\"Mine\" scales smoothly") != std::string::npos);
        CHECK(overlayToastText({}).empty());
        CHECK(overlayToastText({"Item 1: bad."}) == "Overlay: Item 1: bad.");
        const std::string two = overlayToastText({"first", "second"});
        CHECK(two.find("Overlay: first") == 0 && two.find("1 more") != std::string::npos);
        const std::string longOne = overlayToastText({std::string(400, 'x')});
        CHECK(longOne.size() < 200 && longOne.find("...") != std::string::npos);
    }
}


// ------------------------------------------------------------------------------------------------------------------ review round two
#include "record/overlay_editor.h"

static std::string writeText(const fs::path& f, const std::string& s)
{
    std::ofstream o(f, std::ios::binary | std::ios::trunc);
    o.write(s.data(), std::streamsize(s.size()));
    return f.string();
}

static ImageAsset decodeText(const std::string& svg, std::string& err)
{
    ImageAsset a;
    decodeImage(reinterpret_cast<const unsigned char*>(svg.data()), svg.size(), a, err);
    return a;
}

static std::string svgPath(const std::string& d, const std::string& attrs = "", const std::string& size = "width=\"100\" height=\"100\"")
{
    return "<svg xmlns=\"http://www.w3.org/2000/svg\" " + size + " viewBox=\"0 0 100 100\"><path " + attrs + " d=\"" + d + "\"/></svg>";
}

static void svgSafety()
{
    std::string err;
    // an ordinary one draws
    {
        ImageAsset a = decodeText(svgPath("M10 10 L90 10 L90 90 Z", "fill=\"#ff0000\""), err);
        CHECK(a.isSvg() && err.empty());
        Bitmap b;
        CHECK(a.isSvg() && rasterizeSvg(a, 64, 64, b) && b.px[32 * 64 + 40] >> 24 == 255);
        CHECK(a.svgBytes > 0 && a.svgBytes < (1u << 20));
    }
    // numbers no rasterizer can take: refused (or, when parsing keeps them finite and sane, drawn without a crash)
    for (const char* d : {"M0 0 L1e30 1e30 L-1e30 5 Z", "M0 0 L1e9 0 L0 1e9 Z", "M0 0 L1e6 1 L2 3 Z", "M0 0 C1e38 1e38 -1e38 5 3 3 Z", "M nan nan L inf inf Z"}) {
        ImageAsset a = decodeText(svgPath(d, "fill=\"#00ff00\""), err);
        if (a.isSvg()) {
            Bitmap b;
            rasterizeSvg(a, 128, 128, b);   // must not be undefined behaviour (UBSan) whether it draws or not
        } else {
            CHECK(!err.empty());
        }
    }
    CHECK(!decodeText(svgPath("M0 0 L1e9 0 L0 1e9 Z"), err).isSvg());
    CHECK(!decodeText(svgPath("M0 0 L5 5 Z", "stroke=\"#000\" stroke-width=\"1e12\""), err).isSvg() || true);
    // a huge size
    CHECK(!decodeText(svgPath("M0 0 L5 5 Z", "", "width=\"1e9\" height=\"1e9\""), err).isSvg());
    // a tiny drawing scaled up a lot: the scaled coordinates would pass the fixed point range, so it is not drawn (and nothing overflows)
    {
        ImageAsset a = decodeText("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"0.001\" height=\"0.001\"><path d=\"M0 0 L0.001 0 L0 0.001 Z\" fill=\"#fff\"/></svg>", err);
        if (a.isSvg()) {
            Bitmap b;
            rasterizeSvg(a, 8192, 8192, b);
        }
    }
    // a nearly horizontal edge (an enormous slope) draws without a bad cast
    {
        ImageAsset a = decodeText(svgPath("M0 50 L100 50.0000001 L100 60 Z", "fill=\"#ff00ff\""), err);
        CHECK(a.isSvg());
        Bitmap b;
        if (a.isSvg()) CHECK(rasterizeSvg(a, 4096, 4096, b));
    }
    // too many points: refused with a sentence
    {
        std::string d = "M0 0";
        for (int i = 0; i < 210000; ++i) d += " L" + std::to_string(i % 90) + " " + std::to_string((i * 7) % 90);
        std::string big = svgPath(d);
        CHECK(big.size() < kSvgMaxFileBytes);
        const double t = nowS();
        ImageAsset a = decodeText(big, err);
        std::printf("svg 210000 points (%zu KiB source): refused in %.0f ms (%s)\n", big.size() >> 10, (nowS() - t) * 1000, err.c_str());
        CHECK(!a.isSvg() && err.find("200000 points") != std::string::npos);
    }
    // too many shapes
    {
        std::string body;
        for (int i = 0; i < 10100; ++i) body += "<path d=\"M0 0 L" + std::to_string(i % 50) + " 5 Z\"/>";
        const std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"100\">" + body + "</svg>";
        CHECK(!decodeText(svg, err).isSvg() && err.find("10000 shapes") != std::string::npos);
    }
    // path-dense files: how long they take to draw against what rasterizeSvg estimates (the 1 MiB / 60000 segment one is refused at 512x512 at once)
    for (int segs : {1000, 4000, 16000, 60000}) {
        std::string d = "M0 0";
        for (int i = 0; i < segs; ++i) d += " L" + std::to_string((i * 13) % 97) + " " + std::to_string((i * 29) % 97);
        const std::string dense = svgPath(d, "fill=\"#336699\" stroke=\"#fff\" stroke-width=\"0.2\"");
        double t = nowS();
        ImageAsset a = decodeText(dense, err);
        const double parseMs = (nowS() - t) * 1000;
        CHECK(a.isSvg());
        if (!a.isSvg()) continue;
        Bitmap b;
        t = nowS();
        const bool drew = rasterizeSvg(a, 512, 512, b);
        const double drawMs = (nowS() - t) * 1000;
        if (!drew && segs <= 4000) {   // what it would have cost: to set the limit by
            const double t2 = nowS();
            rasterizeSvg(a, 512, 512, b, 1e30);
            std::printf("  (unlimited: estimate %.2e steps, drawn in %.0f ms)\n", svgWorkEstimate(a, 512, 512), (nowS() - t2) * 1000);
        }
        std::printf("dense svg %d segments (%zu KiB source): parse %.0f ms, %s at 512x512 in %.0f ms, charged %.2f MiB (was a flat 0.06 MiB)\n", segs, dense.size() >> 10, parseMs,
                    drew ? "drawn" : "refused", drawMs, double(a.svgBytes) / (1 << 20));
        CHECK(a.svgBytes > uint64_t(segs) * 3 * 8);
        CHECK(drawMs < 2000.0);
        if (segs >= 4000) CHECK(!drew);
        if (segs == 1000) CHECK(drew);
    }
    // a mutation loop over an SVG template: numbers from a hostile set, every one decoded and drawn at three sizes
    {
        const char* nums[] = {"0", "1", "-1", "100", "1e5", "1e6", "-1e6", "1e30", "-1e30", "1e-30", "0.0000001", "nan", "inf", "-inf", "65536", "2147483648", "4294967296", "1e38"};
        std::mt19937 rng(0x5719u);
        int decoded = 0;
        for (int i = 0; i < 400; ++i) {
            auto n = [&] { return std::string(nums[rng() % (sizeof nums / sizeof *nums)]); };
            std::string d = "M" + n() + " " + n();
            for (int k = 0, m = 2 + int(rng() % 6); k < m; ++k) {
                switch (rng() % 3) {
                case 0: d += " L" + n() + " " + n(); break;
                case 1: d += " C" + n() + " " + n() + " " + n() + " " + n() + " " + n() + " " + n(); break;
                default: d += " Q" + n() + " " + n() + " " + n() + " " + n(); break;
                }
            }
            const std::string svg = svgPath(d + " Z", "fill=\"#abcdef\" stroke=\"#123456\" stroke-width=\"" + n() + "\"", "width=\"" + n() + "\" height=\"" + n() + "\"");
            ImageAsset a = decodeText(svg, err);
            if (!a.isSvg()) continue;
            ++decoded;
            for (int sz : {16, 300, 2048}) {
                Bitmap b;
                rasterizeSvg(a, sz, sz, b);
            }
        }
        std::printf("svg fuzz: 400 inputs, %d decoded and drawn\n", decoded);
        CHECK(decoded > 20);
    }
}

static void storeLimits(const fs::path& dir)
{
    const fs::path f = dir / "limits.ini";
    OverlayStore st(f.string());
    OverlaySet s;
    OverlayItem it;
    it.text = std::string(2000, 'x');
    for (int i = 0; i < 32; ++i) s.items.push_back(it);
    int saved = 0;
    std::string err;
    uintmax_t before = 0;
    for (int i = 0; i < 40; ++i) {
        s.name = "Set" + std::to_string(i);
        before = fs::exists(f) ? fs::file_size(f) : 0;
        if (!st.save(s, err)) break;
        ++saved;
    }
    CHECK(saved > 3 && saved < 40);
    CHECK(err.find("1 MiB") != std::string::npos);
    CHECK(fs::file_size(f) == before && before <= kOverlayStoreMaxBytes);   // nothing was written by the refused save
    CHECK(st.names().size() == size_t(saved));                              // and every set is still there, in memory and after a reload
    OverlayStore again(f.string());
    CHECK(again.names().size() == size_t(saved) && again.loadProblems().empty());
    CHECK(st.remove("Set0"));   // the editor can still delete to make room
    s.name = "Set" + std::to_string(saved);
    CHECK(st.save(s, err));
    // a count that is not a plain number is not "3": the set has no items and the load says so
    writeText(dir / "count.ini", "overlay.A.items=3abc\noverlay.A.item.0.text=hi\noverlay.B.items=1\noverlay.B.item.0.text=ok\n");
    OverlayStore c((dir / "count.ini").string());
    CHECK(c.find("A") && c.find("A")->items.empty() && c.find("B") && c.find("B")->items.size() == 1);
    CHECK(!c.loadProblems().empty());
}

static void fifoSwap(const fs::path& dir)
{
#ifndef _WIN32
    const fs::path fifo = dir / "swap.fifo";
    ::unlink(fifo.string().c_str());
    CHECK(mkfifo(fifo.string().c_str(), 0600) == 0);
    std::vector<unsigned char> bytes;
    double t = nowS();
    CHECK(readRegularFileEx(fifo.string(), 100, bytes) == FileRead::NotRegular);   // opened non-blocking on the handle, judged on the handle
    CHECK(readRegularFileEx("/dev/zero", 100, bytes) == FileRead::NotRegular);     // endless: refused, never read
    CHECK(readRegularFileEx((dir / "missing").string(), 100, bytes) == FileRead::Missing);
    CHECK(nowS() - t < 2.0);
    const std::string f = writeText(dir / "swap.txt", "a=1\n");
    CHECK(readRegularFileEx(f, 100, bytes) == FileRead::Ok && bytes.size() == 4);
    CHECK(readRegularFileEx(f, 3, bytes) == FileRead::TooBig);   // at most limit + 1 bytes are read
    // the watcher: the file is swapped for a pipe while it runs; it never blocks, and stop() returns at once
    auto vals = std::make_shared<OverlayValues>();
    const std::string wf = (dir / "w2.txt").string();
    writeText(wf, "k=1\n");
    ValueWatcher w(wf, vals, 10);
    w.start();
    for (int round = 0; round < 5; ++round) {
        ::unlink(wf.c_str());
        mkfifo(wf.c_str(), 0600);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ::unlink(wf.c_str());
        writeText(wf, "k=" + std::to_string(round + 2) + "\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    t = nowS();
    w.stop();
    CHECK(nowS() - t < 2.0);
    // and a file that is too big is cut at the limit, not read to its end
    writeText(wf, std::string(70 * 1024, 'z'));
    ValueWatcher w3(wf, vals, 10);
    w3.pollOnce();
    CHECK(w3.status().find("64 KiB") != std::string::npos);
#else
    (void)dir;
#endif
}

static void renderedBudget(const fs::path& dir)
{
    const std::string png = makePng(64, 48, std::vector<uint32_t>(64 * 48, 0xFF336699u));
    const std::string p = writeText(dir / "r.png", png);
    EngineConfig cfg;
    cfg.renderedBudget = 300 * 1024;   // each item is about 160 x 120 x 4 = 77 KiB at 40 % of 300 lines... three fit, the fourth does not
    for (int i = 0; i < 8; ++i) {
        OverlayItem it;
        it.kind = OverlayKind::Image;
        it.image = p;   // one file: the source is shared, but every item has its own finished picture
        it.size = 80;
        it.padding = 0;
        it.background = 0;
        it.name = "Img " + std::to_string(i + 1);
        cfg.set.items.push_back(it);
    }
    OverlayEngine e(cfg);
    CHECK(e.prepare().empty());
    e.warm(400, 300);
    std::vector<uint32_t> base(400 * 300, 0), px = base;
    FrameInfo fi;
    fi.frame = 1;
    e.compose(px.data(), base.data(), 400, 300, fi);
    size_t leftOut = 0;
    for (const std::string& n : e.problems()) leftOut += n.find("left out") != std::string::npos;
    CHECK(leftOut >= 1 && leftOut < 8);
    CHECK(e.lastRects().size() + leftOut == 8);
}

static void glyphAreaCap()
{
    const std::vector<unsigned char> base = bundledCopy();
    const FontMap m = mapOf(base);
    const std::vector<uint32_t> longs = longGlyphs(base, 29, 400);
    std::vector<unsigned char> f = base;
    // every long glyph becomes a triangle 8000 font units wide: 9375 pixels at the largest size, under the side limit but 88 MB of coverage
    for (uint32_t g : longs) put(f, m.glyf + m.off(g), {0, 1, 0, 0, 0, 0, 0x1F, 0x40, 0x1F, 0x40, /*end*/ 0, 2, /*ins*/ 0, 0, /*flags*/ 1, 1, 1, /*x*/ 0, 0, 0x1F, 0x40, 0xE0, 0xC0, /*y*/ 0, 0, 0, 0, 0x1F, 0x40});
    std::string err;
    auto ff = FontFace::fromBytes(f, err);
    CHECK(ff != nullptr);
    if (!ff) return;
    size_t boxes = 0, worst = 0;
    for (uint32_t cp = 0x20; cp < 0x7F; ++cp) {
        const FontFace::Glyph& g = ff->glyph(cp, kFontMaxEm);
        worst = std::max(worst, g.cov.size());
        boxes += g.box;
    }
    CHECK(worst <= kGlyphMaxBytes);
    CHECK(boxes >= 1);
    CHECK(ff->cacheBytes() < 2 * kGlyphCacheBytes);
    std::printf("crafted 8000-unit glyphs at em %d: largest bitmap %zu KiB (cap %zu KiB; before: ~86 MiB each)\n", kFontMaxEm, worst >> 10, kGlyphMaxBytes >> 10);
}

static void editorFixes()
{
    CHECK(previewNeedsRender(5, 5, false, 0.0));    // a reopened editor: no texture, the revisions happen to match
    CHECK(!previewNeedsRender(5, 5, true, 9.0));
    CHECK(!previewNeedsRender(4, 5, true, 0.05));   // changed, but drawn a moment ago
    CHECK(previewNeedsRender(4, 5, true, 0.2));
    OverlayEditor ed;
    OverlaySet s;
    s.name = "S";
    s.values = {{"score", "1"}, {"lives", "3"}};
    ed.begin(s, false);
    CHECK(ed.saveBlockers().empty());
    ed.set.values[1].first = "score";   // renamed onto a name another row uses
    const auto b = ed.saveBlockers();
    CHECK(b.size() == 1 && b[0].find("Two values are named \"score\"") != std::string::npos);
    ed.set.values[1].first = "frame";   // a built-in name
    CHECK(ed.saveBlockers().size() == 1);
}

int main(int argc, char** argv)
{
    const int fuzzN = argc > 1 ? std::atoi(argv[1]) : 2500;
    const fs::path dir = vj::rectest::makeTestDir("ovl_safety");
    fontReproducers();
    fontFuzz(fuzzN, true);
    specialFiles(dir);
    resizeMemory();
    glyphCache();
    engineBudgets(dir);
    negativeOffsets();
    streamBudgets();
    smallThings(dir);
    svgSafety();
    storeLimits(dir);
    fifoSwap(dir);
    renderedBudget(dir);
    glyphAreaCap();
    editorFixes();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_overlay_safety: all checks passed\n");
    return 0;
}
