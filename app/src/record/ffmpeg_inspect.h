// What an existing video file holds, learned from the user's ffmpeg, and ffmpeg's progress report (#1273).  The parsers are
// pure; inspectInput() runs `ffmpeg -i FILE` (no ffprobe is needed: it need not sit next to ffmpeg, or exist).
#pragma once

#include <atomic>
#include <string>
#include <vector>

namespace vj::rec {

struct InputInfo {
    unsigned width = 0, height = 0;   // the first video stream, as ffmpeg delivers it: a 90 or 270 degree display matrix is already applied (swapped)
    double fps = 0;                   // its frame rate (ffmpeg prints two decimals); 0 = not stated
    double displayAspect = 0;         // DAR when the stream states one (inverted with a quarter turn), else 0 (the picture's own proportions)
    bool rotated = false;             // the file asks for a quarter turn (width, height and displayAspect above are for the turned picture)
    double durationSec = 0;           // the container's; 0 = unknown (the progress bar then has no end)
    bool hasAudio = false;            // at least one audio stream
    std::string videoCodec;           // "ffv1", "h264" ... for the job's description
    std::string audioCodec;           // the first audio stream's codec name ("flac", "aac", "pcm_s16le" ...); "" = no audio
};

// `ffmpegStderr` is what `ffmpeg -hide_banner -i FILE` prints (it then complains that no output was given; that is expected).
// False + `err` (one plain sentence) when the file cannot be read or has no picture.
bool parseInputInfo(const std::string& ffmpegStderr, InputInfo& out, std::string& err);

// Runs ffmpeg on `file` and parses what it says.  Blocks (up to 20 s); `cancel` (may be null) ends it early.
bool inspectInput(const std::string& ffmpegPath, const std::string& file, const std::atomic<bool>* cancel, InputInfo& out, std::string& err);

// What the container says about the picture packets of a file (#1274): their count and the first and last presentation time, from
// `ffmpeg -i FILE -map 0:V:0 -c copy -f framecrc -` (a stream copy: no decoding, so a long file takes a moment).  This is where an
// exact frame rate comes from: the "fps" printed above has two decimals, which is off by a frame every few minutes.
struct FrameTiming {
    unsigned long long packets = 0;        // picture packets (= pictures for the files this app makes and the usual ones)
    long long tbNum = 0, tbDen = 0;        // the stream's time base, seconds = ticks * tbNum / tbDen
    long long firstPts = 0, lastPts = 0;   // the smallest and the largest presentation time, in ticks
    // The pictures sit on one even grid: every presentation time within a tick (the container's rounding) of where an even step from the
    // first to the last puts it.  A recording with gaps, a paused or a dropped picture is not (variable frame rate).
    bool evenlySpaced = true;   // (a time base as coarse as the frame period, one tick a picture, asks for every step to be the same)
    bool ok() const { return packets > 0 && tbNum > 0 && tbDen > 0; }
};
// How much of that listing is read (#1288): a file with more packets, or a listing longer than this, is refused, not held in memory.
struct FrameTimingLimits {
    unsigned long long maxBytes = 512ull << 20;     // of listing (a packet line is about 60 bytes)
    unsigned long long maxPackets = 4000000ull;     // packet lines, with a time or without (one 8-byte time each is kept while the spacing is checked): 18 hours at 60 pictures a second
};
// The listing, taken in pieces of any size as ffmpeg prints it (a line may be split between two): nothing of the text is kept but the
// line being read, and of the packets one time each.
class FrameTimingParser {
public:
    enum class Limit { None, Bytes, Packets };
    explicit FrameTimingParser(const FrameTimingLimits& limits = FrameTimingLimits());
    // False once a limit is passed (then nothing more is taken: stop the process).
    bool feed(const char* data, size_t size);
    Limit limit() const { return limit_; }
    unsigned long long packets() const { return t_.packets; }   // those with a time
    // One plain sentence for the limit that was passed ("" when none was).
    std::string limitText() const;
    // The listing is over.  False when it held no packet lines or no time base, or a limit was passed.
    bool finish(FrameTiming& out);

private:
    void line();
    FrameTimingLimits lim_;
    Limit limit_ = Limit::None;
    FrameTiming t_;
    std::vector<long long> all_;
    std::string line_;
    bool lineTooLong_ = false;
    unsigned long long bytes_ = 0, rows_ = 0;
    int ptsCol_ = 2;   // "stream, dts, pts, duration, size, hash": the column order of every framecrc so far (a newer ffmpeg prints no header line for it)
    bool any_ = false;
};
// `framecrcText` is what the command above prints on stdout.  False when it holds no packet lines or no time base.
bool parseFrameTiming(const std::string& framecrcText, FrameTiming& out);
// Runs the command above, reading its listing as it comes.  Blocks (up to 120 s); `cancel` (may be null) ends it early.  False + `err`
// on failure, among them a file past `limits` (ffmpeg is stopped at once and the message says the file is too long).
bool inspectFrameTiming(const std::string& ffmpegPath, const std::string& file, const std::atomic<bool>* cancel, FrameTiming& out, std::string& err,
                        const FrameTimingLimits& limits = FrameTimingLimits());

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
