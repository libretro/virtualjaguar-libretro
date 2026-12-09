// Live Matroska writer (#1261).  The output is meant for a pipe (ffmpeg's stdin): nothing is ever seeked back to,
// every master element that would need a final size is written with an unknown size, and each video frame opens its own
// Cluster so a reader can decode as the bytes arrive.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "record/record_types.h"

namespace vj::rec {

using ByteSink = std::function<bool(const void* data, size_t size)>;   // false = the reader went away

class MkvStream {
public:
    MkvStream(ByteSink sink, const Format& f);

    bool writeHeader();
    // pixels: XRGB8888, f.width x f.height, tight pitch.  The X byte is written as 0.
    bool writeVideo(int64_t ptsNs, const uint32_t* pixels);
    // stereo: interleaved signed 16-bit, `frames` sample frames; ptsSamples is in units of 1 / f.sampleRate.
    bool writeAudio(int64_t ptsSamples, const int16_t* stereo, size_t frames);

private:
    bool emit();                                  // sends buf_ to the sink; latches failure
    void beginCluster(int64_t tsUs);
    bool writeBlock(uint8_t track, int64_t tsUs, const uint8_t* data, size_t size);

    ByteSink sink_;
    Format fmt_;
    std::vector<uint8_t> buf_;
    bool headerDone_ = false;
    bool failed_ = false;
    bool clusterOpen_ = false;
    int64_t clusterTsUs_ = 0;
};

}  // namespace vj::rec
