// Shaders on existing recordings (#1274), the GL half, on a hidden GL 3.3 context (as record_shader_capture does): the real ExportShaderHost
// (a ShaderChain of its own, the #1269 read-back) driven by this thread as both the worker and the GL thread.
//
//   gl      a pass-through shader at 1x gives every picture back pixel-equal and in order; a frame-count shader proves the order and that
//           the counter starts at 1; the number of pictures out equals the number in; a lane whose shader does not exist fails with the
//           reason; and the throughput of a 320x240 input through a bundled CRT shader at 4x is printed (no timing is asserted).
//   export  the --export-shader path against a real ffmpeg: `export DIR SHADER ENCODER SIZE FILE...` runs runExportCli with this host and
//           prints its report (record_export_shader_e2e.py checks the files).
//
// Exit 77 and a "SKIP: " line without a GL 3.3 context, without the librashader runtime, or without ffmpeg (export).
#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "gl_context.h"
#include "record/export_cli.h"
#include "record/export_shader_gl.h"
#include "record/record_presets.h"
#include "shaders.h"
#include "software_gl.h"

using namespace vj::rec;
using vj::Config;
using vj::ShaderChain;
using Clock = std::chrono::steady_clock;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

static double secondsSince(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

// A picture whose every pixel is different (and different from the other pictures): any mix-up of pictures, rows or columns shows.
static std::vector<uint32_t> makePicture(unsigned w, unsigned h, unsigned seed)
{
    std::vector<uint32_t> p(size_t(w) * h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const uint32_t r = (x * 5 + seed * 37) & 255, g = (y * 7 + seed * 11) & 255, b = ((x ^ y) * 3 + seed * 101) & 255;
            p[size_t(y) * w + x] = b | (g << 8) | (r << 16);   // bgr0: blue is the first byte
        }
    return p;
}

// Runs the pictures through a lane of `host`, driving the pump from this thread.  False + err when the lane fails.
static bool runLane(ExportShaderHost& host, const LaneParams& p, const std::vector<std::vector<uint32_t>>& in, std::vector<std::vector<uint32_t>>& out,
                    std::string& err, double* firstOutSec = nullptr, double* lastOutSec = nullptr, double timeoutSec = 180)
{
    std::shared_ptr<ShaderLane> lane = host.openLane(p);
    size_t pushed = 0;
    bool finished = false;
    const auto t0 = Clock::now();
    for (;;) {
        if (pushed < in.size() && lane->inputRoom()) {
            std::vector<uint32_t> pic = in[pushed];
            if (lane->tryPushInput(pic)) ++pushed;
        }
        if (pushed == in.size() && !finished) {
            lane->finishInput();
            finished = true;
        }
        host.run(4000000);
        for (;;) {
            std::vector<uint32_t> o;
            const ShaderLane::Take t = lane->tryTakeOutput(o);
            if (t == ShaderLane::Take::Picture) {
                if (out.empty() && firstOutSec) *firstOutSec = secondsSince(t0);
                out.push_back(std::move(o));
                if (lastOutSec) *lastOutSec = secondsSince(t0);
                continue;
            }
            if (t == ShaderLane::Take::End) return true;
            if (t == ShaderLane::Take::Failed || t == ShaderLane::Take::Cancelled) {
                if (!lane->failure(err)) err = "cancelled";
                return false;
            }
            break;
        }
        if (secondsSince(t0) > timeoutSec) {
            err = "timed out";
            lane->cancel();
            return false;
        }
    }
}

static LaneParams lane(const std::string& preset, unsigned inW, unsigned inH, unsigned outW, unsigned outH, const char* label)
{
    LaneParams p;
    p.presetPath = preset;
    p.label = label;
    p.inW = inW;
    p.inH = inH;
    p.outW = outW;
    p.outH = outH;
    p.fps = 60.0;
    p.aspect = float(outW) / float(outH);
    return p;
}

static const uint32_t kRgb = 0x00FFFFFFu;   // the fourth byte of a bgr0 picture means nothing

static void passThrough(ExportShaderHost& host)
{
    const unsigned W = 64, H = 48;
    std::vector<std::vector<uint32_t>> in, out;
    for (unsigned i = 0; i < 9; ++i) in.push_back(makePicture(W, H, i));
    std::string err;
    CHECK(runLane(host, lane(std::string(VJ_TEST_FIXTURES) + "/record/shaders/passthrough.slangp", W, H, W, H, "passthrough"), in, out, err));
    if (!err.empty()) std::printf("  (%s)\n", err.c_str());
    CHECK(out.size() == in.size());   // frames in == frames out
    for (size_t i = 0; i < out.size() && i < in.size(); ++i) {
        CHECK(out[i].size() == in[i].size());
        size_t bad = 0;
        for (size_t k = 0; k < out[i].size() && k < in[i].size(); ++k)
            if ((out[i][k] & kRgb) != (in[i][k] & kRgb)) ++bad;
        if (bad) std::printf("  picture %zu: %zu of %zu pixels differ\n", i, bad, in[i].size());
        CHECK(bad == 0);   // pixel-equal at 1x, every picture, in the order given
    }
}

static void frameCounter(ExportShaderHost& host)
{
    const unsigned W = 32, H = 24;
    std::vector<std::vector<uint32_t>> in, out;
    const unsigned N = 12;
    for (unsigned i = 0; i < N; ++i) in.push_back(makePicture(W, H, i * 3));
    std::string err;
    CHECK(runLane(host, lane(std::string(VJ_TEST_FIXTURES) + "/record/shaders/framecount.slangp", W, H, W, H, "framecount"), in, out, err));
    CHECK(out.size() == N);
    for (size_t i = 0; i < out.size(); ++i) {
        // Every pixel is the counter: red = (i + 1) & 255, green = (i + 1) >> 8.  Picture 0 carries 1, as the first picture of a game does.
        const uint32_t expect = (uint32_t(i + 1) & 255u) << 16 | ((uint32_t(i + 1) >> 8) & 255u) << 8;
        size_t bad = 0;
        for (uint32_t px : out[i])
            if ((px & kRgb) != expect) ++bad;
        if (bad) std::printf("  picture %zu: %zu of %zu pixels are not the counter 0x%06x (first is 0x%06x)\n", i, bad, out[i].size(), expect, out[i].empty() ? 0u : out[i][0] & kRgb);
        CHECK(bad == 0);
    }
}

static void missingShader(ExportShaderHost& host)
{
    std::vector<std::vector<uint32_t>> in{makePicture(16, 16, 1)}, out;
    std::string err;
    CHECK(!runLane(host, lane(std::string(VJ_TEST_FIXTURES) + "/record/shaders/nothere.slangp", 16, 16, 16, 16, "nothere"), in, out, err, nullptr, nullptr, 30));
    CHECK(!err.empty() && err.find("nothere") != std::string::npos);   // a plain reason that names the shader
    CHECK(out.empty());
}

static void throughput(ExportShaderHost& host)
{
#ifdef VJ_SLANG_DIR
    const std::string preset = std::string(VJ_SLANG_DIR) + "/crt/crt-easymode.slangp";
    FILE* f = std::fopen(preset.c_str(), "rb");
    if (!f) {
        std::printf("NOTE: no bundled crt-easymode: throughput not measured\n");
        return;
    }
    std::fclose(f);
    const unsigned W = 320, H = 240, N = 150;
    std::vector<std::vector<uint32_t>> in, out;
    for (unsigned i = 0; i < N; ++i) in.push_back(makePicture(W, H, i));
    std::string err;
    double first = 0, last = 0;
    const bool ok = runLane(host, lane(preset, W, H, W * 4, H * 4, "crt-easymode"), in, out, err, &first, &last);
    if (!ok) {
        std::printf("NOTE: crt-easymode did not run here (%s): throughput not measured\n", err.c_str());
        return;
    }
    CHECK(out.size() == N);
    const double fps = out.size() > 1 && last > first ? double(out.size() - 1) / (last - first) : 0.0;
    std::printf("THROUGHPUT 320x240 -> %ux%u crt-easymode: %.1f frames/s shaded and read back (%zu frames; first picture after %.2f s, the compile)\n", W * 4, H * 4, fps, out.size(), first);
#else
    std::printf("NOTE: no bundled slang-shaders: throughput not measured\n");
#endif
}

// ---- the export mode: the CLI path against a real ffmpeg ------------------------------------------------------------------------------
static int exportMode(ExportShaderHost& host, int argc, char** argv)
{
    // export DIR SHADER ENCODER SIZE FILE...
    if (argc < 7) {
        std::printf("usage: export DIR SHADER ENCODER SIZE FILE...\n");
        return 2;
    }
    ExportCliArgs a;
    a.dir = argv[2];
    a.shaders = {argv[3]};
    a.presets = {argv[4]};
    a.shaderSize = argv[5];
    for (int i = 6; i < argc; ++i) a.files.push_back(argv[i]);
    PresetStore store(a.dir + "/presets.ini");
    ExportCliShaders sh;
    sh.host = &host;
    sh.resolve = [](const std::string& n) { return ShaderChain::resolvePresetArg(n); };
    sh.pump = [&host] { host.run(8000000); };
    const auto t0 = Clock::now();
    const int rc = runExportCli(a, store, FfmpegHandle::Config(), stdout, stderr, {}, &sh);
    std::printf("EXPORT-SECONDS %.2f\n", secondsSince(t0));
    return rc;
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const std::string mode = argc > 1 ? argv[1] : "gl";
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SKIP: no SDL video: %s\n", SDL_GetError());
        return 77;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#ifdef __APPLE__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    SDL_Window* window = SDL_CreateWindow("shader export test", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context || !SDL_GL_MakeCurrent(window, context) || !vj::initOpenGLLoader()) {
        std::printf("SKIP: no test GL context: %s\n", SDL_GetError());
        if (context) SDL_GL_DestroyContext(context);
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
        return 77;
    }
    int rc = 0;
    {
        ShaderChain probe;
        probe.loadSettings(Config(), "");
        if (!ShaderChain::builtWithHeaders() || !probe.probeLibrary()) {
            std::printf("SKIP: the librashader runtime is not available (%s)\n", probe.libraryError().c_str());
            rc = 77;
        } else {
            ExportShaderHost host("");
            if (mode == "export") {
                rc = exportMode(host, argc, argv);
            } else {
                passThrough(host);
                frameCounter(host);
                missingShader(host);
                throughput(host);
                rc = g_failures ? 1 : 0;
                std::puts(rc ? "FAIL record_export_shader_gl" : "PASS record_export_shader_gl");
            }
            host.shutdown();
        }
    }
    if (vj::usingBundledSoftwareGL()) vj::exitWithoutUnloadingGL(rc);   // the bundled Mesa cannot be unloaded (#1167)
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return rc;
}
