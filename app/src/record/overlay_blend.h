// Overlay pixels (#1272): bitmaps, the exact integer alpha blend, the whole-step upscale, and the resize used for images.
//
// ALPHA.  Bitmaps hold STRAIGHT (not premultiplied) alpha, 0xAARRGGBB.  Every blend is integer arithmetic:
//     div255(v) = (v + 127) / 255                       (v in 0..65025: the nearest integer to v / 255)
//     A         = div255(srcAlpha * opacity)            opacity is 0..255 (the item's percent, rounded)
//     result    = div255(src * A + dst * (255 - A))     per colour channel; A = 0 leaves dst alone, A = 255 is src
// so the result is the same on every host.  The frame's high byte (the X of XRGB) is never written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vj::rec {

struct Bitmap {
    int w = 0, h = 0;
    std::vector<uint32_t> px;   // 0xAARRGGBB straight alpha, w * h
    bool empty() const { return w <= 0 || h <= 0; }
    void reset(int nw, int nh, uint32_t fill = 0);
};

inline uint32_t div255(uint32_t v) { return (v + 127u) / 255u; }

// `over` laid on `under`, both straight alpha: the straight-alpha result of source-over.  Exact integer rounding as above; where both
// alphas are 0 the result is 0.
uint32_t overStraight(uint32_t under, uint32_t over);

// One pixel of a frame: the straight-alpha `src`, scaled by `opacity255`, over the XRGB `dst` (its high byte is kept).
uint32_t blendOntoFrame(uint32_t dst, uint32_t src, unsigned opacity255);

// `src` laid on a frame at (x, y), clipped to the frame; opacity 0..255.  A source wholly outside draws nothing.
void blitOntoFrame(uint32_t* frame, int fw, int fh, const Bitmap& src, int x, int y, unsigned opacity255);

// out(x, y) = in(x / k, y / k): every source pixel becomes a k x k block (the same picture ffmpeg's scale=iw*k:ih*k:flags=neighbor makes).
void upscaleReplicate(const uint32_t* src, unsigned sw, unsigned sh, uint32_t* dst, unsigned k);

// A picture resized to dw x dh: bilinear when it grows, a box average when it shrinks (each axis on its own), on premultiplied values,
// so a transparent edge does not bleed its colour.  Integer arithmetic.
void resizeBitmap(const Bitmap& src, int dw, int dh, Bitmap& dst);

}  // namespace vj::rec
