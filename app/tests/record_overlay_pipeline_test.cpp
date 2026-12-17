// Overlays in the Recorder (#1272): what the writer thread hands the backend.  A backend that keeps every packet; the engine is the real
// one.  Run with --bench to measure the writer thread's cost per picture (prints numbers, asserts nothing).
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame.h"
#include "record/overlay_engine.h"
#include "record/record_backend.h"
#include "record/recorder.h"

namespace vj::rec {
struct Preset {};
}  // namespace vj::rec

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

namespace {

struct Packet {
    uint64_t frame;
    int64_t ptsNs;
    std::vector<uint32_t> px;
};
struct Capture {
    std::mutex m;
    Format fmt;
    int opens = 0;
    std::vector<Packet> video;
    std::atomic<int> usPerWrite{0};   // a slow encoder, for the bench
};

class TestBackend : public RecordBackend {
public:
    explicit TestBackend(std::shared_ptr<Capture> c) : c_(std::move(c)) {}
    const char* id() const override { return "test"; }
    bool open(const Format& f, const Preset&, const std::string&, std::string&) override
    {
        std::lock_guard<std::mutex> lk(c_->m);
        ++c_->opens;
        c_->fmt = f;
        return true;
    }
    void abort() override {}
    bool writeVideo(const VideoPacket& v) override
    {
        if (c_->usPerWrite.load()) std::this_thread::sleep_for(std::chrono::microseconds(c_->usPerWrite.load()));
        std::lock_guard<std::mutex> lk(c_->m);
        c_->video.push_back({v.frame, v.ptsNs, std::vector<uint32_t>(v.pixels, v.pixels + size_t(c_->fmt.width) * c_->fmt.height)});
        return true;
    }
    bool writeAudio(const AudioPacket&) override { return true; }
    CloseResult close() override { return CloseResult(); }

private:
    std::shared_ptr<Capture> c_;
};

Preset g_preset;

vj::Frame makeFrame(unsigned w, unsigned h, uint32_t seed)
{
    vj::Frame f;
    f.width = w;
    f.height = h;
    f.pixels.resize(size_t(w) * h);
    for (size_t i = 0; i < f.pixels.size(); ++i) f.pixels[i] = ((seed * 977u + uint32_t(i) * 31u) & 0x00FFFFFFu);
    return f;
}

uint64_t runFrame(Recorder& r, const vj::Frame& f, bool repeat = false)
{
    std::vector<int16_t> a(800 * 2, 3);
    r.onAudio(a.data(), 800);
    return r.onFrameEnd(f, repeat);
}

StartParams params(std::shared_ptr<FrameOverlay> ov, bool block = true)
{
    StartParams sp;
    sp.fps = 60;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.blockWhenFull = block;
    sp.path = "t.mkv";
    sp.overlay = std::move(ov);
    return sp;
}

OverlayItem textItem(const char* text, Anchor a = Anchor::TopLeft)
{
    OverlayItem t;
    t.text = text;
    t.anchor = a;
    t.offsetX = 0;
    t.offsetY = 0;
    t.size = 15;
    t.padding = 0;
    t.color = 0xFFFFFFFFu;
    t.background = 0xFF000000u;
    return t;
}

std::shared_ptr<OverlayEngine> engineOf(std::vector<OverlayItem> items, unsigned k = 1)
{
    EngineConfig c;
    c.set.items = std::move(items);
    c.scaleRule = [k](unsigned, unsigned) { return k; };
    auto e = std::make_shared<OverlayEngine>(c);
    e->prepare();
    return e;
}

std::vector<uint32_t> replicate(const vj::Frame& f, unsigned k)
{
    std::vector<uint32_t> o(size_t(f.width) * k * f.height * k);
    for (unsigned y = 0; y < f.height * k; ++y)
        for (unsigned x = 0; x < f.width * k; ++x) o[size_t(y) * f.width * k + x] = f.pixels[size_t(y / k) * f.width + x / k];
    return o;
}

// Overlays with nothing to draw change nothing but the size the encoder is told (and nothing at all at scale 1).
void emptyOverlayChangesNothing()
{
    for (unsigned k : {1u, 3u}) {
        auto cOff = std::make_shared<Capture>(), cOn = std::make_shared<Capture>();
        std::vector<vj::Frame> frames;
        for (uint32_t i = 0; i < 6; ++i) frames.push_back(makeFrame(8, 6, i + 1));
        for (int pass = 0; pass < 2; ++pass) {
            auto c = pass ? cOn : cOff;
            Recorder r;
            std::string err;
            CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, params(pass ? engineOf({}, k) : nullptr), err));
            for (size_t i = 0; i < frames.size(); ++i) {
                runFrame(r, frames[i]);
                if (i == 2) runFrame(r, frames[i], true);   // a repeated picture
            }
            CHECK(r.stop().ok);
        }
        CHECK(cOff->video.size() == 7 && cOn->video.size() == 7);
        CHECK(!cOff->fmt.prescaled && cOn->fmt.prescaled && cOn->fmt.width == 8 * k && cOn->fmt.height == 6 * k);
        for (size_t i = 0; i < cOff->video.size() && i < cOn->video.size(); ++i) {
            CHECK(cOff->video[i].frame == cOn->video[i].frame && cOff->video[i].ptsNs == cOn->video[i].ptsNs);
            const vj::Frame& f = frames[i <= 2 ? i : i == 3 ? 2 : i - 1];
            CHECK(cOn->video[i].px == replicate(f, k));
            if (k == 1) CHECK(cOn->video[i].px == cOff->video[i].px);
        }
    }
}

void itemsDrawOnlyInsideTheirRects()
{
    const unsigned W = 40, H = 30, K = 4;
    auto c = std::make_shared<Capture>();
    auto eng = engineOf({textItem("F${frame}"), textItem("${time.ms}", Anchor::BottomRight)}, K);
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, params(eng), err));
    std::vector<vj::Frame> frames;
    for (uint32_t i = 0; i < 12; ++i) frames.push_back(makeFrame(W, H, i + 1));
    for (size_t i = 0; i < frames.size(); ++i) {
        runFrame(r, frames[i]);
        if (i % 4 == 3) runFrame(r, frames[i], true);
    }
    CHECK(r.stop().ok);
    CHECK(c->fmt.width == W * K && c->fmt.height == H * K && c->fmt.prescaled);
    CHECK(c->video.size() == 15);
    std::vector<uint32_t> prevCorner;
    int cornerChanges = 0;
    for (size_t i = 0; i < c->video.size(); ++i) {
        const Packet& p = c->video[i];
        CHECK(p.frame == i + 1 && p.ptsNs == std::llround(double(i) * 1e9 / 60.0));
        // Find the frame it is from: the repeats are at 4, 9, 14; the picture under the overlay is the source frame's replicate.
        const size_t src = i - (i >= 4) - (i >= 9) - (i >= 14);
        const std::vector<uint32_t> clean = replicate(frames[src], K);
        size_t differing = 0;
        for (unsigned y = 0; y < H * K; ++y)
            for (unsigned x = 0; x < W * K; ++x)
                if (p.px[size_t(y) * W * K + x] != clean[size_t(y) * W * K + x]) {
                    ++differing;
                }
        CHECK(differing > 50);
        // every changed pixel is inside one of two blocks: a text line at the top left or one at the bottom right
        bool ok = true;
        for (unsigned y = 0; y < H * K && ok; ++y)
            for (unsigned x = 0; x < W * K; ++x) {
                if (p.px[size_t(y) * W * K + x] == clean[size_t(y) * W * K + x]) continue;
                const bool tl = x < 110 && y < 30, br = x >= 20 && y >= H * K - 30;
                if (!tl && !br) {
                    ok = false;
                    break;
                }
            }
        CHECK(ok);
        // the text shows the frame number, so successive pictures differ in the corner even when the game's pixels repeat
        std::vector<uint32_t> corner;
        for (unsigned y = 0; y < 16; ++y)
            for (unsigned x = 0; x < 30; ++x) corner.push_back(p.px[size_t(y) * W * K + x]);
        if (!prevCorner.empty() && corner != prevCorner) ++cornerChanges;
        prevCorner = corner;
    }
    CHECK(cornerChanges >= 14);
}

void shaderSourceIsUpscaledLikeTheGame()
{
    auto c = std::make_shared<Capture>();
    auto eng = engineOf({textItem("${frame}")}, 5);   // a shader picture gets the same whole step before compositing, so the encoder never scales the overlay (a smooth preset would blur it)
    Recorder r;
    StartParams sp = params(eng);
    sp.source = Source::Shader;
    sp.shaderWidth = 64;
    sp.shaderHeight = 48;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, sp, err));
    vj::Frame ignored = makeFrame(9, 9, 1);
    runFrame(r, ignored);
    runFrame(r, ignored);
    const vj::Frame sh = makeFrame(64, 48, 7);
    r.pushShaderFrame(1, sh.pixels.data(), 64, 48);
    r.pushShaderFrame(2, sh.pixels.data(), 64, 48);
    CHECK(r.stop().ok);
    CHECK(c->fmt.width == 64 * 5 && c->fmt.height == 48 * 5 && c->fmt.prescaled);
    CHECK(c->video.size() == 2);
    if (c->video.size() == 2) {
        CHECK(c->video[0].px.size() == size_t(320) * 240 && c->video[0].px != c->video[1].px);   // the overlay's frame number differs
        // the picture under the overlay is the shader picture replicated 5x
        size_t same = 0;
        for (size_t i = 0; i < c->video[0].px.size(); ++i) same += c->video[0].px[i] == sh.pixels[size_t(i / 320 / 5) * 64 + (i % 320) / 5];
        CHECK(same > c->video[0].px.size() * 9 / 10);
    }
}

struct Throws : FrameOverlay {
    int calls = 0;
    unsigned scaleFor(unsigned, unsigned) override { return 2; }
    void compose(uint32_t*, const uint32_t*, unsigned, unsigned, const FrameInfo&) override
    {
        if (++calls == 3) throw std::bad_alloc();
    }
};

void anOverlayThatThrowsIsDropped()
{
    auto c = std::make_shared<Capture>();
    auto t = std::make_shared<Throws>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, params(t), err));
    std::vector<vj::Frame> frames;
    for (uint32_t i = 0; i < 6; ++i) frames.push_back(makeFrame(4, 4, i + 1));
    for (const vj::Frame& f : frames) runFrame(r, f);
    CHECK(r.stop().ok);
    CHECK(c->video.size() == 6 && t->calls == 3);   // not called again after it failed
    for (size_t i = 0; i < c->video.size(); ++i) CHECK(c->video[i].px == replicate(frames[i], 2));
}

void sizeChangeKeepsTheFormat()
{
    auto c = std::make_shared<Capture>();
    auto eng = engineOf({textItem("${frame}")}, 2);
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, params(eng), err));
    runFrame(r, makeFrame(16, 12, 1));
    runFrame(r, makeFrame(20, 10, 2));   // another size: scaled to the first, then by the step
    runFrame(r, makeFrame(16, 12, 3));
    CHECK(r.stop().ok);
    CHECK(c->fmt.width == 32 && c->fmt.height == 24 && c->video.size() == 3);
    CHECK(r.sizeChanged());
}

// The step is lowered until the picture is within the output limits.
void hugeStepIsLowered()
{
    auto c = std::make_shared<Capture>();
    auto eng = engineOf({}, 100);
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(c), g_preset, params(eng), err));
    runFrame(r, makeFrame(326, 240, 1));
    CHECK(r.stop().ok);
    CHECK(c->fmt.width <= kOverlayMaxOutputSide && c->fmt.height <= kOverlayMaxOutputSide &&
          uint64_t(c->fmt.width) * c->fmt.height <= kOverlayMaxOutputPixels && c->fmt.width % 326 == 0 && c->fmt.width / 326 == c->fmt.height / 240);
}

// Writer-thread cost per picture, 4x upscale of a Jaguar picture, 0 / 1 / 8 items, and the drops at 60 fps with the producer paced in real time.
void bench()
{
    static constexpr unsigned W = 326, H = 240, K = 4;   // static: MSVC (C3493) wants a capture for a local used in the captureless lambda below, constexpr or not
    for (int items : {0, 1, 8}) {
        std::vector<OverlayItem> v;
        for (int i = 0; i < items; ++i) {
            OverlayItem t = textItem("fps ${fps}  frame ${frame}  ${time.ms}\nline two ${dropped}", Anchor(i % 9));
            t.size = 6;
            t.background = 0x80000000u;
            v.push_back(t);
        }
        EngineConfig cfg;
        cfg.set.items = v;
        cfg.scaleRule = [](unsigned, unsigned) { return K; };
        auto eng = std::make_shared<OverlayEngine>(cfg);
        eng->prepare();
        auto c = std::make_shared<Capture>();
        Recorder r(std::chrono::seconds(20));
        std::string err;
        r.start(std::make_unique<TestBackend>(c), g_preset, params(items ? std::shared_ptr<FrameOverlay>(eng) : nullptr, false), err);
        const vj::Frame f = makeFrame(W, H, 5);
        const int N = 600;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < N; ++i) {
            const auto due = t0 + std::chrono::microseconds(int64_t(double(i) * 1e6 / 60.0));
            std::this_thread::sleep_until(due);
            runFrame(r, f);
        }
        const Stats st = r.stats();
        CHECK(r.stop().ok);
        const OverlayEngine::Cost cost = eng->cost();
        std::printf("bench %d items: %zu pictures recorded, %llu dropped, compose avg %.1f us max %.1f us over %llu pictures\n", items, c->video.size(),
                    (unsigned long long)st.droppedFrames, cost.avgUs, cost.maxUs, (unsigned long long)cost.frames);
    }
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        bench();
        return g_failures ? 1 : 0;
    }
    emptyOverlayChangesNothing();
    itemsDrawOnlyInsideTheirRects();
    shaderSourceIsUpscaledLikeTheGame();
    anOverlayThatThrowsIsDropped();
    sizeChangeKeepsTheFormat();
    hugeStepIsLowered();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_overlay_pipeline_unit: all checks passed\n");
    return 0;
}
