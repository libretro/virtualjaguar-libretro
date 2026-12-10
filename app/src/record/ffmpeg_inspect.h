// What an existing video file holds, learned from the user's ffmpeg, and ffmpeg's progress report (#1273).  The parsers are
// pure; inspectInput() runs `ffmpeg -i FILE` (no ffprobe is needed: it need not sit next to ffmpeg, or exist).
#pragma once

#include <atomic>
#include <string>

namespace vj::rec {

struct InputInfo {
    unsigned width = 0, height = 0;   // the first video stream, as ffmpeg delivers it: a 90 or 270 degree display matrix is already applied (swapped)
    double fps = 0;                   // its frame rate (ffmpeg prints two decimals); 0 = not stated
    double displayAspect = 0;         // DAR when the stream states one (inverted with a quarter turn), else 0 (the picture's own proportions)
    bool rotated = false;             // the file asks for a quarter turn (width, height and displayAspect above are for the turned picture)
    double durationSec = 0;           // the container's; 0 = unknown (the progress bar then has no end)
    bool hasAudio = false;            // at least one audio stream
    std::string videoCodec;           // "ffv1", "h264" ... for the job's description
};

// `ffmpegStderr` is what `ffmpeg -hide_banner -i FILE` prints (it then complains that no output was given; that is expected).
// False + `err` (one plain sentence) when the file cannot be read or has no picture.
bool parseInputInfo(const std::string& ffmpegStderr, InputInfo& out, std::string& err);

// Runs ffmpeg on `file` and parses what it says.  Blocks (up to 20 s); `cancel` (may be null) ends it early.
bool inspectInput(const std::string& ffmpegPath, const std::string& file, const std::atomic<bool>* cancel, InputInfo& out, std::string& err);

// `-progress pipe:1` writes blocks of "key=value" lines, the block ending with "progress=continue" or "progress=end".  Feed it
// the stdout bytes as they arrive, in pieces of any size (a line may be split between two).
class ProgressParser {
public:
    void feed(const char* data, size_t size);
    void feed(const std::string& s) { feed(s.data(), s.size()); }
    long long outTimeUs() const { return outTimeUs_; }   // how much output has been written, in microseconds of its timeline; -1 = none yet
    bool ended() const { return ended_; }                // "progress=end" was seen
    // outTimeUs() over the input's duration, 0..1; -1 when either is unknown.  Never 1 before ended(): a finishing encoder is not done.
    double fraction(double durationSec) const;
private:
    std::string line_;
    long long outTimeUs_ = -1;
    bool ended_ = false;
};

}  // namespace vj::rec
