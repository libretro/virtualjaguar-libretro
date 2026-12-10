// Shaders on an existing recording (#1274), the parts that are plain arithmetic and text: the size of the shaded picture, the frame
// rate as an exact fraction and the time of each frame on it, and whether the original's audio can be copied into the new file.  No GL,
// no process; tests/record_export_shader_test.cpp.
#pragma once

#include <initializer_list>
#include <string>

#include "record/ffmpeg_inspect.h"

namespace vj::rec {

// How big the shaded picture is.
struct ShaderOutputSize {
    enum class Kind { Multiple, Lines };
    Kind kind = Kind::Multiple;
    unsigned value = 4;   // Multiple: a whole multiple of the input's size (1..8); Lines: the picture's height in lines
};
constexpr unsigned kShaderMaxMultiple = 8;
// The tallest picture an export makes: the live shader recording's cap (ShaderCapture::kMaxLines).
constexpr unsigned kShaderExportMaxLines = 1440;

// The shaded picture's size for an input of inW x inH whose display aspect is `displayAspect` (0 = the picture's own proportions).
//   Multiple: inW*k x inH*k.  Lines: `value` high, as wide as the display aspect says.
// Both are rounded down to even (a 4:2:0 encoder needs it), at least 16, and a result taller than kShaderExportMaxLines is scaled down to
// that height keeping its shape (as ShaderCapture::fitSize does for the live recording).  False + `err` for an input with no size or a
// size choice that is out of range.
bool shaderOutputSize(unsigned inW, unsigned inH, double displayAspect, const ShaderOutputSize& size, unsigned& w, unsigned& h, std::string& err);
// "4x", "1080 lines": what the window and the job table call it.
std::string shaderOutputSizeText(const ShaderOutputSize& size);

// What a shaded export may hold in pictures at once (#1288).  Counted from what the job and the GL side keep (export_shader_gl.cpp checks
// these against the constants they come from):
//   input-sized:  the lane's buffers of that size (its two queues, the one the worker reads into, the one it writes out and the one in the
//                 pump's hands: kInDepth + kOutDepth + 3 = 9, the pool holding no more) and the texture the picture is uploaded to: 10
//   output-sized: as many lane buffers again (a buffer is reused only where it is large enough), the read-back ring's kRingSize = 3 buffers
//                 on the graphics card, the chain's output texture and one to spare: 14
// What the shader preset itself allocates (its passes' own textures, its frame history) is NOT counted: it depends on the preset.
constexpr unsigned long long kShaderExportMemoryBudget = 1ull << 30;   // bytes
constexpr unsigned kShaderExportLaneBuffers = 9, kShaderExportRing = 3;
constexpr unsigned kShaderExportInputsHeld = kShaderExportLaneBuffers + 1;
constexpr unsigned kShaderExportOutputsHeld = kShaderExportLaneBuffers + kShaderExportRing + 2;
// Whether pictures of inW x inH shaded to outW x outH fit: within the memory budget, and no side longer than `maxTexture` (the graphics
// driver's GL_MAX_TEXTURE_SIZE; 0 = not known, then only the memory is checked).  False + `err` (one plain sentence).
bool shaderFrameBudget(unsigned inW, unsigned inH, unsigned outW, unsigned outH, unsigned maxTexture, std::string& err,
                       unsigned long long memoryBudget = kShaderExportMemoryBudget);

// A frame rate as a fraction (ffmpeg takes "60000/1001").  Exact where the input's rate is one of the usual ones.
struct FrameRate {
    long long num = 0, den = 1;
    bool valid() const { return num > 0 && den > 0; }
    double value() const { return valid() ? double(num) / double(den) : 0.0; }
    std::string text() const { return std::to_string(num) + "/" + std::to_string(den); }
};
inline bool operator==(const FrameRate& a, const FrameRate& b) { return a.num == b.num && a.den == b.den; }

// The rate for a file about which only the printed "59.94 fps" is known (two decimals): the whole-number and NTSC (n*1000/1001) rates and
// the Jaguar's own field rates (60.05445, 50.08013) when the printed value could be one of them, else the printed value to the hundredth.
FrameRate frameRateFromFps(double printedFps);
// The rate from the packets themselves: `timing.packets` pictures from firstPts to lastPts, one every 1/rate.  Exact to the container's
// time stamps (a millisecond over the whole file, not per frame): of the usual rates the one that explains the span (and is nearest the
// printed rate, 0 = unknown) is taken, else the span's own fraction.  Falls back to frameRateFromFps for a file with fewer than two packets.
FrameRate frameRateFromTiming(const FrameTiming& timing, double printedFps);

// When picture n (0 = the first) is shown: n / rate, in nanoseconds, rounded down.  No overflow for any file a person makes.
long long frameTimeNs(unsigned long long n, const FrameRate& rate);
// How many pictures last `seconds` at `rate` (rounded to nearest): the progress bar's end when the packet count is not known.
unsigned long long framesForDuration(double seconds, const FrameRate& rate);

// Whether the container `container` ("mp4", "mov", "mkv", "webm", "images") holds an audio stream of `codec` (ffmpeg's name) as it is, so the
// original's audio is copied, not decoded and encoded again.  Conservative: a combination that plays badly in common players (FLAC or PCM
// in MP4) is not "holds".  An empty codec holds nothing.
inline bool containerHoldsAudio(const std::string& container, const std::string& codec)
{
    if (codec.empty()) return false;
    auto in = [&](std::initializer_list<const char*> l) {
        for (const char* c : l)
            if (codec == c) return true;
        return false;
    };
    if (container == "mp4" || container == "mov") return in({"aac", "mp3", "ac3", "eac3", "alac"});
    if (container == "webm") return in({"opus", "vorbis"});
    if (container == "mkv") return true;                  // Matroska holds what ffmpeg hands it
    if (container == "images") return codec == "flac";    // audio.flac beside the pictures
    return false;
}

}  // namespace vj::rec
