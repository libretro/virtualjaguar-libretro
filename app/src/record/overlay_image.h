// Overlay images (#1272): PNG, JPEG, GIF (animated too) and SVG files, decoded with stb_image and NanoSVG, with every size bounded.
//
// What is bounded, before anything is allocated for it: the file (16 MiB; SVG 2 MiB), each side (8192) and the pixels of a frame (16 M), a
// GIF's frame count (500: counted by walking the file's own block structure, not by decoding) and its decoded size (128 MiB all frames
// together).  A file that breaks a limit, or does not decode, is refused with a plain message; nothing here throws, and the only file
// it opens is the path it is given.  stb_image is built with PNG, JPEG and GIF only and no file access; NanoSVG reads no other files.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "record/overlay_blend.h"

namespace vj::rec {

constexpr size_t kImageMaxFileBytes = 16u << 20;
constexpr size_t kSvgMaxFileBytes = 2u << 20;
constexpr int kImageMaxSide = 8192;
constexpr uint64_t kImageMaxFramePixels = 16ull << 20;
constexpr int kGifMaxFrames = 500;
constexpr uint64_t kImageMaxDecodedBytes = 128ull << 20;

struct ImageAsset {
    int w = 0, h = 0;                  // natural size: the first frame's, or the SVG's
    std::vector<Bitmap> frames;        // raster images; an SVG has none
    std::vector<int> delayMs;          // per frame, at least 10; one entry per frame
    int64_t totalMs = 0;
    int plays = 0;                     // an animated GIF: how many times it plays (0 = for ever); a GIF without a loop extension plays once, as browsers do
    std::shared_ptr<void> svg;         // the parsed SVG (NanoSVG), drawn at whatever size is asked
    bool isSvg() const { return svg != nullptr; }
    bool animated() const { return frames.size() > 1; }
};

// Decodes `data` (the format is found from the bytes, not the name).  false + err on any failure.
bool decodeImage(const unsigned char* data, size_t size, ImageAsset& out, std::string& err);
bool loadImageFile(const std::string& path, ImageAsset& out, std::string& err);

// A GIF's logical screen size and frame count, read from its block structure without decoding any pixels.  false when the bytes are not a
// well-formed GIF stream (a truncated one included).
// `loops` (optional): the NETSCAPE2.0 loop count (0 = for ever), or -1 when the file has none.
bool scanGif(const unsigned char* data, size_t size, int& w, int& h, int& frames, int* loops = nullptr);

// The frame shown `ptsNs` into the recording: the animation loops over the sum of the frame delays (a delay of 0 to 10 ms counts as 100 ms,
// as browsers do) for as many plays as the GIF asks (ImageAsset::plays), then stays on its last frame.  The recording's own timeline, never the wall clock, so two recordings of the same input match.
size_t frameIndexAt(const ImageAsset& a, int64_t ptsNs);

// An SVG drawn into a dw x dh bitmap (straight alpha), scaled to fit; false if it cannot.
bool rasterizeSvg(const ImageAsset& a, int dw, int dh, Bitmap& out);

}  // namespace vj::rec
