// Overlays through a real ffmpeg (#1272).  Skips (77) without ffmpeg, and on Windows (it runs ffmpeg through the shell to decode).
//
//   1. The whole-step upscale in the writer equals ffmpeg's own nearest-neighbour scale: the same pictures recorded losslessly with the
//      encoder scaling (no overlay) and with an overlay that has nothing to draw (the writer scaling), decoded to the same bytes.
//   2. A text item and an image item on the same recording: every pixel outside their rectangles is the game's, the text's background corner
//      is its colour, and the pixels inside the image are the exact blend of the image over the game's pixel.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "frame.h"
#include "record/backend_ffmpeg.h"
#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/overlay_engine.h"
#include "record/recorder.h"
#include "record/record_presets.h"
#include "record_overlay_testutil.h"
#include "record_test_dir.h"

using namespace vj::rec;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static const unsigned W = 64, H = 48, K = 3, N = 6;

static std::vector<vj::Frame> sourceFrames()
{
    std::vector<vj::Frame> v;
    unsigned seed = 99;
    for (unsigned f = 0; f < N; ++f) {
        vj::Frame fr;
        fr.width = W;
        fr.height = H;
        fr.pixels.resize(size_t(W) * H);
        for (uint32_t& p : fr.pixels) {
            seed = seed * 1664525u + 1013904223u;
            p = (seed >> 8) & 0x00FFFFFFu;
        }
        v.push_back(std::move(fr));
    }
    return v;
}

static Preset scaledLossless()
{
    Preset p;
    for (const Preset& b : builtinPresets())
        if (b.name == "Lossless (FFV1 + FLAC, MKV)") p = b;
    p.scaleMultiple = int(K);
    return p;
}

static bool record(const FfmpegInfo& info, const Preset& preset, std::shared_ptr<FrameOverlay> ov, const std::vector<vj::Frame>& frames, const std::string& path)
{
    Recorder r(std::chrono::seconds(60));
    StartParams sp;
    sp.fps = 60;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.blockWhenFull = true;
    sp.path = path;
    sp.overlay = std::move(ov);
    std::string err;
    if (!r.start(makeFfmpegBackend(info), preset, sp, err)) {
        std::printf("start failed: %s\n", err.c_str());
        return false;
    }
    std::vector<int16_t> audio(800 * 2, 5);
    for (const vj::Frame& f : frames) {
        r.onAudio(audio.data(), 800);
        r.onFrameEnd(f, false);
    }
    const CloseResult res = r.stop();
    if (!res.ok) std::printf("record failed: %s %s\n", res.error.c_str(), res.detail.c_str());
    return res.ok;
}

// The video of `path` as BGR0 frames, each w * h 32-bit words with the X byte cleared (empty on failure).
static std::vector<std::vector<uint32_t>> decode(const std::string& ffmpeg, const std::string& path, unsigned w, unsigned h)
{
    const std::string raw = path + ".raw";
    const std::string cmd = "\"" + ffmpeg + "\" -v error -y -i \"" + path + "\" -map 0:v -fps_mode passthrough -f rawvideo -pix_fmt bgr0 \"" + raw + "\"";
    std::vector<std::vector<uint32_t>> out;
    if (std::system(cmd.c_str()) != 0) return out;
    std::ifstream f(raw, std::ios::binary);
    std::vector<uint32_t> fr(size_t(w) * h);
    while (f.read(reinterpret_cast<char*>(fr.data()), std::streamsize(fr.size() * 4))) {
        for (uint32_t& p : fr) p &= 0x00FFFFFFu;   // (little endian: B G R 0 is 0x00RRGGBB)
        out.push_back(fr);
    }
    return out;
}

static std::vector<uint32_t> replicated(const vj::Frame& f, unsigned k)
{
    std::vector<uint32_t> o(size_t(f.width) * k * f.height * k);
    for (unsigned y = 0; y < f.height * k; ++y)
        for (unsigned x = 0; x < f.width * k; ++x) o[size_t(y) * f.width * k + x] = f.pixels[size_t(y / k) * f.width + x / k] & 0x00FFFFFFu;
    return o;
}

int main()
{
#ifdef _WIN32
    std::printf("SKIP: decodes through the shell (POSIX only)\n");
    return 77;
#else
    const std::string ffmpeg = findFfmpeg("", "", ffmpegSearchDirs());
    FfmpegInfo info;
    if (ffmpeg.empty() || !probeFfmpeg(ffmpeg, info) || info.tooOld) {
        std::printf("SKIP: no usable ffmpeg\n");
        return 77;
    }
    const fs::path dir = vj::rectest::makeTestDir("ovl_ffmpeg");
    const std::vector<vj::Frame> frames = sourceFrames();
    const Preset preset = scaledLossless();

    // 1. the encoder's scale vs the writer's
    const std::string a = (dir / "enc.mkv").string(), b = (dir / "wri.mkv").string();
    CHECK(record(info, preset, nullptr, frames, a));
    EngineConfig empty;
    empty.scaleRule = [&](unsigned, unsigned h) { return presetScale(preset, h); };
    CHECK(record(info, preset, std::make_shared<OverlayEngine>(empty), frames, b));
    const auto da = decode(ffmpeg, a, W * K, H * K), db = decode(ffmpeg, b, W * K, H * K);
    CHECK(da.size() == N && db.size() == N);
    CHECK(da == db);
    for (size_t i = 0; i < da.size() && i < N; ++i) CHECK(da[i] == replicated(frames[i], K));   // and both are plain replication

    // 2. a text item and an image item
    std::vector<uint32_t> green(8 * 8, 0x8000FF00u);   // 50% green
    {
        const std::string png = makePng(8, 8, green);
        std::ofstream f(dir / "g.png", std::ios::binary);
        f.write(png.data(), std::streamsize(png.size()));
    }
    OverlaySet set;
    OverlayItem t;
    t.text = "F${frame}";
    t.anchor = Anchor::TopLeft;
    t.offsetX = 0;
    t.offsetY = 0;
    t.size = 12;
    t.padding = 4;
    t.background = 0xFFFF00FFu;
    OverlayItem im;
    im.kind = OverlayKind::Image;
    im.image = (dir / "g.png").string();
    im.anchor = Anchor::BottomRight;
    im.offsetX = 5;
    im.offsetY = 5;
    im.size = 20;   // of the output's height
    im.padding = 0;
    im.background = 0;
    set.items = {t, im};
    EngineConfig cfg;
    cfg.set = set;
    cfg.scaleRule = empty.scaleRule;
    auto eng = std::make_shared<OverlayEngine>(cfg);
    CHECK(eng->prepare().empty());
    const std::string c = (dir / "ovl.mkv").string();
    CHECK(record(info, preset, eng, frames, c));
    const auto dc = decode(ffmpeg, c, W * K, H * K);
    CHECK(dc.size() == N);
    const int OW = int(W * K), OH = int(H * K);
    const int ih = percentPx(20, OH), iw = ih;   // the image is square
    const Rect imgRect = placeItem(Anchor::BottomRight, 5, 5, iw, ih, OW, OH);
    int textChanged = 0;
    for (size_t f = 0; f < dc.size() && f < N; ++f) {
        const std::vector<uint32_t> clean = replicated(frames[f], K);
        CHECK(dc[f][0] == 0x00FF00FFu);   // the text's background, in its top left corner
        int outsideBad = 0;
        for (int y = 0; y < OH; ++y)
            for (int x = 0; x < OW; ++x) {
                const uint32_t got = dc[f][size_t(y) * size_t(OW) + size_t(x)], want = clean[size_t(y) * size_t(OW) + size_t(x)];
                const bool inImg = x >= imgRect.x && x < imgRect.x + imgRect.w && y >= imgRect.y && y < imgRect.y + imgRect.h;
                const bool inTextArea = x < OW / 2 && y < OH / 3;   // the text item is well inside this
                if (inImg) {
                    // 50% green (alpha 128, straight) over the game's pixel: the exact integer blend.
                    uint32_t exp = 0;
                    for (int sh = 0; sh <= 16; sh += 8) {
                        const uint32_t sc = sh == 8 ? 255u : 0u, dcc = (want >> sh) & 255u;
                        exp |= ((sc * 128u + dcc * 127u + 127u) / 255u) << sh;
                    }
                    if (got != exp) ++outsideBad;
                } else if (!inTextArea && got != want) {
                    ++outsideBad;
                } else if (inTextArea && got != want) {
                    ++textChanged;
                }
            }
        CHECK(outsideBad == 0);
    }
    CHECK(textChanged > 100);
    // the text shows the frame number: its rectangle differs between frames
    {
        int diff = 0;
        for (int y = 0; y < OH / 3; ++y)
            for (int x = 0; x < OW / 2; ++x) diff += dc[0][size_t(y) * size_t(OW) + size_t(x)] != dc[N - 1][size_t(y) * size_t(OW) + size_t(x)];
        CHECK(diff > 0);
    }
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_overlay_ffmpeg: all checks passed (ffmpeg %s)\n", info.version.text.c_str());
    return 0;
#endif
}
