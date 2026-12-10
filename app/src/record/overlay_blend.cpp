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
    // Horizontal pass into premultiplied rows (dw x sh), then the vertical pass.
    std::vector<Pm> mid(size_t(dw) * size_t(sh));
    std::vector<uint64_t> midDiv(size_t(dw), 1);
    for (int x = 0; x < dw; ++x) {
        if (dw >= sw) {   // bilinear, sample centres
            const long long pos = ((2LL * x + 1) * sw - dw) * 128 / dw;   // (x + 0.5) * sw / dw - 0.5, in 1/256
            long long x0 = pos >= 0 ? pos / 256 : -((-pos + 255) / 256);   // floor
            const long long f = pos - x0 * 256;
            long long x1 = x0 + 1;
            x0 = std::max<long long>(0, std::min<long long>(sw - 1, x0));
            x1 = std::max<long long>(0, std::min<long long>(sw - 1, x1));
            for (int y = 0; y < sh; ++y) {
                const Pm a = premul(src.px[size_t(y) * sw + size_t(x0)]), b = premul(src.px[size_t(y) * sw + size_t(x1)]);
                Pm m;
                m.a = a.a * (256 - f) + b.a * f;
                m.r = a.r * (256 - f) + b.r * f;
                m.g = a.g * (256 - f) + b.g * f;
                m.b = a.b * (256 - f) + b.b * f;
                mid[size_t(y) * dw + size_t(x)] = m;
            }
            midDiv[size_t(x)] = 256;
        } else {          // box average over the source columns this one covers
            const int a0 = int(int64_t(x) * sw / dw), a1 = std::max(a0 + 1, int((int64_t(x + 1) * sw + dw - 1) / dw));
            for (int y = 0; y < sh; ++y) {
                Pm m;
                for (int i = a0; i < std::min(a1, sw); ++i) {
                    const Pm p = premul(src.px[size_t(y) * sw + size_t(i)]);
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
        bool bil = dh >= sh;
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
            Pm m;
            uint64_t div;
            if (bil) {
                const Pm& a = mid[size_t(y0) * dw + size_t(x)];
                const Pm& b = mid[size_t(y1) * dw + size_t(x)];
                m.a = a.a * (256 - f) + b.a * f;
                m.r = a.r * (256 - f) + b.r * f;
                m.g = a.g * (256 - f) + b.g * f;
                m.b = a.b * (256 - f) + b.b * f;
                div = midDiv[size_t(x)] * 256;
            } else {
                for (long long r = y0; r < y1; ++r) {
                    const Pm& a = mid[size_t(r) * dw + size_t(x)];
                    m.a += a.a;
                    m.r += a.r;
                    m.g += a.g;
                    m.b += a.b;
                }
                div = midDiv[size_t(x)] * uint64_t(std::max<long long>(1, y1 - y0));
            }
            dst.px[size_t(y) * dw + size_t(x)] = unpremul(m, div);
        }
    }
}

}  // namespace vj::rec
