// Types shared by the recording pipeline (#1261).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace vj::rec {

enum class Source { Game, Shader };
enum class State { Idle, Recording, Paused };

struct Format {
    unsigned width = 0, height = 0;
    double fps = 0;
    unsigned sampleRate = 0;
    float displayAspect = 0;
    // The pictures already carry the whole-step upscale the encoder would apply (overlays are drawn at output size, #1272): the argument
    // builders then leave their own scale step out, and `width` x `height` are the pictures' real size.
    bool prescaled = false;
};

struct VideoPacket {
    uint64_t frame = 0;
    int64_t ptsNs = 0;
    const uint32_t* pixels = nullptr;   // XRGB8888, Format's size, tight pitch
};

struct AudioPacket {
    int64_t ptsSamples = 0;
    const int16_t* stereo = nullptr;
    size_t frames = 0;
};

struct CloseResult {
    bool ok = true;
    std::string error, detail;
};

struct Stats {
    uint64_t videoFrames = 0, droppedFrames = 0, skippedFrames = 0, audioFrames = 0;
    int64_t durationNs = 0;
};

}  // namespace vj::rec
