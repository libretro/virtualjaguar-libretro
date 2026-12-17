// StreamPacer (#1275): the wall clock between the Recorder's writer and the encoder of a live stream.
//
// A recording stamps emulated time and may take as long as it likes.  A stream cannot: viewers and the ingest see it in real time, so the
// stream is cut into slots of 1 / fps seconds on a clock the caller supplies (injected: the unit tests use a fake one), and every slot gets
// exactly one picture and exactly its share of audio, whatever the emulator did meanwhile:
//   - Audio is a FIFO (a jitter buffer) of what the emulator produced.  Playing starts once `prebufferSamples` are queued; each slot takes
//     its samples from the head.  When the FIFO runs dry (the game is paused, the emulator stalled) the slot is silence, the picture is
//     held, and playing resumes only after the buffer filled again (so one late frame is not a crackle each time).
//   - Fast-forward fills the FIFO faster than the slots drain it.  Past `highWaterSamples` the oldest audio is dropped down to the prebuffer,
//     and with it every picture that belonged to the dropped audio: the picture shown is always the newest one whose audio has been
//     played (or dropped), so sound and picture stay in step.  What the stream carries then is the emulator decimated to real time.
//   - The core's audio does not run at exactly the nominal rate per wall second (it follows the game's field rate, and a display-matched
//     run follows the display's), so a plain FIFO would run dry, or fill, every half minute.  The slots take their samples through a
//     small linear-interpolating resampler whose ratio follows the (filtered) buffer level, clamped to +-0.5 %: the output is always
//     exactly the nominal rate per wall second, the level stays near the prebuffer, and sources within about +-0.4 % of nominal never
//     underrun or drop.  Inside a dead band around the target the ratio is exactly 1 and the samples pass through bit for bit.
//   - Timestamps are stream time: the video of slot k is stamped k / fps, the audio by the samples sent so far (silence included), so both
//     are monotonic and gapless however long the game stood still.
// Not thread-safe: the backend serialises push*() and tick().
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace vj::rec {

using Picture = std::shared_ptr<const std::vector<uint32_t>>;

struct PacerConfig {
    double fps = 60;
    unsigned sampleRate = 48000;
    int64_t prebufferSamples = 0;    // 0 = 60 ms
    int64_t highWaterSamples = 0;    // 0 = 250 ms
    int64_t maxCatchupNs = 1000000000;   // slots later than this behind the clock are skipped, not emitted in a burst
    int64_t discontinuityNs = 4000000000;   // later than this behind the clock (the machine slept, the process was stopped): a discontinuity, see takeDiscontinuity()
    double maxRateAdjust = 0.005;        // the resampler's ratio stays within 1 +- this
    double rateTauSeconds = 3.0;         // how fast the ratio pulls the buffer level back to the target
    size_t maxPendingBytes = size_t(64) << 20;   // pictures waiting for their audio are also held to this many bytes (oldest dropped first; the newest always stays); 0 = no limit
    double deadBandMs = 3.0;             // level errors inside +-this leave the ratio at exactly 1
};

struct PacerStats {
    uint64_t slots = 0;             // slots emitted
    uint64_t heldSlots = 0;         // slots whose picture was the previous slot's again
    uint64_t silentSlots = 0;       // slots whose audio was (partly) silence
    uint64_t underruns = 0;         // times the jitter buffer ran dry while playing
    uint64_t pictureDrops = 0;      // pictures never shown (fast-forward, or the buffer's cap)
    uint64_t audioDropped = 0;      // sample frames dropped at the high-water mark
    uint64_t skippedSlots = 0;      // slots skipped because the clock had run too far ahead of tick()
    uint64_t discontinuities = 0;   // clock jumps of more than discontinuityNs
    double ratio = 1.0;             // the resampler's current ratio (input frames consumed per output frame)
};

class PacerSink {
public:
    virtual ~PacerSink() {}
    virtual void video(int64_t streamNs, const Picture& pic, bool held) = 0;
    // `stereo`: interleaved 16-bit; `ptsSamples`: the samples sent before this chunk (stream time = ptsSamples / sampleRate).
    virtual void audio(int64_t ptsSamples, std::vector<int16_t>&& stereo, bool silence) = 0;
};

class StreamPacer {
public:
    explicit StreamPacer(const PacerConfig& c);
    // The first picture starts the stream's clock.  `px`: `count` XRGB pixels (copied).
    void pushVideo(int64_t nowNs, const uint32_t* px, size_t count);
    void pushAudio(int64_t nowNs, const int16_t* stereo, size_t frames);
    // Emits every slot that is due at `nowNs`.
    void tick(int64_t nowNs, PacerSink& sink);

    bool started() const { return started_; }
    // How long nothing was pushed (a paused game, a stalled emulator), as of nowNs; 0 before the first push.
    int64_t idleNs(int64_t nowNs) const { return started_ ? nowNs - lastInputNs_ : 0; }
    // True once after tick() found the clock more than discontinuityNs ahead of the slots (the machine slept): nothing was emitted for the
    // gap (no minutes of silence), the buffered audio was dropped and the clock restarted from the present.  The caller reconnects.
    bool takeDiscontinuity()
    {
        const bool d = discontinuity_;
        discontinuity_ = false;
        return d;
    }
    // Audio frames played (consumed) so far, and queued now.
    int64_t playedFrames() const { return readPos_; }
    int64_t queuedFrames() const { return writePos_ - readPos_; }
    // The stream time of the next slot to be emitted.
    int64_t streamNs() const { return slotNs(nextSlot_); }
    const PacerStats& stats() const { return st_; }
    const PacerConfig& config() const { return cfg_; }

private:
    struct Pending {
        Picture pic;
        int64_t audioEnd;   // the audio position (sample frames pushed) when the picture arrived
    };
    int64_t slotNs(int64_t k) const;
    int64_t audioTarget(int64_t k) const;
    void emitSlot(int64_t k, PacerSink& sink);

    PacerConfig cfg_;
    bool started_ = false;
    int64_t t0_ = 0, lastInputNs_ = 0;
    int64_t nextSlot_ = 0;
    int64_t audioOut_ = 0;           // sample frames sent, silence included
    double phase_ = 0;               // the resampler's fractional position past the head frame
    double levelAvg_ = 0;            // the queued frames, low-pass filtered once per slot
    bool discontinuity_ = false;
    std::vector<int16_t> fifo_;      // stereo; [head_, size) is queued
    size_t head_ = 0;
    int64_t readPos_ = 0, writePos_ = 0;   // audio positions of the head and the tail, in sample frames
    bool playing_ = false;
    std::deque<Pending> pending_;
    size_t pendingBytes_ = 0;
    void popPending();
    Picture held_;
    PacerStats st_;
};

}  // namespace vj::rec
