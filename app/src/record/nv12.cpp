#include "record/nv12.h"

#include <cstring>

namespace vj::rec {

// 16.16 fixed point.  Y = 16 + 219/255 * (0.2126 R + 0.7152 G + 0.0722 B); Cb and Cr are (B - Y') / 1.8556 and (R - Y') / 1.5748,
// scaled by 224/255 around 128.  Each chroma row sums to zero, so a grey is exactly 128.
void bt709Limited(uint32_t xrgb, uint8_t& y, uint8_t& cb, uint8_t& cr)
{
    const int r = int((xrgb >> 16) & 0xFF), g = int((xrgb >> 8) & 0xFF), b = int(xrgb & 0xFF);
    y = uint8_t(16 + ((11966 * r + 40254 * g + 4064 * b + 32768) >> 16));
    cb = uint8_t(128 + ((-6596 * r - 22188 * g + 28784 * b + 32768) >> 16));
    cr = uint8_t(128 + ((28784 * r - 26145 * g - 2639 * b + 32768) >> 16));
}

void xrgbToNv12(const uint32_t* px, unsigned w, unsigned h, unsigned scale, unsigned outW, unsigned outH, uint8_t* dst, size_t pitch,
                Nv12Scratch& s)
{
    if (scale == 0) scale = 1;
    const size_t n = size_t(w) * h;
    s.y.resize(n);
    s.cb.resize(n);
    s.cr.resize(n);
    for (size_t i = 0; i < n; ++i) bt709Limited(px[i], s.y[i], s.cb[i], s.cr[i]);
    s.col.resize(outW);
    for (unsigned x = 0; x < outW; ++x) s.col[x] = x / scale < w ? int(x / scale) : -1;
    s.row.resize(outW);

    // Y: every game row once, repeated `scale` times.
    unsigned oy = 0;
    for (unsigned sy = 0; sy < h && oy < outH; ++sy) {
        const uint8_t* src = s.y.data() + size_t(sy) * w;
        for (unsigned x = 0; x < outW; ++x) s.row[x] = s.col[x] >= 0 ? src[s.col[x]] : uint8_t(16);
        for (unsigned k = 0; k < scale && oy < outH; ++k, ++oy) std::memcpy(dst + size_t(oy) * pitch, s.row.data(), outW);
    }
    for (; oy < outH; ++oy) std::memset(dst + size_t(oy) * pitch, 16, outW);

    // Cb Cr: the mean of the 2 x 2 output pixels under each sample (the padding is grey-less black: 128).
    uint8_t* uv = dst + size_t(outH) * pitch;
    for (unsigned cy = 0; cy < outH / 2; ++cy) {
        uint8_t* out = uv + size_t(cy) * pitch;
        const unsigned y0 = (2 * cy) / scale, y1 = (2 * cy + 1) / scale;
        const uint8_t* cb0 = y0 < h ? s.cb.data() + size_t(y0) * w : nullptr;
        const uint8_t* cr0 = y0 < h ? s.cr.data() + size_t(y0) * w : nullptr;
        const uint8_t* cb1 = y1 < h ? s.cb.data() + size_t(y1) * w : nullptr;
        const uint8_t* cr1 = y1 < h ? s.cr.data() + size_t(y1) * w : nullptr;
        for (unsigned cx = 0; cx < outW / 2; ++cx) {
            const int x0 = s.col[2 * cx], x1 = s.col[2 * cx + 1];
            unsigned u = 2, v = 2;   // + 2: round to nearest
            u += (cb0 && x0 >= 0) ? cb0[x0] : 128u;
            u += (cb0 && x1 >= 0) ? cb0[x1] : 128u;
            u += (cb1 && x0 >= 0) ? cb1[x0] : 128u;
            u += (cb1 && x1 >= 0) ? cb1[x1] : 128u;
            v += (cr0 && x0 >= 0) ? cr0[x0] : 128u;
            v += (cr0 && x1 >= 0) ? cr0[x1] : 128u;
            v += (cr1 && x0 >= 0) ? cr1[x0] : 128u;
            v += (cr1 && x1 >= 0) ? cr1[x1] : 128u;
            out[2 * cx] = uint8_t(u >> 2);
            out[2 * cx + 1] = uint8_t(v >> 2);
        }
    }
}

}  // namespace vj::rec
