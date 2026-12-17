#include "record/overlay_blend.h"

#include <algorithm>
#include <cstring>

namespace vj::rec {

void Bitmap::reset(int nw, int nh, uint32_t fill)
{
    w = std::max(nw, 0);
    h = std::max(nh, 0);
    px.assign(size_t(w) * size_t(h), fill);
}

uint32_t overStraight(uint32_t under, uint32_t over)
{
    const uint32_t oa = over >> 24, ua = under >> 24;
    if (oa == 255) return over;
    if (oa == 0) return under;
    // outA = oa + ua * (255 - oa) / 255; colour = (over * oa + under * ua * (255 - oa) / 255) / outA
    const uint32_t ut = div255(ua * (255 - oa));   // the under layer's weight left after `over`
    const uint32_t oa2 = oa + ut;                  // <= 255
    if (oa2 == 0) return 0;
    uint32_t out = oa2 << 24;
    for (int sh = 0; sh <= 16; sh += 8) {
        const uint32_t oc = (over >> sh) & 255u, uc = (under >> sh) & 255u;
        const uint32_t c = (oc * oa + uc * ut + oa2 / 2) / oa2;
        out |= std::min(c, 255u) << sh;
    }
    return out;
}

namespace {

// result = div255(src * a + dst * (255 - a)) per channel, a in 1..254, two lanes at a time: red and blue share one 32-bit word with 16 bits
// each (every sum is at most 65025, so the lanes never meet), green is on its own.  div255(v) = (v + 128 + ((v + 128) >> 8)) >> 8 for
// v <= 65025 is the same nearest-integer rounding as (v + 127) / 255 (the unit test compares the two over the whole range).
inline uint32_t mix(uint32_t dst, uint32_t src, uint32_t a)
{
    const uint32_t ia = 255u - a;
    uint32_t rb = (src & 0x00FF00FFu) * a + (dst & 0x00FF00FFu) * ia + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00FF00FFu)) >> 8) & 0x00FF00FFu;
    uint32_t g = ((src >> 8) & 255u) * a + ((dst >> 8) & 255u) * ia + 128u;
    g = (g + (g >> 8)) >> 8;
    return (dst & 0xFF000000u) | rb | (g << 8);
}

}  // namespace

uint32_t blendOntoFrame(uint32_t dst, uint32_t src, unsigned opacity255)
{
    const uint32_t a = opacity255 >= 255 ? (src >> 24) : div255((src >> 24) * opacity255);
    if (a == 0) return dst;
    if (a == 255) return (dst & 0xFF000000u) | (src & 0x00FFFFFFu);
    return mix(dst, src, a);
}

void blitOntoFrame(uint32_t* frame, int fw, int fh, const Bitmap& src, int x, int y, unsigned opacity255)
{
    if (!frame || src.empty() || fw <= 0 || fh <= 0 || opacity255 == 0) return;
    const unsigned op = std::min(opacity255, 255u);
    const long long x0 = std::max<long long>(x, 0), y0 = std::max<long long>(y, 0);
    const long long x1 = std::min<long long>((long long)x + src.w, fw), y1 = std::min<long long>((long long)y + src.h, fh);
    for (long long yy = y0; yy < y1; ++yy) {
        const uint32_t* s = &src.px[size_t(yy - y) * size_t(src.w) + size_t(x0 - x)];
        uint32_t* d = frame + size_t(yy) * size_t(fw) + size_t(x0);
        for (long long xx = x0; xx < x1; ++xx, ++s, ++d) {
            const uint32_t p = *s;
            const uint32_t a = op == 255 ? (p >> 24) : div255((p >> 24) * op);
            if (a == 0) continue;
            *d = a == 255 ? ((*d & 0xFF000000u) | (p & 0x00FFFFFFu)) : mix(*d, p, a);
        }
    }
}

void upscaleReplicate(const uint32_t* src, unsigned sw, unsigned sh, uint32_t* dst, unsigned k)
{
    const size_t dw = size_t(sw) * k;
    for (unsigned y = 0; y < sh; ++y) {
        uint32_t* row = dst + size_t(y) * k * dw;
        const uint32_t* in = src + size_t(y) * sw;
        if (k == 1) {
            std::memcpy(row, in, size_t(sw) * sizeof(uint32_t));
            continue;
        }
        for (unsigned x = 0; x < sw; ++x) {
            const uint32_t p = in[x];
            uint32_t* o = row + size_t(x) * k;
            for (unsigned i = 0; i < k; ++i) o[i] = p;
        }
        for (unsigned r = 1; r < k; ++r) std::memcpy(row + size_t(r) * dw, row, dw * sizeof(uint32_t));
    }
}

namespace {

struct Pm {   // premultiplied sums, 16.16-ish weights are folded in by the caller
    uint64_t a = 0, r = 0, g = 0, b = 0;
};

inline Pm premul(uint32_t p)
{
    const uint64_t a = p >> 24;
    Pm m;
    m.a = a * 255;   // keep alpha on the same 0..65025 scale as the premultiplied colour
    m.r = ((p >> 16) & 255u) * a;
    m.g = ((p >> 8) & 255u) * a;
    m.b = (p & 255u) * a;
    return m;
}

inline uint32_t unpremul(const Pm& m, uint64_t div)   // m / div is on the 0..65025 scale
{
    if (div == 0) return 0;
    const uint64_t a65 = (m.a + div / 2) / div;   // alpha * 255
    const uint64_t a = std::min<uint64_t>((a65 + 127) / 255, 255);
    if (a == 0) return 0;
    auto ch = [&](uint64_t v) {
        const uint64_t c = (v + div / 2) / div;   // colour * alpha
        return (uint32_t)std::min<uint64_t>((c + a / 2) / a, 255);
    };
    return (uint32_t(a) << 24) | (ch(m.r) << 16) | (ch(m.g) << 8) | ch(m.b);
}

// One axis: for output i of n, the input range and (growing) the interpolation weight out of 256.
}  // namespace

void resizeBitmap(const Bitmap& src, int dw, int dh, Bitmap& dst)
{
    dst.reset(dw, dh);
    if (src.empty() || dst.empty()) return;
    const int sw = src.w, sh = src.h;
    if (sw == dw && sh == dh) {
        dst.px = src.px;
        return;
    }
    // The horizontal pass makes ONE premultiplied row (dw values) at a time from a source row, and the vertical pass combines the few rows an
    // output row needs (two for growing, the covered range for shrinking), so the working memory is a handful of rows, not dw x sh.
    struct Hx {
        int a0 = 0, a1 = 0;     // growing: the two source columns; shrinking: [a0, a1)
        long long f = 0;        // growing: the weight of a1 out of 256
        uint64_t div = 1;
    };
    std::vector<Hx> hx(static_cast<size_t>(dw));
    for (int x = 0; x < dw; ++x) {
        Hx& h = hx[size_t(x)];
        if (dw >= sw) {   // bilinear, sample centres
            const long long pos = ((2LL * x + 1) * sw - dw) * 128 / dw;   // (x + 0.5) * sw / dw - 0.5, in 1/256
            long long x0 = pos >= 0 ? pos / 256 : -((-pos + 255) / 256);   // floor
            h.f = pos - x0 * 256;
            long long x1 = x0 + 1;
            h.a0 = int(std::max<long long>(0, std::min<long long>(sw - 1, x0)));
            h.a1 = int(std::max<long long>(0, std::min<long long>(sw - 1, x1)));
            h.div = 256;
        } else {          // box average over the source columns this one covers
            h.a0 = int(int64_t(x) * sw / dw);
            h.a1 = std::min(std::max(h.a0 + 1, int((int64_t(x + 1) * sw + dw - 1) / dw)), sw);
            h.div = uint64_t(std::max(1, h.a1 - h.a0));
        }
    }
    const bool bilX = dw >= sw;
    auto hrow = [&](int y, std::vector<Pm>& out) {
        const uint32_t* row = src.px.data() + size_t(y) * size_t(sw);
        for (int x = 0; x < dw; ++x) {
            const Hx& h = hx[size_t(x)];
            Pm m;
            if (bilX) {
                const Pm a = premul(row[h.a0]), b = premul(row[h.a1]);
                m.a = a.a * uint64_t(256 - h.f) + b.a * uint64_t(h.f);
                m.r = a.r * uint64_t(256 - h.f) + b.r * uint64_t(h.f);
                m.g = a.g * uint64_t(256 - h.f) + b.g * uint64_t(h.f);
                m.b = a.b * uint64_t(256 - h.f) + b.b * uint64_t(h.f);
            } else {
                for (int i = h.a0; i < h.a1; ++i) {
                    const Pm p = premul(row[i]);
                    m.a += p.a;
                    m.r += p.r;
                    m.g += p.g;
                    m.b += p.b;
                }
            }
            out[size_t(x)] = m;
        }
    };
    const bool bil = dh >= sh;
    std::vector<Pm> rowA(static_cast<size_t>(dw)), rowB(static_cast<size_t>(dw)), tmp(static_cast<size_t>(dw));
    int haveA = -1, haveB = -1;   // the source rows rowA / rowB hold (bilinear)
    for (int y = 0; y < dh; ++y) {
        long long y0, y1, f = 0;
        if (bil) {
            const long long pos = ((2LL * y + 1) * sh - dh) * 128 / dh;
            y0 = pos >= 0 ? pos / 256 : -((-pos + 255) / 256);
            f = pos - y0 * 256;
            y1 = y0 + 1;
            y0 = std::max<long long>(0, std::min<long long>(sh - 1, y0));
            y1 = std::max<long long>(0, std::min<long long>(sh - 1, y1));
            if (haveA != y0) {
                if (haveB == y0) {
                    rowA.swap(rowB);
                    haveA = haveB;
                    haveB = -1;
                } else {
                    hrow(int(y0), rowA);
                    haveA = int(y0);
                }
            }
            if (haveB != y1) {
                hrow(int(y1), rowB);
                haveB = int(y1);
            }
            for (int x = 0; x < dw; ++x) {
                const Pm& a = rowA[size_t(x)];
                const Pm& b = rowB[size_t(x)];
                Pm m;
                m.a = a.a * uint64_t(256 - f) + b.a * uint64_t(f);
                m.r = a.r * uint64_t(256 - f) + b.r * uint64_t(f);
                m.g = a.g * uint64_t(256 - f) + b.g * uint64_t(f);
                m.b = a.b * uint64_t(256 - f) + b.b * uint64_t(f);
                dst.px[size_t(y) * size_t(dw) + size_t(x)] = unpremul(m, hx[size_t(x)].div * 256);
            }
        } else {
            y0 = int64_t(y) * sh / dh;
            y1 = std::max<long long>(y0 + 1, (int64_t(y + 1) * sh + dh - 1) / dh);
            y1 = std::min<long long>(y1, sh);
            std::fill(rowA.begin(), rowA.end(), Pm());
            for (long long r = y0; r < y1; ++r) {
                hrow(int(r), tmp);
                for (int x = 0; x < dw; ++x) {
                    rowA[size_t(x)].a += tmp[size_t(x)].a;
                    rowA[size_t(x)].r += tmp[size_t(x)].r;
                    rowA[size_t(x)].g += tmp[size_t(x)].g;
                    rowA[size_t(x)].b += tmp[size_t(x)].b;
                }
            }
            const uint64_t rows = uint64_t(std::max<long long>(1, y1 - y0));
            for (int x = 0; x < dw; ++x) dst.px[size_t(y) * size_t(dw) + size_t(x)] = unpremul(rowA[size_t(x)], hx[size_t(x)].div * rows);
        }
    }
}

}  // namespace vj::rec
