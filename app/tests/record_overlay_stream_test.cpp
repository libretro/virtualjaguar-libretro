// Overlays on a stream (#1272): the pictures the stream backend sends to ffmpeg are the composited ones, scaled by the stream's own step.
// A fake ffmpeg collects what is written to it (MKV with raw BGRx pictures, MkvStream); the overlay's opaque magenta background is a run of
// FF 00 FF 00 words in the first row, which the game's noise never makes.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame.h"
#include "record/backend_stream.h"
#include "record/overlay_engine.h"
#include "record/record_presets.h"
#include "record/recorder.h"
#include "record/stream_args.h"
#include "record/stream_config.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

struct Sink {
    std::mutex m;
    std::vector<unsigned char> bytes;
};

class CaptureLink : public StreamLink {
public:
    explicit CaptureLink(std::shared_ptr<Sink> s) : s_(std::move(s)) {}
    bool start(std::string&) override { return true; }
    bool write(const void* d, size_t n) override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        s_->bytes.insert(s_->bytes.end(), static_cast<const unsigned char*>(d), static_cast<const unsigned char*>(d) + n);
        return true;
    }
    bool exited(int& code) override
    {
        code = 0;
        return false;
    }
    void closeInput() override {}
    bool finish(int, int& code) override
    {
        code = 0;
        return true;
    }
    void abort() override {}
    void release() override {}
    std::string stderrTail() override { return std::string(); }

private:
    std::shared_ptr<Sink> s_;
};

static bool hasRun(const std::vector<unsigned char>& b, size_t pixels)
{
    // `pixels` words of magenta (B G R X = FF 00 FF 00) in a row
    size_t run = 0;
    for (size_t i = 0; i + 3 < b.size(); i += 1) {
        if (b[i] == 0xFF && b[i + 1] == 0x00 && b[i + 2] == 0xFF && b[i + 3] == 0x00) {
            // count consecutive words from here, 4 bytes apart
            size_t j = i, n = 0;
            while (j + 3 < b.size() && b[j] == 0xFF && b[j + 1] == 0x00 && b[j + 2] == 0xFF && b[j + 3] == 0x00) {
                ++n;
                j += 4;
            }
            run = std::max(run, n);
            i = j;
        }
    }
    return run >= pixels;
}

static size_t streamRun(bool withOverlay, unsigned& outW, unsigned& outH)
{
    const unsigned W = 64, H = 48;
    auto sink = std::make_shared<Sink>();
    StreamBackendConfig bc;
    bc.status = std::make_shared<StreamStatus>();
    bc.key = "KEYKEY";
    bc.settings = defaultStreamSettings();
    bc.settings.server = "rtmp://127.0.0.1:1/live";
    bc.settings.fps = 30;
    ReconnectConfig rc;
    auto backend = makeStreamBackendWith(bc, [sink](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new CaptureLink(sink)); }, rc, false);

    std::shared_ptr<FrameOverlay> ov;
    if (withOverlay) {
        EngineConfig cfg;
        OverlayItem t;
        t.text = "F${frame}";
        t.anchor = Anchor::TopLeft;
        t.offsetX = 0;
        t.offsetY = 0;
        t.size = 10;
        t.padding = 4;
        t.background = 0xFFFF00FFu;
        cfg.set.items = {t};
        const StreamSettings ss = bc.settings;
        cfg.scaleRule = [ss](unsigned w, unsigned h) {
            Format f;
            f.width = w;
            f.height = h;
            return streamScale(ss, f);
        };
        auto e = std::make_shared<OverlayEngine>(cfg);
        e->prepare();
        ov = e;
    }
    Preset preset;
    Recorder r(std::chrono::seconds(20));
    StartParams sp;
    sp.fps = 30;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.blockWhenFull = false;
    sp.path = "stream";
    sp.overlay = ov;
    std::string err;
    if (!r.start(std::move(backend), preset, sp, err)) {
        std::printf("start failed: %s\n", err.c_str());
        ++g_failures;
        return 0;
    }
    vj::Frame fr;
    fr.width = W;
    fr.height = H;
    fr.pixels.resize(size_t(W) * H);
    unsigned seed = 5;
    for (int i = 0; i < 45; ++i) {   // 1.5 s of game at its own speed
        for (uint32_t& p : fr.pixels) {
            seed = seed * 1664525u + 1013904223u;
            p = (seed >> 8) & 0x00FFFFFFu;
        }
        std::vector<int16_t> a(1600 * 2, 1);
        r.onAudio(a.data(), 1600);
        r.onFrameEnd(fr, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    r.stop();
    std::lock_guard<std::mutex> lk(sink->m);
    outW = W;
    outH = H;
    size_t best = 0;
    for (size_t want : {32u, 64u, 128u, 256u, 512u})
        if (hasRun(sink->bytes, want)) best = want;
    return best;
}

int main()
{
    unsigned w = 0, h = 0;
    const size_t off = streamRun(false, w, h);
    const size_t on = streamRun(true, w, h);
    CHECK(off == 0);
    CHECK(on >= 64);   // the overlay's row of magenta reached the encoder (the stream's scale makes the picture many times wider than the game's 64)
    if (g_failures) {
        std::printf("%d check(s) failed (run without overlay %zu, with %zu)\n", g_failures, off, on);
        return 1;
    }
    std::printf("record_overlay_stream: all checks passed (a run of %zu magenta pixels reached the stream)\n", on);
    return 0;
}
