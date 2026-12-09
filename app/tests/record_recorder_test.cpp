// Recorder (#1261): the core-thread / writer-thread pipeline against a backend that stores every packet.  Staging of
// "the backend is stuck" uses a gate (mutex + condition variable), never a sleep.
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame.h"
#include "record/record_backend.h"
#include "record/recorder.h"

// Task 4 defines the real Preset; this test only needs something to pass by reference.
namespace vj::rec {
struct Preset {};
}  // namespace vj::rec

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

// Blocks the backend until released; `entered` says the writer thread got there.
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = true;
    bool entered = false;
    void close()
    {
        std::lock_guard<std::mutex> lk(m);
        open = false;
        entered = false;
    }
    void release()
    {
        {
            std::lock_guard<std::mutex> lk(m);
            open = true;
        }
        cv.notify_all();
    }
    void pass()
    {
        std::unique_lock<std::mutex> lk(m);
        if (open)
            return;
        entered = true;
        cv.notify_all();
        cv.wait(lk, [&] { return open; });
    }
    void waitEntered()
    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return entered; });
    }
};

struct StoredVideo {
    uint64_t frame;
    int64_t ptsNs;
    std::vector<uint32_t> px;
};
struct StoredAudio {
    int64_t pts;
    size_t frames;
};
struct Event {
    char kind;       // 'V' a video packet, 'A' an audio packet
    uint64_t value;  // V: the frame number; A: the sample position after the packet
};
struct Capture {
    std::mutex m;
    std::vector<Event> events;   // every packet, in the order the backend got them
    std::vector<StoredVideo> video;
    std::vector<StoredAudio> audio;
    size_t audioFrames = 0;
    int opens = 0, closes = 0;
    Format fmt;
    std::string path;
    Gate gate;               // passed through before every write (video and audio)
    Gate stall;              // passed through in writeVideo only; abort() releases it
    std::atomic<int> aborts{0};
    std::atomic<bool> aborted{false};
    int failVideoAtCount = 0;  // writeVideo returns false on this (1-based) call
    // A slow encoder, deterministically: with useTokens, each writeVideo waits for a token (release one per picture).
    bool useTokens = false;
    std::mutex tm;
    std::condition_variable tcv;
    int tokens = 0;
    void giveToken()
    {
        std::lock_guard<std::mutex> lk(tm);
        ++tokens;
        tcv.notify_all();
    }
};

class TestBackend : public RecordBackend {
public:
    explicit TestBackend(std::shared_ptr<Capture> c) : c_(std::move(c)) {}
    const char* id() const override { return "test"; }
    bool open(const Format& f, const Preset&, const std::string& path, std::string&) override
    {
        c_->gate.pass();
        std::lock_guard<std::mutex> lk(c_->m);
        ++c_->opens;
        c_->fmt = f;
        c_->path = path;
        return true;
    }
    void abort() override
    {
        ++c_->aborts;
        c_->aborted = true;
        c_->stall.release();
        c_->tcv.notify_all();
    }
    bool writeVideo(const VideoPacket& v) override
    {
        c_->gate.pass();
        c_->stall.pass();
        if (c_->useTokens) {
            std::unique_lock<std::mutex> lk(c_->tm);
            c_->tcv.wait(lk, [&] { return c_->tokens > 0 || c_->aborted; });
            if (c_->tokens > 0) --c_->tokens;
        }
        if (c_->aborted)
            return false;
        std::lock_guard<std::mutex> lk(c_->m);
        if (c_->failVideoAtCount && int(c_->video.size()) + 1 == c_->failVideoAtCount)
            return false;
        c_->video.push_back({v.frame, v.ptsNs, std::vector<uint32_t>(v.pixels, v.pixels + c_->fmt.width * c_->fmt.height)});
        c_->events.push_back({'V', v.frame});
        return true;
    }
    bool writeAudio(const AudioPacket& a) override
    {
        c_->gate.pass();
        std::lock_guard<std::mutex> lk(c_->m);
        c_->audio.push_back({a.ptsSamples, a.frames});
        c_->audioFrames += a.frames;
        c_->events.push_back({'A', uint64_t(a.ptsSamples) + a.frames});
        return true;
    }
    CloseResult close() override
    {
        std::lock_guard<std::mutex> lk(c_->m);
        ++c_->closes;
        CloseResult r;
        if (c_->failVideoAtCount) {
            r.ok = false;
            r.error = "test backend refused frame";
            r.detail = "closed after failure";
        }
        return r;
    }

private:
    std::shared_ptr<Capture> c_;
};

Preset g_preset;

StartParams params(bool block = false)
{
    StartParams sp;
    sp.fps = 60;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.blockWhenFull = block;
    sp.path = "test.mkv";
    return sp;
}

vj::Frame makeFrame(unsigned w, unsigned h, uint32_t seed)
{
    vj::Frame f;
    f.width = w;
    f.height = h;
    f.pixels.resize(size_t(w) * h);
    for (size_t i = 0; i < f.pixels.size(); ++i)
        f.pixels[i] = seed * 1000u + uint32_t(i);
    return f;
}

std::vector<int16_t> silence(size_t frames) { return std::vector<int16_t>(frames * 2, 7); }

// One emulated frame: its audio, then the frame end.
uint64_t runFrame(Recorder& r, const vj::Frame& f, size_t audio = 800, bool repeat = false)
{
    std::vector<int16_t> a = silence(audio);
    r.onAudio(a.data(), audio);
    return r.onFrameEnd(f, repeat);
}

bool startWith(Recorder& r, const std::shared_ptr<Capture>& c, const StartParams& sp)
{
    std::string err;
    bool ok = r.start(std::make_unique<TestBackend>(c), g_preset, sp, err);
    if (!ok)
        std::printf("start failed: %s\n", err.c_str());
    return ok;
}

void startStopCounts()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(!r.active());
    CHECK(r.state() == State::Idle);
    CHECK(startWith(r, c, params()));
    CHECK(r.active());
    CHECK(r.state() == State::Recording);
    vj::Frame f = makeFrame(4, 4, 1);
    for (int i = 0; i < 10; ++i)
        CHECK(runFrame(r, f) == uint64_t(i + 1));
    CloseResult res = r.stop();
    CHECK(res.ok);
    CHECK(res.error.empty());
    CHECK(!r.active());
    CHECK(r.state() == State::Idle);
    CHECK(c->opens == 1 && c->closes == 1);
    CHECK(c->fmt.width == 4 && c->fmt.height == 4);
    CHECK(c->fmt.fps == 60 && c->fmt.sampleRate == 48000);
    CHECK(c->path == "test.mkv");
    CHECK(c->video.size() == 10);
    for (size_t i = 0; i < c->video.size(); ++i) {
        CHECK(c->video[i].frame == i + 1);
        CHECK(c->video[i].ptsNs == std::llround(double(i) * 1e9 / 60.0));
        CHECK(c->video[i].px == f.pixels);
    }
    CHECK(c->audioFrames == 8000);
    int64_t next = 0;
    for (const StoredAudio& a : c->audio) {
        CHECK(a.pts == next);
        next += int64_t(a.frames);
    }
    Stats st = r.stats();
    CHECK(st.videoFrames == 10 && st.droppedFrames == 0 && st.audioFrames == 8000);
    CHECK(st.durationNs == std::llround(10 * 1e9 / 60.0));
}

// Two presses of the pause key before the core's thread applied the first: a pause and a resume, not two pauses (the toggle
// works on the requested state, which state() does not show until the next frame end).
void doublePressPause()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 2);
    CHECK(runFrame(r, f) != 0);
    CHECK(r.togglePause());                 // requested: paused
    CHECK(r.state() == State::Recording);   // (not applied yet)
    CHECK(!r.togglePause());                // the second press undoes it
    CHECK(runFrame(r, f) != 0);             // so the next frame is recorded
    CHECK(r.state() == State::Recording && !r.pauseRequested());
    CHECK(r.togglePause());
    CHECK(runFrame(r, f) == 0);             // a single press pauses at the next frame
    CHECK(r.state() == State::Paused && r.pauseRequested());
    CHECK(!r.togglePause());                // resume
    CHECK(r.togglePause());                 // and pause again before a frame ran: still paused
    CHECK(runFrame(r, f) == 0);
    CHECK(r.state() == State::Paused);
    CHECK(!r.togglePause());
    CHECK(runFrame(r, f) != 0);
    CHECK(r.state() == State::Recording);
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 3);
}

void pauseClosesTimeline()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 2);
    for (int i = 0; i < 5; ++i)
        CHECK(runFrame(r, f) != 0);
    r.requestPause(true);
    for (int i = 0; i < 3; ++i)
        CHECK(runFrame(r, f) == 0);
    CHECK(r.state() == State::Paused);
    CHECK(r.active());
    r.requestPause(false);
    for (int i = 0; i < 5; ++i)
        CHECK(runFrame(r, f) != 0);
    CHECK(r.state() == State::Recording);

    CHECK(r.stop().ok);
    CHECK(c->video.size() == 10);
    for (size_t i = 0; i < c->video.size(); ++i) {
        CHECK(c->video[i].frame == i + 1);
        CHECK(c->video[i].ptsNs == std::llround(double(i) * 1e9 / 60.0));
    }
    CHECK(c->audioFrames == 8000);
    int64_t next = 0;
    for (const StoredAudio& a : c->audio) {
        CHECK(a.pts == next);
        next += int64_t(a.frames);
    }
}

void repeatFrameResendsPixels()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame a = makeFrame(4, 4, 3), b = makeFrame(4, 4, 4);
    CHECK(runFrame(r, a) == 1);
    CHECK(runFrame(r, b, 800, true) == 2);   // `b` is ignored: the previous pixels are sent again
    CHECK(runFrame(r, b) == 3);
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 3);
    CHECK(c->video[1].px == c->video[0].px);
    CHECK(c->video[1].frame == 2);
    CHECK(c->video[2].px == b.pixels);
}

void sizeChangeIsScaled()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    CHECK(!r.sizeChanged());
    vj::Frame a = makeFrame(4, 4, 5);
    vj::Frame wide;
    wide.width = 8;
    wide.height = 4;
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 8; ++x)
            wide.pixels.push_back(y * 100 + x);
    CHECK(runFrame(r, a) == 1);
    CHECK(runFrame(r, wide) == 2);
    CHECK(runFrame(r, a, 800, true) == 3);   // a repeat after a scaled frame repeats the scaled frame
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 3);
    CHECK(c->fmt.width == 4 && c->fmt.height == 4);
    CHECK(c->video[0].px == a.pixels);
    CHECK(c->video[1].px.size() == 16);
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x)
            CHECK(c->video[1].px[y * 4 + x] == y * 100 + x * 2);
    CHECK(c->video[2].px == c->video[1].px);
    CHECK(r.sizeChanged());
}

void dropWhenFull()
{
    auto c = std::make_shared<Capture>();
    c->gate.close();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 6);
    std::vector<uint64_t> got;
    for (int i = 0; i < 40; ++i)
        got.push_back(runFrame(r, f));
    // The writer holds the first frame in the gate; 32 frames fit in all, the other 8 are dropped.
    CHECK(r.stats().droppedFrames == 8);
    size_t zeros = 0;
    for (uint64_t n : got)
        zeros += n == 0;
    CHECK(zeros == 8);
    CHECK(r.active());
    c->gate.release();
    CloseResult res = r.stop();
    CHECK(res.ok);
    CHECK(c->video.size() == 32);
    CHECK(c->audioFrames == 40 * 800);    // audio is not dropped with the frames
    Stats st = r.stats();
    CHECK(st.droppedFrames == 8 && st.videoFrames == 32);
    for (size_t i = 1; i < c->video.size(); ++i)
        CHECK(c->video[i].frame > c->video[i - 1].frame);
    // A dropped frame leaves a gap in the timeline, not a shift.
    CHECK(c->video.back().ptsNs == std::llround(double(c->video.back().frame - 1) * 1e9 / 60.0));
}

void blockWhenFullNeverDrops()
{
    auto c = std::make_shared<Capture>();
    c->gate.close();
    Recorder r;
    CHECK(startWith(r, c, params(true)));
    vj::Frame f = makeFrame(4, 4, 7);
    std::atomic<int> pushed{0};
    std::thread core([&] {
        for (int i = 0; i < 40; ++i) {
            CHECK(runFrame(r, f) == uint64_t(i + 1));
            pushed.fetch_add(1);
        }
    });
    c->gate.waitEntered();
    while (pushed.load() < 32)
        std::this_thread::yield();
    c->gate.release();   // the producer is (or is about to be) parked on the full queue
    core.join();
    CHECK(r.stop().ok);
    CHECK(r.stats().droppedFrames == 0);
    CHECK(c->video.size() == 40);
    CHECK(c->audioFrames == 40 * 800);
}

void backendFailureStops()
{
    auto c = std::make_shared<Capture>();
    c->failVideoAtCount = 3;
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 8);
    CHECK(runFrame(r, f) == 1);
    CHECK(runFrame(r, f) == 2);
    CHECK(runFrame(r, f) == 3);
    while (r.active())     // the writer clears it once the failure is final
        std::this_thread::yield();
    CHECK(r.state() == State::Idle);
    CHECK(runFrame(r, f) == 0);   // the core thread keeps running: nothing is recorded, nothing blocks
    CloseResult fail;
    CHECK(r.takeFailure(fail));
    CHECK(!fail.ok);
    CHECK(fail.error == "test backend refused frame");
    CHECK(fail.detail == "closed after failure");
    CloseResult again;
    CHECK(!r.takeFailure(again));
    CloseResult res = r.stop();   // joins; reports the same failure
    CHECK(!res.ok);
    CHECK(c->closes == 1);
    CHECK(c->video.size() == 2);
}

void stopBeforeFirstFrame()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    CloseResult res = r.stop();
    CHECK(res.ok);
    CHECK(res.error.empty());
    CHECK(res.detail == "no frames");
    CHECK(c->opens == 0 && c->closes == 0);
    CHECK(!r.active());
}

void zeroSizedFramesAreNotFrames()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame none;
    CHECK(runFrame(r, none) == 0);
    CHECK(runFrame(r, makeFrame(4, 4, 9)) == 1);   // the first real frame is frame 1; the earlier audio is gone
    CHECK(r.stop().ok);
    CHECK(c->audioFrames == 800);
    CHECK(c->fmt.width == 4);
}

void stopTwiceAndRestart()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CloseResult never = r.stop();    // never started
    CHECK(never.ok);
    CHECK(startWith(r, c, params()));
    std::string err;
    CHECK(!r.start(std::make_unique<TestBackend>(c), g_preset, params(), err));   // already recording
    CHECK(!err.empty());
    CHECK(runFrame(r, makeFrame(4, 4, 1)) == 1);
    CloseResult a = r.stop();
    CloseResult b = r.stop();
    CHECK(a.ok && b.ok);
    CHECK(c->closes == 1);
    auto c2 = std::make_shared<Capture>();
    CHECK(startWith(r, c2, params()));    // a fresh session numbers frames from 1 again
    CHECK(runFrame(r, makeFrame(2, 2, 1)) == 1);
    CHECK(r.stop().ok);
    CHECK(c2->video.size() == 1 && c2->fmt.width == 2);
    CHECK(r.stats().videoFrames == 1);
}

void stopWhileWriterBlocked()
{
    auto c = std::make_shared<Capture>();
    c->gate.close();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 1);
    for (int i = 0; i < 40; ++i)    // full queue, writer stuck in the gate
        runFrame(r, f);
    c->gate.waitEntered();
    std::thread releaser([&] { c->gate.release(); });
    CloseResult res = r.stop();    // blocks until the gate opens, then drains
    releaser.join();
    CHECK(res.ok);
    CHECK(c->video.size() == 32);
}

void destructorWhileActive()
{
    auto c = std::make_shared<Capture>();
    {
        Recorder r;
        CHECK(startWith(r, c, params()));
        CHECK(runFrame(r, makeFrame(4, 4, 1)) == 1);
    }
    CHECK(c->closes == 1);
    CHECK(c->video.size() == 1);
}

void audioOverflowFails()
{
    auto c = std::make_shared<Capture>();
    c->gate.close();    // keep the writer from draining anything
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 1);
    CHECK(runFrame(r, f, 48000) == 1);    // exactly one second fits
    c->gate.waitEntered();
    std::vector<int16_t> a = silence(1);
    r.onAudio(a.data(), 1);               // one more frame does not
    c->gate.release();
    CloseResult res = r.stop();
    CHECK(!res.ok);
    CHECK(res.error == "The encoder stopped responding");
    CloseResult fail;
    CHECK(r.takeFailure(fail));
    CHECK(!fail.ok);
}

void stalledEncoderIsReported()
{
    auto c = std::make_shared<Capture>();
    c->stall.close();
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 1);
    CHECK(runFrame(r, f, 48000) == 1);    // the writer takes it and sticks in writeVideo
    c->stall.waitEntered();
    std::vector<int16_t> a = silence(48000);
    r.onAudio(a.data(), 48000);           // the writer drained frame 1's audio and is stuck: this fills the queue again
    CHECK(r.active());
    r.onAudio(a.data(), 1);               // one more: nobody drains it, the encoder is stuck
    CHECK(!r.active());                   // reported at once, without the writer's help
    CHECK(r.state() == State::Idle);
    CloseResult fail;
    CHECK(r.takeFailure(fail));
    CHECK(!fail.ok);
    CHECK(fail.error == "The encoder stopped responding");
    CloseResult again;
    CHECK(!r.takeFailure(again));
    CHECK(c->aborts == 1);
    CHECK(runFrame(r, f) == 0);           // the core thread never blocked and records nothing
    CloseResult res = r.stop();           // abort() released the writer
    CHECK(!res.ok);
    CHECK(c->aborts == 1);
    CHECK(c->closes == 1);
}

void stopAbortsAStuckBackend()
{
    auto c = std::make_shared<Capture>();
    c->stall.close();
    Recorder r(std::chrono::milliseconds(100));
    CHECK(startWith(r, c, params()));
    CHECK(runFrame(r, makeFrame(4, 4, 1)) == 1);
    c->stall.waitEntered();
    CHECK(c->aborts == 0);
    CloseResult res = r.stop();           // waits 100 ms, aborts, joins
    CHECK(c->aborts == 1);
    CHECK(!res.ok);
    CHECK(c->closes == 1);
}

void shaderFramesArriveByNumber()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 4;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    vj::Frame ignored = makeFrame(9, 9, 1);   // the core's frame is not used for a shader recording
    CHECK(runFrame(r, ignored) == 1);
    CHECK(runFrame(r, ignored) == 2);
    r.requestPause(true);
    CHECK(runFrame(r, ignored) == 0);
    r.requestPause(false);
    CHECK(runFrame(r, ignored) == 3);
    uint32_t px3[8], px1[8];
    for (uint32_t i = 0; i < 8; ++i) {
        px1[i] = 100 + i;
        px3[i] = 300 + i;
    }
    r.pushShaderFrame(0, px1, 4, 2);    // 0 = not recorded: ignored
    r.pushShaderFrame(1, px1, 4, 2);
    r.pushShaderFrame(3, px3, 4, 2);    // 2 is never pushed: a gap
    r.noteSkipped(3);
    CHECK(r.stop().ok);
    CHECK(c->fmt.width == 4 && c->fmt.height == 2);
    CHECK(c->video.size() == 2);
    CHECK(c->video[0].frame == 1 && c->video[0].ptsNs == 0);
    CHECK(c->video[0].px == std::vector<uint32_t>(px1, px1 + 8));
    CHECK(c->video[1].frame == 3 && c->video[1].px == std::vector<uint32_t>(px3, px3 + 8));
    CHECK(c->video[1].ptsNs == std::llround(2 * 1e9 / 60.0));
    CHECK(r.stats().skippedFrames == 3);
    CHECK(c->audioFrames == 3 * 800);
}

void shaderFramesOutOfPausedRangeDropped()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 2;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    uint32_t px[4] = {1, 2, 3, 4};
    r.pushShaderFrame(0, px, 2, 2);
    CloseResult res = r.stop();
    CHECK(res.ok);
    CHECK(res.detail == "no frames");
    CHECK(c->video.empty() && c->opens == 0);
    r.pushShaderFrame(5, px, 2, 2);   // idle: ignored, no crash
}

// Headless waits for the writer, but not for ever: a writer stuck in the encoder frees no video slot, and the core's thread
// must get back to its loop (which is where a quit or the end of the run is noticed).
void headlessStalledEncoderVideo()
{
    auto c = std::make_shared<Capture>();
    c->stall.close();
    Recorder r(std::chrono::milliseconds(150));
    CHECK(startWith(r, c, params(true)));
    vj::Frame f = makeFrame(4, 4, 1);
    int first0 = -1;
    for (int i = 0; i < 100; ++i) {   // 32 slots: one held by the writer, 31 queued; the 33rd frame waits for a slot that never comes
        if (runFrame(r, f) == 0) {
            first0 = i;
            break;
        }
    }
    CHECK(first0 == 32);   // it returned (it did not hang), at the frame that found no slot
    CHECK(!r.active());
    CloseResult fail;
    CHECK(r.takeFailure(fail));
    CHECK(fail.error == "The encoder stopped responding");
    CHECK(c->aborts == 1);
    CHECK(runFrame(r, f) == 0);   // and the loop keeps running, recording nothing
    CHECK(!r.stop().ok);
}

void headlessStalledEncoderAudio()
{
    auto c = std::make_shared<Capture>();
    c->stall.close();
    Recorder r(std::chrono::milliseconds(150));
    CHECK(startWith(r, c, params(true)));
    vj::Frame f = makeFrame(4, 4, 1);
    CHECK(runFrame(r, f, 100) == 1);   // the writer takes it and sticks in writeVideo
    c->stall.waitEntered();
    CHECK(runFrame(r, f, 20000) == 2);   // committed audio the stuck writer will not free
    std::vector<int16_t> a = silence(40000);
    r.onAudio(a.data(), 40000);          // does not fit: waits for the writer, then gives up
    CHECK(!r.active());
    CloseResult fail;
    CHECK(r.takeFailure(fail));
    CHECK(fail.error == "The encoder stopped responding");
    CHECK(c->aborts == 1);
    CHECK(!r.stop().ok);
}

// The audio of later frames reaches the encoder after the picture of an earlier one, however long open() took (the core ran on).
bool audioNeverAheadOfVideo(const std::vector<Event>& events, size_t perFrame)
{
    uint64_t audioEnd = 0;
    for (const Event& e : events) {
        if (e.kind == 'A') {
            audioEnd = e.value;
        } else if (audioEnd > e.value * perFrame) {
            std::printf("audio up to %llu was written before video frame %llu\n", (unsigned long long)audioEnd,
                        (unsigned long long)e.value);
            return false;
        }
    }
    return true;
}

void audioFollowsItsVideoGame()
{
    auto c = std::make_shared<Capture>();
    c->gate.close();   // open() blocks: the core runs ahead meanwhile
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 1);
    CHECK(runFrame(r, f) == 1);
    c->gate.waitEntered();
    for (int i = 2; i <= 5; ++i) CHECK(runFrame(r, f) == uint64_t(i));
    c->gate.release();
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 5);
    CHECK(c->audioFrames == 5 * 800);   // none of it lost: the rest goes out at the end
    CHECK(audioNeverAheadOfVideo(c->events, 800));
}

// A windowed recording with an encoder slower than the game (here: one picture per three frames made): pictures are dropped and
// counted, the recording goes on, and no audio is lost.  Holding audio back for its picture must not let the unwritten audio
// outgrow the ring, which would end the recording as a stall.
void slowEncoderDropsPicturesNotTheRecording()
{
    auto c = std::make_shared<Capture>();
    c->useTokens = true;
    Recorder r;
    CHECK(startWith(r, c, params()));
    vj::Frame f = makeFrame(4, 4, 3);
    for (int i = 1; i <= 300; ++i) {
        runFrame(r, f);
        if (i % 3 == 0) {
            size_t before;
            {
                std::lock_guard<std::mutex> lk(c->m);
                before = c->video.size();
            }
            c->giveToken();
            for (int spin = 0; spin < 20000; ++spin) {   // (the writer is busy with the previous picture: wait for the new one)
                bool done;
                {
                    std::lock_guard<std::mutex> lk(c->m);
                    done = c->video.size() > before || !r.active();
                }
                if (done) break;
                std::this_thread::sleep_for(std::chrono::microseconds(200));   // not under c->m: the writer needs it to store the picture
            }
        }
        if (!r.active()) break;
    }
    CHECK(r.active());
    c->useTokens = false;
    c->giveToken();
    CloseResult res = r.stop();
    CHECK(res.ok);
    CHECK(r.stats().droppedFrames > 0);
    CHECK(c->audioFrames == 300 * 800);
    for (size_t i = 1; i < c->video.size(); ++i)
        CHECK(c->video[i].frame > c->video[i - 1].frame);
}

void audioFollowsItsVideoShader()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 4;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    vj::Frame none;
    for (int i = 1; i <= 5; ++i) CHECK(runFrame(r, none) == uint64_t(i));
    uint32_t px[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    c->gate.close();
    r.pushShaderFrame(1, px, 4, 2);   // the first picture opens the backend, which takes a while
    c->gate.waitEntered();
    for (uint64_t n = 2; n <= 5; ++n) r.pushShaderFrame(n, px, 4, 2);
    c->gate.release();
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 5);
    CHECK(c->audioFrames == 5 * 800);
    CHECK(audioNeverAheadOfVideo(c->events, 800));
}

// A still picture publishes no new one: the numbers after the last pushed picture still have their audio, so the last picture is
// held through them (the encoder repeats a frame only up to the next one).
void shaderTailHeldToTheAudio()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 4;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    vj::Frame none;
    for (int i = 1; i <= 5; ++i) CHECK(runFrame(r, none) == uint64_t(i));
    uint32_t px1[8], px2[8];
    for (uint32_t i = 0; i < 8; ++i) {
        px1[i] = 10 + i;
        px2[i] = 20 + i;
    }
    r.pushShaderFrame(1, px1, 4, 2);
    r.pushShaderFrame(2, px2, 4, 2);
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 3);
    if (c->video.size() == 3) {
        CHECK(c->video[2].frame == 5);
        CHECK(c->video[2].ptsNs == std::llround(4 * 1e9 / 60.0));
        CHECK(c->video[2].px == std::vector<uint32_t>(px2, px2 + 8));   // the newest picture, never an older one
    }
    CHECK(c->audioFrames == 5 * 800);
    CHECK(r.stats().videoFrames == 3);
}

// A picture whose source turned out to be corrupt (glUnmapBuffer returned GL_FALSE) is not recorded; it is a gap.
struct ValidCtx {
    int calls = 0;
    bool result = true;
};
static bool validCb(void* p)
{
    ValidCtx* v = static_cast<ValidCtx*>(p);
    ++v->calls;
    return v->result;
}

void shaderFrameFailingValidationIsDropped()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 4;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    vj::Frame none;
    for (int i = 1; i <= 3; ++i) CHECK(runFrame(r, none) == uint64_t(i));
    uint32_t px[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    ValidCtx ok, bad{0, false}, ignored;
    CHECK(r.pushShaderFrame(1, px, 4, 2, validCb, &ok));
    CHECK(!r.pushShaderFrame(2, px, 4, 2, validCb, &bad));
    CHECK(r.pushShaderFrame(3, px, 4, 2, validCb, &ok));
    CHECK(!r.pushShaderFrame(0, px, 4, 2, validCb, &ignored));   // not a frame: the pixels are not read, nothing to check
    CHECK(!r.pushShaderFrame(9, px, 4, 2, validCb, &ignored));   // not assigned yet
    CHECK(ok.calls == 2 && bad.calls == 1 && ignored.calls == 0);
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 2 && c->video[0].frame == 1 && c->video[1].frame == 3);
    CHECK(r.stats().droppedFrames == 0);   // the shader capture counts a lost picture itself: not the Recorder's drop
}

// While a game recording runs the core must render every frame (a fast-forward step runs several); a shader or idle recorder
// does not ask for that.
void wantsEveryPictureOnlyForGame()
{
    auto c = std::make_shared<Capture>();
    Recorder r;
    CHECK(!r.wantsEveryPicture());
    CHECK(startWith(r, c, params()));
    CHECK(r.wantsEveryPicture());
    CHECK(r.stop().ok);
    CHECK(!r.wantsEveryPicture());
    StartParams sp = params();
    sp.source = Source::Shader;
    sp.shaderWidth = 4;
    sp.shaderHeight = 2;
    CHECK(startWith(r, c, sp));
    CHECK(!r.wantsEveryPicture());
    CHECK(r.stop().ok);
}

void nullBackendHash()
{
    Format f;
    f.width = 2;
    f.height = 1;
    f.fps = 60;
    f.sampleRate = 48000;
    auto run = [&](uint32_t first) {
        std::unique_ptr<RecordBackend> b = makeNullBackend();
        CHECK(std::string(b->id()) == "null");
        std::string err;
        CHECK(b->open(f, g_preset, "ignored", err));
        uint32_t px[2] = {first, 2};
        CHECK(b->writeVideo({1, 0, px}));
        int16_t pcm[4] = {1, -2, 3, -4};
        CHECK(b->writeAudio({0, pcm, 2}));
        CloseResult r = b->close();
        CHECK(r.ok);
        return r.detail;
    };
    std::string a = run(0xFF000001u), b = run(1u);
    CHECK(a == b);
    CHECK(a.compare(0, 20, "video=1 audio=2 vhas") == 0);
    // FNV-1a over {01 00 00 00, 02 00 00 00}
    uint32_t h = 2166136261u;
    const unsigned char bytes[8] = {1, 0, 0, 0, 2, 0, 0, 0};
    for (unsigned char byte : bytes)
        h = (h ^ byte) * 16777619u;
    char want[16];
    std::snprintf(want, sizeof want, "vhash=%08x", h);
    CHECK(a.find(want) != std::string::npos);
    uint32_t ah = 2166136261u;
    const unsigned char pcmBytes[8] = {1, 0, 0xFE, 0xFF, 3, 0, 0xFC, 0xFF};
    for (unsigned char byte : pcmBytes)
        ah = (ah ^ byte) * 16777619u;
    std::snprintf(want, sizeof want, "ahash=%08x", ah);
    CHECK(a.find(want) != std::string::npos);
    uint32_t other = 0xFF000003u;
    std::unique_ptr<RecordBackend> d = makeNullBackend();
    std::string err;
    CHECK(d->open(f, g_preset, "", err));
    uint32_t px[2] = {other, 2};
    CHECK(d->writeVideo({1, 0, px}));
    CHECK(d->close().detail != a);    // different pixels hash differently
}

}  // namespace

int main()
{
    startStopCounts();
    pauseClosesTimeline();
    doublePressPause();
    repeatFrameResendsPixels();
    sizeChangeIsScaled();
    dropWhenFull();
    blockWhenFullNeverDrops();
    backendFailureStops();
    stopBeforeFirstFrame();
    zeroSizedFramesAreNotFrames();
    stopTwiceAndRestart();
    stopWhileWriterBlocked();
    destructorWhileActive();
    audioOverflowFails();
    stalledEncoderIsReported();
    stopAbortsAStuckBackend();
    shaderFramesArriveByNumber();
    shaderFramesOutOfPausedRangeDropped();
    headlessStalledEncoderVideo();
    headlessStalledEncoderAudio();
    audioFollowsItsVideoGame();
    slowEncoderDropsPicturesNotTheRecording();
    audioFollowsItsVideoShader();
    shaderTailHeldToTheAudio();
    shaderFrameFailingValidationIsDropped();
    wantsEveryPictureOnlyForGame();
    nullBackendHash();
    if (g_failures) {
        std::printf("FAIL %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("PASS record_recorder\n");
    return 0;
}
