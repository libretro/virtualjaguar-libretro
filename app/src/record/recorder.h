// Recorder (#1261): stamps the core's frames and audio with emulated time and hands them to one writer thread that
// owns the encoder backend.  The core's thread never waits for the encoder: a full video queue drops the frame (and
// counts it), a full audio queue ends the session as a failure.  StartParams::blockWhenFull (headless) waits instead.
//
// Time is the emulated timeline.  Frame n (1-based) is stamped llround((n - 1) * 1e9 / fps) ns; audio is stamped by its
// running sample count.  Audio belongs to the frame that ends it: onAudio() calls are held back until the next
// onFrameEnd(), which keeps them if it records that frame and discards them if it does not (paused, or a frame with no
// pixels).  That keeps audio and video the same length across pauses.
//
// Threads: the core's thread calls onAudio/onFrameEnd; the writer thread (started by start) calls the backend; any
// thread may call requestPause, stop, stats, state, takeFailure; pushShaderFrame comes from the UI thread.
// start/stop are serialized with each other, and start must not overlap onAudio/onFrameEnd/pushShaderFrame.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame.h"
#include "record/overlay_hook.h"
#include "record/record_backend.h"
#include "record/record_types.h"

namespace vj::rec {

struct StartParams {
    Source source = Source::Game;
    double fps = 0;
    unsigned sampleRate = 0;
    float displayAspect = 0;
    unsigned shaderWidth = 0, shaderHeight = 0;   // Source::Shader: the fixed recording size
    bool blockWhenFull = false;                   // headless: wait for the writer instead of dropping
    // Overlays (#1272).  Drawn by the writer thread onto each picture before the backend sees it.  Source::Game: the picture is first scaled
    // up by overlay->scaleFor() (nearest neighbour, whole steps; at most kOverlayMaxOutputSide / kOverlayMaxOutputPixels) and the backend's
    // Format says so (Format::prescaled); Source::Shader: drawn as it is, the encoder's own scale still applies.  null = no overlays, and then
    // nothing here runs.
    std::shared_ptr<FrameOverlay> overlay;
    std::string path;
};

class Recorder {
public:
    // stopTimeout: how long stop() lets the writer drain and close before it aborts the backend.  It is also how long a
    // blockWhenFull producer waits for the writer to free a video slot or audio space before it calls the encoder stuck.
    explicit Recorder(std::chrono::milliseconds stopTimeout = std::chrono::seconds(10));
    ~Recorder();   // stops a session that is still running
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // Starts the writer thread.  `p` is only stored: it must stay alive until the session ends.  The backend's open()
    // runs on the writer thread when the first frame arrives (Source::Game: its size is the format's size).
    bool start(std::unique_ptr<RecordBackend> b, const Preset& p, const StartParams& sp, std::string& err);
    void requestPause(bool paused);   // any thread; takes effect at the next onFrameEnd
    // Flips the REQUESTED pause (not the applied one that state() reports, which lags until the next onFrameEnd), so a second press
    // before the core thread applied the first undoes it.  Any thread.  Returns the new request.
    bool togglePause();
    bool pauseRequested() const { return pauseReq_.load(std::memory_order_relaxed); }
    // Any thread except the writer: drains the queues, closes the backend, joins.  Waits at most the stop timeout for
    // that, then calls backend->abort() and keeps waiting.  Returns the session's result, and
    // the same result again if called twice.  A session that already failed returns the failure.
    CloseResult stop();
    bool active() const { return active_.load(std::memory_order_relaxed); }   // one relaxed atomic load
    State state() const;
    Stats stats() const;
    // A backend failure ended the session: true once, with the result.  active() is false by then.  A stalled encoder
    // (the audio queue overflowed) is published at once, error "The encoder stopped responding", and the backend is
    // aborted; its detail may be empty.  A writer-detected failure is published when the backend is closed.  stop() still has to be called to reset for the next start().
    bool takeFailure(CloseResult& out);
    // True once an overlay failed while drawing (out of memory) and was dropped: the recording goes on without it.
    bool overlayDropped() const { return overlayDropped_.load(std::memory_order_relaxed); }
    bool sizeChanged() const { return sizeChanged_.load(std::memory_order_relaxed); }   // a frame of another size was scaled
    // True while a Source::Game session records: the core must then render every frame it runs, not only the last one of a
    // fast-forward step (the frames it skips hand back the previous picture).  One atomic load.
    bool wantsEveryPicture() const { return active_.load(std::memory_order_acquire) && sp_.source == Source::Game; }

    // The thread that runs the core.  The first frame with a non-zero size fixes the format.
    void onAudio(const int16_t* stereo, size_t frames);
    // Returns the recording frame number, 0 = not recorded (paused, dropped, no pixels, or not recording).
    // Source::Shader: assigns numbers and honours pause but queues no pixels; they come from pushShaderFrame.
    // `repeat`: send the previous frame's pixels again under the new number (f is not read).
    uint64_t onFrameEnd(const vj::Frame& f, bool repeat);

    // UI thread, Source::Shader only: the pixels of frame `recFrame` (as returned by onFrameEnd), pushed in increasing
    // order.  Frame numbers never pushed are a gap in the timeline (the last one is held to the end of the recorded audio).
    // 0 and numbers not yet assigned are ignored.  `pixels` is read once, into the queue; then `stillValid(ctx)` is called
    // (only if the pixels were read) and the frame is kept only if it returns true: a GL buffer that was unmapped with its
    // contents lost is dropped here.  Returns whether the frame was queued.
    bool pushShaderFrame(uint64_t recFrame, const uint32_t* pixels, unsigned w, unsigned h, bool (*stillValid)(void*) = nullptr,
                         void* ctx = nullptr);
    void noteSkipped(uint64_t count) { skipped_.fetch_add(count, std::memory_order_relaxed); }

private:
    static constexpr int kVideoSlots = 32;

    struct Slot {
        std::vector<uint32_t> px;   // capacity is kept between uses, so steady state never allocates
        unsigned w = 0, h = 0;
        uint64_t frame = 0;
        bool repeat = false;        // no pixels: the writer re-sends its last frame
        uint64_t audioEnd = ~uint64_t(0);   // the audio position committed with this frame: the writer writes no more before it
    };

    void writerMain();
    bool enqueueVideo(uint64_t n, const uint32_t* px, unsigned w, unsigned h, bool repeat, uint64_t audioEnd,
                      bool (*stillValid)(void*) = nullptr, void* ctx = nullptr);
    uint64_t commitAudio(uint64_t frame);   // the audio position now committed
    void failLocked(const char* why);   // m_ held
    void failStalledLocked();           // m_ held: publish the failure now; the caller then calls abortBackend() unlocked
    void abortBackend();                // once per session, from any thread, m_ not held
    void joinWriter();                  // life_ held: wait stopTimeout for the writer, abort, join

    // --- set by start(), read-only while the writer runs --------------------------------------------------------------
    std::unique_ptr<RecordBackend> backend_;   // the writer thread only, once started
    const Preset* preset_ = nullptr;
    StartParams sp_;
    size_t ringFrames_ = 0;                    // audio queue capacity: one second

    std::mutex life_;                          // serializes start() and stop()
    std::thread writer_;                       // guarded by life_
    std::chrono::milliseconds stopTimeout_;

    std::mutex abortMu_;                       // guards the two below; the writer clears liveBackend_ before backend_ dies
    RecordBackend* liveBackend_ = nullptr;     // set while open() may be running until the writer is done
    bool aborted_ = false;

    std::atomic<bool> active_{false};          // set by start; cleared by stop() or, after a failure, by the writer
    std::atomic<bool> pauseReq_{false};        // requestPause
    std::atomic<bool> paused_{false};          // the applied pause: written by onFrameEnd only
    std::atomic<bool> sizeChanged_{false};     // writer
    std::atomic<bool> overlayDropped_{false};  // writer
    std::atomic<uint64_t> frames_{0};          // frame numbers handed out (core thread); published after the frame's audio is committed
    // The audio position committed with frame n, at [n % kAudioEnds]: the core thread writes it before publishing n in frames_, the
    // UI thread reads it for a shader frame it pushes later.  A frame older than kAudioEnds has no entry: it gets no limit.
    static constexpr uint64_t kAudioEnds = 64;
    std::array<std::atomic<uint64_t>, kAudioEnds> audioEnd_{};
    std::atomic<uint64_t> videoWritten_{0}, audioWritten_{0}, dropped_{0}, skipped_{0};

    // core thread only
    bool havePixels_ = false;                  // a non-repeat frame was queued, so `repeat` has something to repeat
    uint64_t wrTentative_ = 0;                 // audio position after the audio of the frame in progress

    // --- guarded by m_ ------------------------------------------------------------------------------------------------
    mutable std::mutex m_;
    std::condition_variable wcv_;              // wakes the writer: video or audio queued, stop, failure
    std::condition_variable doneCv_;           // the writer finished
    bool writerDone_ = false;
    std::condition_variable pcv_;              // wakes a blocked producer: a slot or audio space freed, stop, failure
    std::array<Slot, kVideoSlots> slots_;      // a slot is owned by exactly one of: the free stack, the ready ring, a producer, the writer
    std::array<int, kVideoSlots> freeStack_{};
    int freeCount_ = 0;
    std::array<int, kVideoSlots> ready_{};     // FIFO ring of slot indices
    int readyHead_ = 0, readyCount_ = 0;
    std::vector<int16_t> ring_;                // stereo frames; positions below only ever grow, index = position % ringFrames_
    uint64_t rd_ = 0;                          // the writer has consumed up to here
    uint64_t wrCommitted_ = 0;                 // audio the writer may read: [rd_, wrCommitted_)
    uint64_t committedFrame_ = 0;              // the newest frame whose audio is in wrCommitted_
    bool opened_ = false;                      // backend open() succeeded
    bool stopping_ = false;
    bool failed_ = false;
    bool failureReady_ = false, failureTaken_ = false;
    CloseResult failure_, result_;
};

}  // namespace vj::rec
