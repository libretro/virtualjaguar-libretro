#include "record/recorder.h"

#include "record/overlay_blend.h"
#include "record/overlay_types.h"

#include <algorithm>
#include <new>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace vj::rec {
namespace {

// Nearest neighbour: output (x, y) takes input (x * sw / dw, y * sh / dh), so 8 -> 4 keeps columns 0, 2, 4, 6.
void scaleNearest(const uint32_t* src, unsigned sw, unsigned sh, uint32_t* dst, unsigned dw, unsigned dh)
{
    for (unsigned y = 0; y < dh; ++y) {
        const uint32_t* row = src + size_t(uint64_t(y) * sh / dh) * sw;
        for (unsigned x = 0; x < dw; ++x)
            dst[size_t(y) * dw + x] = row[uint64_t(x) * sw / dw];
    }
}

}  // namespace

Recorder::Recorder(std::chrono::milliseconds stopTimeout) : stopTimeout_(stopTimeout) {}

Recorder::~Recorder() { stop(); }

bool Recorder::start(std::unique_ptr<RecordBackend> b, const Preset& p, const StartParams& sp, std::string& err)
{
    std::lock_guard<std::mutex> life(life_);
    if (active_.load(std::memory_order_acquire)) {
        err = "already recording";
        return false;
    }
    if (writer_.joinable())   // the previous session failed and nobody called stop() yet
        joinWriter();
    if (!b) {
        err = "no recording backend";
        return false;
    }
    if (!(sp.fps > 0) || sp.sampleRate == 0) {
        err = "recording needs a frame rate and a sample rate";
        return false;
    }
    if (sp.source == Source::Shader && (sp.shaderWidth == 0 || sp.shaderHeight == 0)) {
        err = "a shader recording needs its size";
        return false;
    }

    // No thread touches any of this: the previous writer is joined and the caller keeps the core quiet (see recorder.h).
    backend_ = std::move(b);
    preset_ = &p;
    sp_ = sp;
    ringFrames_ = sp.sampleRate;
    {
        std::lock_guard<std::mutex> lk(m_);
        ring_.assign(ringFrames_ * 2, 0);
        for (int i = 0; i < kVideoSlots; ++i) {
            slots_[size_t(i)].frame = 0;
            freeStack_[size_t(i)] = i;
        }
        freeCount_ = kVideoSlots;
        readyHead_ = readyCount_ = 0;
        rd_ = wrCommitted_ = committedFrame_ = 0;
        opened_ = stopping_ = failed_ = failureReady_ = failureTaken_ = writerDone_ = false;
        failure_ = CloseResult();
        result_ = CloseResult();
    }
    {
        std::lock_guard<std::mutex> lk(abortMu_);
        liveBackend_ = nullptr;
        aborted_ = false;
    }
    for (std::atomic<uint64_t>& e : audioEnd_) e.store(0, std::memory_order_relaxed);
    wrTentative_ = 0;
    havePixels_ = false;
    pauseReq_.store(false, std::memory_order_relaxed);
    paused_.store(false, std::memory_order_relaxed);
    sizeChanged_.store(false, std::memory_order_relaxed);
    overlayDropped_.store(false, std::memory_order_relaxed);
    frames_.store(0, std::memory_order_relaxed);
    videoWritten_.store(0, std::memory_order_relaxed);
    audioWritten_.store(0, std::memory_order_relaxed);
    dropped_.store(0, std::memory_order_relaxed);
    skipped_.store(0, std::memory_order_relaxed);

    active_.store(true, std::memory_order_release);
    writer_ = std::thread(&Recorder::writerMain, this);
    return true;
}

void Recorder::requestPause(bool paused) { pauseReq_.store(paused, std::memory_order_relaxed); }

bool Recorder::togglePause()
{
    bool cur = pauseReq_.load(std::memory_order_relaxed);
    while (!pauseReq_.compare_exchange_weak(cur, !cur, std::memory_order_relaxed)) {
    }
    return !cur;
}

CloseResult Recorder::stop()
{
    std::lock_guard<std::mutex> life(life_);
    if (!writer_.joinable())
        return result_;   // never started, or already stopped: the same answer again
    {
        std::lock_guard<std::mutex> lk(m_);
        stopping_ = true;
    }
    active_.store(false, std::memory_order_release);
    wcv_.notify_all();
    pcv_.notify_all();
    joinWriter();
    sp_.overlay.reset();   // (its watcher thread, if any, ends with it)
    std::lock_guard<std::mutex> lk(m_);
    return result_;
}

void Recorder::joinWriter()
{
    bool done;
    {
        std::unique_lock<std::mutex> lk(m_);
        done = doneCv_.wait_for(lk, stopTimeout_, [&] { return writerDone_; });
    }
    if (!done)
        abortBackend();   // the encoder is stuck: make its calls fail so the writer can finish
    writer_.join();
}

void Recorder::abortBackend()
{
    std::lock_guard<std::mutex> lk(abortMu_);
    if (!liveBackend_ || aborted_)
        return;
    aborted_ = true;
    liveBackend_->abort();
}

void Recorder::failStalledLocked()
{
    failLocked("The encoder stopped responding");
    failureReady_ = true;
    active_.store(false, std::memory_order_release);
}

State Recorder::state() const
{
    if (!active_.load(std::memory_order_relaxed))
        return State::Idle;
    return paused_.load(std::memory_order_relaxed) ? State::Paused : State::Recording;
}

Stats Recorder::stats() const
{
    Stats s;
    s.videoFrames = videoWritten_.load(std::memory_order_relaxed);
    s.droppedFrames = dropped_.load(std::memory_order_relaxed);
    s.skippedFrames = skipped_.load(std::memory_order_relaxed);
    s.audioFrames = audioWritten_.load(std::memory_order_relaxed);
    if (sp_.fps > 0)
        s.durationNs = std::llround(double(frames_.load(std::memory_order_relaxed)) * 1e9 / sp_.fps);
    return s;
}

bool Recorder::takeFailure(CloseResult& out)
{
    std::lock_guard<std::mutex> lk(m_);
    if (!failureReady_ || failureTaken_)
        return false;
    failureTaken_ = true;
    out = failure_;
    return true;
}

void Recorder::failLocked(const char* why)
{
    if (failed_)
        return;
    failed_ = true;
    failure_.ok = false;
    failure_.error = why;
    wcv_.notify_all();
    pcv_.notify_all();
}

// --- the core's thread -----------------------------------------------------------------------------------------------

void Recorder::onAudio(const int16_t* stereo, size_t frames)
{
    if (!active_.load(std::memory_order_acquire) || frames == 0)
        return;
    std::unique_lock<std::mutex> lk(m_);
    uint64_t seen = rd_;   // the writer's progress when the wait began
    auto deadline = std::chrono::steady_clock::now() + stopTimeout_;
    for (;;) {
        if (failed_ || stopping_)
            return;
        if (frames <= ringFrames_ - size_t(wrTentative_ - rd_))
            break;
        // Full.  Headless waits for the writer, but only if it has committed audio it will free; the audio of the frame in
        // progress is not the writer's to take.  The wait has a deadline of "no progress": a writer stuck in the encoder
        // frees nothing, and the core's thread must get back to its loop to end the run.
        if (sp_.blockWhenFull && opened_ && wrCommitted_ > rd_) {
            if (rd_ != seen) {
                seen = rd_;
                deadline = std::chrono::steady_clock::now() + stopTimeout_;
            }
            if (pcv_.wait_until(lk, deadline) != std::cv_status::timeout || rd_ != seen)
                continue;
        }
        failStalledLocked();   // the writer is not draining: the encoder is stuck
        lk.unlock();
        abortBackend();
        return;
    }
    size_t at = size_t(wrTentative_ % ringFrames_);
    size_t first = std::min(frames, ringFrames_ - at);
    std::memcpy(&ring_[at * 2], stereo, first * 2 * sizeof(int16_t));
    if (frames > first)
        std::memcpy(&ring_[0], stereo + first * 2, (frames - first) * 2 * sizeof(int16_t));
    wrTentative_ += frames;
}

uint64_t Recorder::commitAudio(uint64_t frame)
{
    uint64_t end;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(m_);
        end = wrCommitted_;
        if (failed_ || stopping_)
            return end;   // after stop the writer may already be gone
        committedFrame_ = frame;
        if (wrTentative_ != wrCommitted_) {
            wrCommitted_ = end = wrTentative_;
            wake = true;
        }
    }
    if (wake)
        wcv_.notify_one();
    return end;
}

bool Recorder::enqueueVideo(uint64_t n, const uint32_t* px, unsigned w, unsigned h, bool repeat, uint64_t audioEnd,
                            bool (*stillValid)(void*), void* ctx)
{
    int idx;
    {
        std::unique_lock<std::mutex> lk(m_);
        if (failed_ || stopping_)
            return false;
        while (freeCount_ == 0) {
            if (!sp_.blockWhenFull) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            // Headless waits for the writer, but not for ever: a slot that does not come free in stopTimeout_ means the
            // encoder is stuck, and the core's thread must get back to its loop to end the run.
            if (pcv_.wait_for(lk, stopTimeout_) == std::cv_status::timeout && freeCount_ == 0 && !failed_ && !stopping_) {
                failStalledLocked();
                lk.unlock();
                abortBackend();
                return false;
            }
            if (failed_ || stopping_)
                return false;
        }
        idx = freeStack_[size_t(--freeCount_)];
    }
    Slot& s = slots_[size_t(idx)];   // ours until it is on the ready ring
    s.frame = n;
    s.w = w;
    s.h = h;
    s.repeat = repeat;
    s.audioEnd = audioEnd;
    if (!repeat)
        s.px.assign(px, px + size_t(w) * h);
    const bool valid = !stillValid || stillValid(ctx);   // after the copy: the source may be unmapped now
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!valid || failed_ || stopping_) {   // (stopping: the writer may have exited already: it would never see this frame)
            freeStack_[size_t(freeCount_++)] = idx;
            if (valid)
                dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ready_[size_t((readyHead_ + readyCount_) % kVideoSlots)] = idx;
        ++readyCount_;
    }
    wcv_.notify_one();
    return true;
}

uint64_t Recorder::onFrameEnd(const vj::Frame& f, bool repeat)
{
    if (!active_.load(std::memory_order_acquire))
        return 0;
    bool paused = pauseReq_.load(std::memory_order_relaxed);
    paused_.store(paused, std::memory_order_relaxed);
    bool game = sp_.source == Source::Game;
    bool usable = !paused && (!game || (f.width != 0 && f.height != 0 && f.pixels.size() >= size_t(f.width) * f.height));
    if (!usable) {
        wrTentative_ = wrCommitted_;   // this frame is not recorded, so neither is its audio
        return 0;
    }
    const uint64_t n = frames_.load(std::memory_order_relaxed) + 1;
    // Before the video, so a stop() in between drops (and counts) the frame, never the audio alone.  The audio position goes
    // out before the number does: a shader frame pushed later by another thread finds it.
    const uint64_t audioEnd = commitAudio(n);
    audioEnd_[size_t(n % kAudioEnds)].store(audioEnd, std::memory_order_relaxed);
    frames_.store(n, std::memory_order_release);
    bool queued = true;
    if (game) {
        bool again = repeat && havePixels_;
        queued = enqueueVideo(n, f.pixels.data(), f.width, f.height, again, audioEnd);
        if (queued && !again)
            havePixels_ = true;
    }
    return queued ? n : 0;
}

bool Recorder::pushShaderFrame(uint64_t recFrame, const uint32_t* pixels, unsigned w, unsigned h, bool (*stillValid)(void*), void* ctx)
{
    if (recFrame == 0 || !pixels || w == 0 || h == 0 || sp_.source != Source::Shader ||
        !active_.load(std::memory_order_acquire))
        return false;
    const uint64_t numbered = frames_.load(std::memory_order_acquire);
    if (recFrame > numbered)
        return false;
    // The writer writes no audio of later frames before this picture; a frame too old for the table has no limit.
    const uint64_t audioEnd = numbered - recFrame < kAudioEnds ? audioEnd_[size_t(recFrame % kAudioEnds)].load(std::memory_order_relaxed)
                                                              : ~uint64_t(0);
    return enqueueVideo(recFrame, pixels, w, h, false, audioEnd, stillValid, ctx);
}

// --- the writer thread -----------------------------------------------------------------------------------------------

void Recorder::writerMain()
{
    Format fmt;
    fmt.fps = sp_.fps;
    fmt.sampleRate = sp_.sampleRate;
    fmt.displayAspect = sp_.displayAspect;
    fmt.width = sp_.shaderWidth;
    fmt.height = sp_.shaderHeight;

    bool opened = false, closed = false;
    std::vector<uint32_t> last;   // the last frame as written, at the format's size
    // Overlays (#1272): `last` is then the CLEAN picture at the output size and `comp` the same with the overlays drawn, which is what the
    // backend gets.  A repeated picture is composed again (its number and time changed), onto `comp` as it stands.
    FrameOverlay* ov = sp_.overlay.get();
    std::vector<uint32_t> comp, tmp;
    unsigned ovK = 1, baseW = 0, baseH = 0;
    bool ovOk = true;   // an overlay that throws (out of memory) is dropped for the rest of the session: the pictures go out without it
    auto composeOver = [&](bool fresh, uint64_t frame, int64_t pts) -> const uint32_t* {
        try {
            if (fresh) std::memcpy(comp.data(), last.data(), last.size() * sizeof(uint32_t));
            FrameInfo fi;
            fi.frame = frame;
            fi.ptsNs = pts;
            fi.dropped = dropped_.load(std::memory_order_relaxed);
            ov->compose(comp.data(), last.data(), fmt.width, fmt.height, fi);
            return comp.data();
        } catch (...) {
            ovOk = false;
            overlayDropped_.store(true, std::memory_order_relaxed);
            return last.data();
        }
    };
    bool haveLast = false;
    uint64_t audioPos = 0;        // samples written; the next audio packet's pts
    uint64_t lastFrame = 0;       // the number of the newest video packet written

    // A backend refused a packet: close() says why.  Called on the writer thread with nothing locked.
    auto backendFailed = [&](const char* what) {
        CloseResult r = backend_->close();
        closed = true;
        if (r.ok) {
            r.ok = false;
            r.error = what;
        }
        std::lock_guard<std::mutex> lk(m_);
        if (!failed_) {
            failed_ = true;
            failure_ = r;
        }
        pcv_.notify_all();
    };

    for (;;) {
        int idx = -1;
        {
            std::unique_lock<std::mutex> lk(m_);
            wcv_.wait(lk, [&] { return failed_ || stopping_ || readyCount_ > 0 || (opened && wrCommitted_ > rd_); });
            if (failed_)
                break;
            if (readyCount_ > 0) {
                idx = ready_[size_t(readyHead_)];
                readyHead_ = (readyHead_ + 1) % kVideoSlots;
                --readyCount_;
            } else if (!(opened && wrCommitted_ > rd_)) {
                break;   // stopping, and everything is written
            }
        }

        if (idx >= 0 && !opened) {
            const Slot& s = slots_[size_t(idx)];
            if (sp_.source == Source::Game || ov) {   // (a shader recording with an overlay is scaled here too, for the same reason)
                fmt.width = s.w;
                fmt.height = s.h;
                if (ov) {   // the whole-step upscale moves from the encoder to here, so the overlay is drawn at the size that is recorded
                    unsigned k = std::max(1u, ov->scaleFor(s.w, s.h));
                    while (k > 1 && (uint64_t(s.w) * k > kOverlayMaxOutputSide || uint64_t(s.h) * k > kOverlayMaxOutputSide ||
                                     uint64_t(s.w) * k * uint64_t(s.h) * k > kOverlayMaxOutputPixels))
                        --k;
                    ovK = k;
                    baseW = s.w;
                    baseH = s.h;
                    fmt.width = s.w * k;
                    fmt.height = s.h * k;
                    fmt.prescaled = true;
                }
            }
            {
                std::lock_guard<std::mutex> lk(abortMu_);
                liveBackend_ = backend_.get();
            }
            std::string err;
            if (!backend_->open(fmt, *preset_, sp_.path, err)) {
                closed = true;   // never opened: nothing to close
                std::lock_guard<std::mutex> lk(m_);
                failLocked(err.empty() ? "the recording backend could not start" : err.c_str());
                break;
            }
            opened = true;
            try {
                last.assign(size_t(fmt.width) * fmt.height, 0);
            } catch (const std::bad_alloc&) {
                backendFailed("not enough memory for the recording's picture");
                break;
            }
            if (ov) {
                try {
                    comp.assign(last.size(), 0);
                } catch (const std::bad_alloc&) {   // the overlay's buffer: the recording goes on without the overlay
                    comp = std::vector<uint32_t>();
                    ovOk = false;
                    overlayDropped_.store(true, std::memory_order_relaxed);
                }
            }
            std::lock_guard<std::mutex> lk(m_);
            opened_ = true;
        }

        // Audio first, up to what was committed with the frame in hand: later frames' audio waits for their own pictures, so
        // the streams stay in step even when open() or a write took long enough for the core to run ahead.  With no frame in
        // hand (stopping, or waiting for one) everything committed goes.
        if (opened) {
            uint64_t from, to;
            {
                std::lock_guard<std::mutex> lk(m_);
                from = rd_;
                to = wrCommitted_;
                if (idx >= 0) {
                    // Hold back audio that belongs to later pictures, but never more than half the ring: with a slow encoder the
                    // queue is full and the picture in hand is old, and the producer needs room in the ring to go on.
                    const uint64_t floor = wrCommitted_ > ringFrames_ / 2 ? wrCommitted_ - ringFrames_ / 2 : 0;
                    to = std::min(wrCommitted_, std::max(slots_[size_t(idx)].audioEnd, floor));
                }
            }
            if (to > from) {
                // [from, to) is ours until rd_ moves; the producer only writes past wrCommitted_.
                size_t at = size_t(from % ringFrames_);
                size_t n1 = std::min(size_t(to - from), ringFrames_ - at);
                size_t n2 = size_t(to - from) - n1;
                AudioPacket a1{int64_t(audioPos), &ring_[at * 2], n1};
                if (!backend_->writeAudio(a1)) {
                    backendFailed("the recording backend failed to write audio");
                    break;
                }
                if (n2) {
                    AudioPacket a2{int64_t(audioPos + n1), &ring_[0], n2};
                    if (!backend_->writeAudio(a2)) {
                        backendFailed("the recording backend failed to write audio");
                        break;
                    }
                }
                audioPos += n1 + n2;
                audioWritten_.store(audioPos, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lk(m_);
                    rd_ = to;
                }
                pcv_.notify_all();
            }
        }

        if (idx >= 0) {
            Slot& s = slots_[size_t(idx)];
            bool write = true, fresh = false;   // fresh: `last` was just made from a new picture
            if (s.repeat) {
                write = haveLast;   // cannot happen: the core only repeats after queueing a frame; but never invent pixels
                if (!write)
                    dropped_.fetch_add(1, std::memory_order_relaxed);
            } else if (ov) {
                if (uint64_t(s.w) * ovK == fmt.width && uint64_t(s.h) * ovK == fmt.height) {
                    upscaleReplicate(s.px.data(), s.w, s.h, last.data(), ovK);
                } else {   // another size than the first: the same two steps as without overlays (to the first size, then by the step)
                    try {
                        tmp.resize(size_t(baseW) * baseH);
                    } catch (const std::bad_alloc&) {
                        backendFailed("not enough memory to scale a picture of another size");
                        break;
                    }
                    scaleNearest(s.px.data(), s.w, s.h, tmp.data(), baseW, baseH);
                    upscaleReplicate(tmp.data(), baseW, baseH, last.data(), ovK);
                    sizeChanged_.store(true, std::memory_order_relaxed);
                }
                haveLast = fresh = true;
            } else if (s.w == fmt.width && s.h == fmt.height) {
                std::memcpy(last.data(), s.px.data(), last.size() * sizeof(uint32_t));
                haveLast = fresh = true;
            } else {
                scaleNearest(s.px.data(), s.w, s.h, last.data(), fmt.width, fmt.height);
                sizeChanged_.store(true, std::memory_order_relaxed);
                haveLast = fresh = true;
            }
            if (write) {
                VideoPacket v;
                v.frame = s.frame;
                v.ptsNs = std::llround(double(s.frame - 1) * 1e9 / fmt.fps);
                v.pixels = last.data();
                if (ov && ovOk) v.pixels = composeOver(fresh, v.frame, v.ptsNs);
                if (!backend_->writeVideo(v)) {
                    backendFailed("the recording backend failed to write a frame");
                    break;
                }
                videoWritten_.fetch_add(1, std::memory_order_relaxed);
                lastFrame = s.frame;
            }
            {
                std::lock_guard<std::mutex> lk(m_);
                freeStack_[size_t(freeCount_++)] = idx;
            }
            pcv_.notify_all();
        }
    }

    // A shader recording whose last pictures were never pushed (a still picture publishes no new one, the UI skipped frames)
    // holds the last picture through the frames whose audio is in the file: the encoder repeats a frame only up to the
    // next one, so without this the video would end before the audio.  (A game recording repeats every frame itself.)
    if (opened && !closed && sp_.source == Source::Shader && haveLast) {
        uint64_t target;
        bool healthy;
        {
            std::lock_guard<std::mutex> lk(m_);
            target = committedFrame_;
            healthy = !failed_;
        }
        if (healthy && target > lastFrame) {
            VideoPacket v;
            v.frame = target;
            v.ptsNs = std::llround(double(target - 1) * 1e9 / fmt.fps);
            v.pixels = last.data();
            if (ov && ovOk) v.pixels = composeOver(false, v.frame, v.ptsNs);
            if (backend_->writeVideo(v))
                videoWritten_.fetch_add(1, std::memory_order_relaxed);
            else
                backendFailed("the recording backend failed to write a frame");
        }
    }

    // Finish: close the backend (unless it already was) and publish the result.
    CloseResult closeRes;
    bool didClose = false;
    if (opened && !closed) {
        closeRes = backend_->close();
        didClose = true;
    }
    {
        std::lock_guard<std::mutex> lk(abortMu_);
        liveBackend_ = nullptr;
    }
    backend_.reset();
    {
        std::lock_guard<std::mutex> lk(m_);
        if (failed_) {
            if (didClose && failure_.detail.empty())
                failure_.detail = closeRes.detail;
            result_ = failure_;
            failureReady_ = true;
        } else if (didClose) {
            result_ = closeRes;
        } else {
            result_ = CloseResult();
            result_.detail = "no frames";
        }
    }
    active_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_);
        writerDone_ = true;
    }
    doneCv_.notify_all();
}

}  // namespace vj::rec
