#include "record/overlay_image.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include "record/overlay_file.h"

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
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_MAX_DIMENSIONS 8192
#define STB_IMAGE_IMPLEMENTATION
#include "stb/stb_image.h"
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace vj::rec {

namespace {

struct SvgDeleter {
    void operator()(void* p) const { nsvgDelete(static_cast<NSVGimage*>(p)); }
};

uint32_t pack(const unsigned char* p) { return (uint32_t(p[3]) << 24) | (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2]; }

bool sideOk(int w, int h) { return w > 0 && h > 0 && w <= kImageMaxSide && h <= kImageMaxSide && uint64_t(w) * uint64_t(h) <= kImageMaxFramePixels; }

bool isGif(const unsigned char* d, size_t n) { return n >= 6 && (std::memcmp(d, "GIF87a", 6) == 0 || std::memcmp(d, "GIF89a", 6) == 0); }

bool looksSvg(const unsigned char* d, size_t n)
{
    // "<svg" or "<?xml" near the start (after a BOM and blanks).
    size_t i = 0;
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) i = 3;
    while (i < n && (d[i] == ' ' || d[i] == '\t' || d[i] == '\r' || d[i] == '\n')) ++i;
    if (i + 4 <= n && std::memcmp(d + i, "<svg", 4) == 0) return true;
    if (i + 5 <= n && std::memcmp(d + i, "<?xml", 5) == 0) return true;
    if (i + 9 <= n && std::memcmp(d + i, "<!DOCTYPE", 9) == 0) return true;
    return false;
}

}  // namespace

bool scanGif(const unsigned char* d, size_t n, int& w, int& h, int& frames, int* loops)
{
    w = h = frames = 0;
    if (loops) *loops = -1;
    if (!isGif(d, n) || n < 13) return false;
    w = d[6] | (d[7] << 8);
    h = d[8] | (d[9] << 8);
    size_t p = 13;
    if (d[10] & 0x80) p += size_t(3) << ((d[10] & 7) + 1);
    auto skipSub = [&](size_t& q) {   // sub-blocks up to and including the 0 terminator
        while (q < n) {
            const size_t len = d[q++];
            if (len == 0) return true;
            if (q + len > n) return false;
            q += len;
        }
        return false;
    };
    while (p < n) {
        const unsigned char b = d[p++];
        if (b == 0x3B) return frames > 0;   // trailer
        if (b == 0x21) {                     // extension: label, sub-blocks
            if (p >= n) return false;
            const unsigned char label = d[p];
            ++p;
            if (label == 0xFF && loops && p + 1 + 11 + 5 <= n && d[p] == 11 &&
                (std::memcmp(d + p + 1, "NETSCAPE2.0", 11) == 0 || std::memcmp(d + p + 1, "ANIMEXTS1.0", 11) == 0) && d[p + 12] == 3 && d[p + 13] == 1)
                *loops = d[p + 14] | (d[p + 15] << 8);
            if (!skipSub(p)) return false;
        } else if (b == 0x2C) {              // image: 9 bytes, a local table, the code size, sub-blocks
            if (p + 9 > n) return false;
            const unsigned char fl = d[p + 8];
            p += 9;
            if (fl & 0x80) p += size_t(3) << ((fl & 7) + 1);
            if (p >= n) return false;
            ++p;
            if (!skipSub(p)) return false;
            if (++frames > kGifMaxFrames) return false;
        } else {
            return false;
        }
    }
    return false;
}

namespace {

// The parsed SVG is checked before it is ever rasterized (nanosvgrast casts scaled positions and slopes to int without looking): every
// number must be finite and in a sane range, and the counts of shapes, paths and points are bounded.  Returns a plain sentence, or "".
std::string checkSvg(const NSVGimage* img, uint64_t& bytes, float& extent)
{
    auto sane = [](float v, float lim) { return std::isfinite(v) && std::fabs(v) <= lim; };
    int shapes = 0, paths = 0;
    long long points = 0;
    for (const NSVGshape* sh = img->shapes; sh; sh = sh->next) {
        if (++shapes > kSvgMaxShapes) return "The SVG has more than 10000 shapes.";
        if (!sane(sh->strokeWidth, kSvgMaxCoord) || !sane(sh->miterLimit, 1e4f) || !sane(sh->opacity, 1e4f) || !sane(sh->strokeDashOffset, kSvgMaxCoord))
            return "The SVG has a number that is out of range.";
        for (int i = 0; i < 6; ++i)
            if (!sane(sh->xform[i], 1e6f)) return "The SVG has a number that is out of range.";
        for (int i = 0; i < sh->strokeDashCount && i < 8; ++i)
            if (!sane(sh->strokeDashArray[i], kSvgMaxCoord)) return "The SVG has a number that is out of range.";
        for (int g = 0; g < 2; ++g) {
            const NSVGpaint& pt = g ? sh->stroke : sh->fill;
            if (pt.type != NSVG_PAINT_LINEAR_GRADIENT && pt.type != NSVG_PAINT_RADIAL_GRADIENT) continue;
            const NSVGgradient* gr = pt.gradient;
            if (!gr || gr->nstops < 0 || gr->nstops > 4096) return "The SVG has a gradient that is out of range.";
            for (int i = 0; i < 6; ++i)
                if (!sane(gr->xform[i], 1e9f)) return "The SVG has a gradient that is out of range.";
            if (!sane(gr->fx, 1e9f) || !sane(gr->fy, 1e9f)) return "The SVG has a gradient that is out of range.";
            for (int i = 0; i < gr->nstops; ++i)
                if (!sane(gr->stops[i].offset, 1e6f)) return "The SVG has a gradient that is out of range.";
            bytes += sizeof(NSVGgradient) + uint64_t(std::max(0, gr->nstops)) * sizeof(NSVGgradientStop);
        }
        bytes += sizeof(NSVGshape);
        extent = std::max(extent, sh->strokeWidth);
        for (const NSVGpath* pa = sh->paths; pa; pa = pa->next) {
            if (++paths > kSvgMaxPaths) return "The SVG has more than 20000 paths.";
            if (pa->npts < 0 || !pa->pts) return "The SVG is damaged.";
            points += pa->npts;
            if (points > kSvgMaxPoints) return "The SVG has more than 200000 points: it is too detailed to draw on every picture.";
            for (int i = 0; i < pa->npts * 2; ++i)
                if (!sane(pa->pts[i], kSvgMaxCoord)) return "The SVG has coordinates that are too large (more than 100000 units from the origin).";
            for (int i = 0; i < pa->npts * 2; ++i) extent = std::max(extent, std::fabs(pa->pts[i]));
            bytes += sizeof(NSVGpath) + uint64_t(pa->npts) * 2 * sizeof(float);
        }
    }
    return std::string();
}

}  // namespace

bool decodeImage(const unsigned char* data, size_t size, ImageAsset& out, std::string& err)
{
    out = ImageAsset();
    err.clear();
    if (!data || size == 0) {
        err = "The image file is empty.";
        return false;
    }
    if (looksSvg(data, size)) {
        if (size > kSvgMaxFileBytes) {
            err = "The SVG file is bigger than 2 MiB.";
            return false;
        }
        std::vector<char> text(data, data + size);
        text.push_back('\0');
        NSVGimage* img = nsvgParse(text.data(), "px", 96.0f);
        if (!img) {
            err = "The SVG file could not be read.";
            return false;
        }
        std::shared_ptr<void> hold(img, SvgDeleter());
        if (!(img->width > 0.0f) || !(img->height > 0.0f) || !std::isfinite(img->width) || !std::isfinite(img->height)) {
            err = "The SVG file has no size.";
            return false;
        }
        if (!(img->width <= kSvgMaxCoord) || !(img->height <= kSvgMaxCoord)) {
            err = "The SVG's size is more than 100000 units.";
            return false;
        }
        uint64_t svgBytes = 0;
        float extent = 0;
        err = checkSvg(img, svgBytes, extent);
        if (!err.empty()) return false;
        const double w = std::min<double>(img->width, 1 << 20), h = std::min<double>(img->height, 1 << 20);
        out.w = std::max(1, int(std::min<double>(w, kImageMaxSide)));
        out.h = std::max(1, int(std::min<double>(h, kImageMaxSide)));
        out.svg = hold;
        out.svgBytes = svgBytes + 4096;
        out.svgExtent = extent;
        out.frames.clear();
        out.delayMs.clear();
        out.totalMs = 0;
        return true;
    }
    if (size > kImageMaxFileBytes) {
        err = "The image file is bigger than 16 MiB.";
        return false;
    }
    if (isGif(data, size)) {
        int w = 0, h = 0, frames = 0, loops = -1;
        if (!scanGif(data, size, w, h, frames, &loops)) {
            err = frames > kGifMaxFrames ? "The GIF has more than 500 frames." : "The GIF file is damaged.";
            return false;
        }
        if (!sideOk(w, h)) {
            err = "The GIF is bigger than 8192 pixels on a side or 16 megapixels.";
            return false;
        }
        if (uint64_t(w) * uint64_t(h) * 4ull * uint64_t(frames) > kImageMaxDecodedBytes) {
            err = "The GIF would need more than 128 MiB decoded.";
            return false;
        }
        int* delays = nullptr;
        int x = 0, y = 0, z = 0, comp = 0;
        unsigned char* px = stbi_load_gif_from_memory(data, int(size), &delays, &x, &y, &z, &comp, 4);
        if (!px || z < 1 || x != w || y != h) {
            if (px) stbi_image_free(px);
            if (delays) stbi_image_free(delays);
            err = "The GIF could not be decoded.";
            return false;
        }
        out.w = x;
        out.h = y;
        out.plays = loops < 0 ? 1 : (loops == 0 ? 0 : loops + 1);
        for (int f = 0; f < z; ++f) {
            Bitmap b;
            b.reset(x, y);
            const unsigned char* src = px + size_t(f) * size_t(x) * size_t(y) * 4;
            for (size_t i = 0; i < b.px.size(); ++i) b.px[i] = pack(src + i * 4);
            out.frames.push_back(std::move(b));
            int d = delays ? delays[f] : 0;
            if (d <= 10) d = 100;
            out.delayMs.push_back(std::min(d, 60000));
            out.totalMs += out.delayMs.back();
        }
        stbi_image_free(px);
        if (delays) stbi_image_free(delays);
        return true;
    }
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(data, int(size), &w, &h, &comp)) {
        err = "That is not a PNG, JPEG, GIF or SVG image.";
        return false;
    }
    if (!sideOk(w, h)) {
        err = "The image is bigger than 8192 pixels on a side or 16 megapixels.";
        return false;
    }
    unsigned char* px = stbi_load_from_memory(data, int(size), &w, &h, &comp, 4);
    if (!px) {
        err = "The image could not be decoded.";
        return false;
    }
    Bitmap b;
    b.reset(w, h);
    for (size_t i = 0; i < b.px.size(); ++i) b.px[i] = pack(px + i * 4);
    stbi_image_free(px);
    out.w = w;
    out.h = h;
    out.frames.push_back(std::move(b));
    out.delayMs.push_back(100);
    out.totalMs = 100;
    return true;
}

bool loadImageFile(const std::string& path, ImageAsset& out, std::string& err)
{
    out = ImageAsset();
    std::vector<unsigned char> bytes;
    if (!readRegularFile(path, kImageMaxFileBytes, "image", bytes, err)) return false;
    return decodeImage(bytes.data(), bytes.size(), out, err);
}

size_t frameIndexAt(const ImageAsset& a, int64_t ptsNs)
{
    if (a.frames.size() <= 1 || a.totalMs <= 0) return 0;
    int64_t t = std::max<int64_t>(ptsNs, 0) / 1000000;
    if (a.plays > 0 && t >= a.totalMs * a.plays) return a.frames.size() - 1;   // played as often as it asks: it rests on its last frame
    t %= a.totalMs;
    for (size_t i = 0; i < a.frames.size(); ++i) {
        if (t < a.delayMs[i]) return i;
        t -= a.delayMs[i];
    }
    return a.frames.size() - 1;
}

// The rasterizer's work at this scale: with R the sum of the edges' heights in subscanlines (5 per pixel), the active list holds R / (5 h) edges on
// average and every one of the R crossings walks it.  Strokes have two sides.  Control polygons are never shorter than the curves, so this is an upper bound.
static double svgWork(const NSVGimage* img, float scale, int dh)
{
    double rows = 0;
    for (const NSVGshape* sh = img->shapes; sh; sh = sh->next) {
        const double sides = sh->stroke.type != NSVG_PAINT_NONE ? 3.0 : 1.0;
        const double widthRows = sh->stroke.type != NSVG_PAINT_NONE ? double(sh->strokeWidth) * scale : 0.0;
        for (const NSVGpath* pa = sh->paths; pa; pa = pa->next) {
            double r = 0;
            for (int i = 1; i < pa->npts; ++i) r += std::fabs(double(pa->pts[i * 2 + 1] - pa->pts[(i - 1) * 2 + 1])) + widthRows;
            rows += r * sides * scale;
        }
    }
    rows *= 5.0;   // subscanlines
    return rows * rows / (5.0 * std::max(1, dh));
}

bool rasterizeSvg(const ImageAsset& a, int dw, int dh, Bitmap& out, double maxWork)
{
    out = Bitmap();
    if (!a.svg || dw <= 0 || dh <= 0 || dw > kImageMaxSide || dh > kImageMaxSide) return false;
    NSVGimage* img = static_cast<NSVGimage*>(a.svg.get());
    const float sx = float(dw) / img->width, sy = float(dh) / img->height;
    // The rasterizer keeps positions in 22.10 fixed point: at this scale nothing may reach past 400000 pixels (the strokes included).
    if (!(a.svgExtent * std::min(sx, sy) <= 400000.0f)) return false;
    if (svgWork(img, std::min(sx, sy), dh) > maxWork) return false;   // too detailed to draw on every picture at this size
    NSVGrasterizer* r = nsvgCreateRasterizer();   // after the checks: nothing between here and its delete returns
    if (!r) return false;
    out.reset(dw, dh);
    std::vector<unsigned char> buf(size_t(dw) * size_t(dh) * 4, 0);
    nsvgRasterize(r, img, 0, 0, std::min(sx, sy), buf.data(), dw, dh, dw * 4);
    nsvgDeleteRasterizer(r);
    for (size_t i = 0; i < out.px.size(); ++i) out.px[i] = pack(buf.data() + i * 4);
    return true;
}

}  // namespace vj::rec

namespace vj::rec {
double svgWorkEstimate(const ImageAsset& a, int dw, int dh)
{
    if (!a.svg || dw <= 0 || dh <= 0) return 0;
    const NSVGimage* img = static_cast<const NSVGimage*>(a.svg.get());
    return svgWork(img, std::min(float(dw) / img->width, float(dh) / img->height), dh);
}
}  // namespace vj::rec
