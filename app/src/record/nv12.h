// XRGB pictures to NV12 for an OS encoder that takes YCbCr (#1271: the Windows Media Foundation backend).  Pure: no OS API, so it
// builds and is tested on every platform.
//
// The conversion is BT.709, limited range (Y 16..235, Cb/Cr 16..240), which is what the ffmpeg backend writes and what the stream is
// tagged as.  The whole-step upscale (nearest neighbour) and the padding of odd sides to even (black, right and bottom) happen in the
// same pass, so the encoder gets the recorded size and no converter of the OS stands between the game's pixels and the encoder.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vj::rec {

// One pixel.  x8r8g8b8; the X byte is ignored.
void bt709Limited(uint32_t xrgb, uint8_t& y, uint8_t& cb, uint8_t& cr);

struct Nv12Scratch {   // kept between pictures so a recording allocates once
    std::vector<uint8_t> y, cb, cr;   // one value per game pixel
    std::vector<int> col;             // output column -> game column, -1 in the padding
    std::vector<uint8_t> row;         // one output row
};

// `px`: w x h, tight pitch.  `dst`: outH rows of Y, then outH / 2 rows of interleaved Cb Cr, every row `pitch` bytes apart (pitch >=
// outW).  outW and outH are even, outW >= w * scale and outH >= h * scale; what the scaled picture does not cover is black.  A chroma
// sample is the mean of the four output pixels it covers.
void xrgbToNv12(const uint32_t* px, unsigned w, unsigned h, unsigned scale, unsigned outW, unsigned outH, uint8_t* dst, size_t pitch,
                Nv12Scratch& s);

}  // namespace vj::rec
