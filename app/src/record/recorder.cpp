#include "record/recorder.h"

#include <algorithm>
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
        rd_ = wrCommitted_ = 0;
        opened_ = stopping_ = failed_ = failureReady_ = failureTaken_ = writerDone_ = false;
        failure_ = CloseResult();
        result_ = CloseResult();
    }
    {
        std::lock_guard<std::mutex> lk(abortMu_);
        liveBackend_ = nullptr;
        aborted_ = false;
    }
    wrTentative_ = 0;
    havePixels_ = false;
    pauseReq_.store(false, std::memory_order_relaxed);
    paused_.store(false, std::memory_order_relaxed);
    sizeChanged_.store(false, std::memory_order_relaxed);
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
    for (;;) {
        if (failed_ || stopping_)
            return;
        if (frames <= ringFrames_ - size_t(wrTentative_ - rd_))
            break;
        // Full.  Headless waits for the writer, but only if it has committed audio it will free; the audio of the frame in
        // progress is not the writer's to take.
        if (sp_.blockWhenFull && opened_ && wrCommitted_ > rd_) {
            pcv_.wait(lk);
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

void Recorder::commitAudio()
{
    {
        std::lock_guard<std::mutex> lk(m_);
        if (wrTentative_ == wrCommitted_ || failed_ || stopping_)
            return;   // after stop the writer may already be gone
        wrCommitted_ = wrTentative_;
    }
    wcv_.notify_one();
}

bool Recorder::enqueueVideo(uint64_t n, const uint32_t* px, unsigned w, unsigned h, bool repeat)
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
            pcv_.wait(lk);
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
    if (!repeat)
        s.px.assign(px, px + size_t(w) * h);
    {
        std::lock_guard<std::mutex> lk(m_);
        if (failed_ || stopping_) {   // the writer may have exited already: it would never see this frame
            freeStack_[size_t(freeCount_++)] = idx;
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
    uint64_t n = frames_.fetch_add(1, std::memory_order_relaxed) + 1;
    commitAudio();   // before the video, so a stop() in between drops (and counts) the frame, never the audio alone
    bool queued = true;
    if (game) {
        bool again = repeat && havePixels_;
        queued = enqueueVideo(n, f.pixels.data(), f.width, f.height, again);
        if (queued && !again)
            havePixels_ = true;
    }
    return queued ? n : 0;
}

void Recorder::pushShaderFrame(uint64_t recFrame, const uint32_t* pixels, unsigned w, unsigned h)
{
    if (recFrame == 0 || !pixels || w == 0 || h == 0 || sp_.source != Source::Shader ||
        !active_.load(std::memory_order_acquire) || recFrame > frames_.load(std::memory_order_relaxed))
        return;
    enqueueVideo(recFrame, pixels, w, h, false);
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
    bool haveLast = false;
    uint64_t audioPos = 0;        // samples written; the next audio packet's pts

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
            if (sp_.source == Source::Game) {
                fmt.width = s.w;
                fmt.height = s.h;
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
            last.assign(size_t(fmt.width) * fmt.height, 0);
            std::lock_guard<std::mutex> lk(m_);
            opened_ = true;
        }

        // Audio first: it was committed with, or before, the frame in hand.
        if (opened) {
            uint64_t from, to;
            {
                std::lock_guard<std::mutex> lk(m_);
                from = rd_;
                to = wrCommitted_;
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
            bool write = true;
            if (s.repeat) {
                write = haveLast;   // cannot happen: the core only repeats after queueing a frame; but never invent pixels
                if (!write)
                    dropped_.fetch_add(1, std::memory_order_relaxed);
            } else if (s.w == fmt.width && s.h == fmt.height) {
                std::memcpy(last.data(), s.px.data(), last.size() * sizeof(uint32_t));
                haveLast = true;
            } else {
                scaleNearest(s.px.data(), s.w, s.h, last.data(), fmt.width, fmt.height);
                sizeChanged_.store(true, std::memory_order_relaxed);
                haveLast = true;
            }
            if (write) {
                VideoPacket v;
                v.frame = s.frame;
                v.ptsNs = std::llround(double(s.frame - 1) * 1e9 / fmt.fps);
                v.pixels = last.data();
                if (!backend_->writeVideo(v)) {
                    backendFailed("the recording backend failed to write a frame");
                    break;
                }
                videoWritten_.fetch_add(1, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lk(m_);
                freeStack_[size_t(freeCount_++)] = idx;
            }
            pcv_.notify_all();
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
