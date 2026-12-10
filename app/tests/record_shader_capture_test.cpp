// ShaderCapture (#1261, Source::Shader): a real GL context (hidden window, as gl_context_integration does), a texture
// with a known picture, captured through the blit + PBO ring into a Recorder with a storing backend.  Exit 77 and a
// "SKIP: " line when no GL 3.3 context can be made.
#include <SDL3/SDL.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "frame.h"
#include "gl_context.h"
#include "record/record_backend.h"
#include "record/record_presets.h"
#include "record/recorder.h"
#include "record/shader_capture.h"
#include "software_gl.h"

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

#ifdef _WIN32
#define GLCALL __stdcall
#else
#define GLCALL
#endif

struct Gl {
    void(GLCALL* genTextures)(int, unsigned*) = nullptr;
    void(GLCALL* deleteTextures)(int, const unsigned*) = nullptr;
    void(GLCALL* bindTexture)(unsigned, unsigned) = nullptr;
    void(GLCALL* texImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
    void(GLCALL* texParameteri)(unsigned, unsigned, int) = nullptr;
    void(GLCALL* genFramebuffers)(int, unsigned*) = nullptr;
    void(GLCALL* bindFramebuffer)(unsigned, unsigned) = nullptr;
    void(GLCALL* genBuffers)(int, unsigned*) = nullptr;
    void(GLCALL* bindBuffer)(unsigned, unsigned) = nullptr;
    void(GLCALL* getIntegerv)(unsigned, int*) = nullptr;
    void(GLCALL* pixelStorei)(unsigned, int) = nullptr;
    void(GLCALL* enable)(unsigned) = nullptr;
    unsigned char(GLCALL* isEnabled)(unsigned) = nullptr;
    unsigned(GLCALL* getError)() = nullptr;
    void(GLCALL* finish)() = nullptr;

    template <class F>
    static bool load(F& f, const char* n)
    {
        f = reinterpret_cast<F>(SDL_GL_GetProcAddress(n));
        return f != nullptr;
    }
    bool init()
    {
        return load(genTextures, "glGenTextures") && load(deleteTextures, "glDeleteTextures") &&
               load(bindTexture, "glBindTexture") && load(texImage2D, "glTexImage2D") &&
               load(texParameteri, "glTexParameteri") && load(genFramebuffers, "glGenFramebuffers") &&
               load(bindFramebuffer, "glBindFramebuffer") && load(genBuffers, "glGenBuffers") &&
               load(bindBuffer, "glBindBuffer") && load(getIntegerv, "glGetIntegerv") &&
               load(pixelStorei, "glPixelStorei") && load(enable, "glEnable") && load(isEnabled, "glIsEnabled") &&
               load(getError, "glGetError") && load(finish, "glFinish");
    }
};

constexpr unsigned GL_TEXTURE_2D = 0x0DE1, GL_RGBA8 = 0x8058, GL_BGRA = 0x80E1, GL_UNSIGNED_BYTE = 0x1401;
constexpr unsigned GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800, GL_LINEAR = 0x2601;
constexpr unsigned GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA, GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6;
constexpr unsigned GL_PIXEL_PACK_BUFFER = 0x88EB, GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED;
constexpr unsigned GL_SCISSOR_TEST = 0x0C11, GL_PACK_ALIGNMENT = 0x0D05, GL_PACK_ROW_LENGTH = 0x0D02;
constexpr unsigned GL_TEXTURE_BINDING_2D = 0x8069, GL_ACTIVE_TEXTURE = 0x84E0;

struct StoredVideo {
    uint64_t frame;
    int64_t ptsNs;
    std::vector<uint32_t> px;
};
struct Capture {
    std::mutex m;
    std::vector<StoredVideo> video;
    Format fmt;
};

class TestBackend : public RecordBackend {
public:
    explicit TestBackend(std::shared_ptr<Capture> c) : c_(std::move(c)) {}
    const char* id() const override { return "test"; }
    bool open(const Format& f, const Preset&, const std::string&, std::string&) override
    {
        std::lock_guard<std::mutex> lk(c_->m);
        c_->fmt = f;
        return true;
    }
    bool writeVideo(const VideoPacket& v) override
    {
        std::lock_guard<std::mutex> lk(c_->m);
        c_->video.push_back({v.frame, v.ptsNs, std::vector<uint32_t>(v.pixels, v.pixels + c_->fmt.width * c_->fmt.height)});
        return true;
    }
    bool writeAudio(const AudioPacket&) override { return true; }
    CloseResult close() override { return CloseResult(); }

private:
    std::shared_ptr<Capture> c_;
};

Preset g_preset;

// The picture: constant over 2x2 blocks, so a 2:1 linear downscale returns the block's value exactly.  Different in
// every row and column, so a flipped or mirrored result fails.
uint32_t blockValue(unsigned bx, unsigned by)
{
    const uint32_t b = 10 + bx * 7, g = 20 + by * 9, r = 30 + ((bx + by) * 3) % 200;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

std::vector<uint32_t> makePicture(unsigned w, unsigned h)
{
    std::vector<uint32_t> p(size_t(w) * h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) p[size_t(y) * w + x] = blockValue(x / 2, y / 2);
    return p;
}

// Blue, green and red within `tol`; the fourth byte is ignored.
bool closeTo(uint32_t a, uint32_t b, int tol)
{
    for (int s = 0; s <= 16; s += 8) {
        int d = int((a >> s) & 255) - int((b >> s) & 255);
        if (d < -tol || d > tol) return false;
    }
    return true;
}

// Every pixel of a w x h packet is the picture at 2:1 (or 1:1 when full).
bool matchesPicture(const std::vector<uint32_t>& px, unsigned w, unsigned h, bool full, int tol)
{
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const uint32_t want = full ? blockValue(x / 2, y / 2) : blockValue(x, y);
            if (!closeTo(px[size_t(y) * w + x], want, tol)) {
                std::printf("pixel (%u,%u) = %08x, wanted %08x\n", x, y, px[size_t(y) * w + x], want);
                return false;
            }
        }
    return true;
}

StartParams shaderParams(unsigned w, unsigned h)
{
    StartParams sp;
    sp.source = Source::Shader;
    sp.fps = 60;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.shaderWidth = w;
    sp.shaderHeight = h;
    sp.path = "test.mkv";
    return sp;
}

// Assigns frame numbers 1..n the way the core's thread does.
void assignFrames(Recorder& r, unsigned n)
{
    vj::Frame none;
    for (unsigned i = 1; i <= n; ++i) CHECK(r.onFrameEnd(none, false) == i);
}

unsigned makeTexture(Gl& gl, unsigned w, unsigned h, const std::vector<uint32_t>& px)
{
    unsigned t = 0;
    gl.genTextures(1, &t);
    gl.bindTexture(GL_TEXTURE_2D, t);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl.texParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl.texImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, int(w), int(h), 0, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
    gl.bindTexture(GL_TEXTURE_2D, 0);
    return t;
}

void scaledCapture(Gl& gl, unsigned tex)
{
    // frames 1..3 at 32x24; frame numbers 1..3, pts as the Recorder defines them, rows top-first
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 3);
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    CHECK(sc.ready());
    sc.capture(tex, 64, 48, 1, &r);
    sc.poll(r);
    sc.capture(tex, 64, 48, 2, &r);
    sc.capture(tex, 64, 48, 3, &r);
    sc.poll(r);
    sc.flush(r);
    CHECK(sc.delivered() == 3);
    CHECK(sc.overflowReclaims() == 0 && sc.overflowDrops() == 0);
    r.stop();
    sc.shutdown();
    CHECK(cap->video.size() == 3);
    for (size_t i = 0; i < cap->video.size(); ++i) {
        const StoredVideo& v = cap->video[i];
        CHECK(v.frame == i + 1);
        CHECK(v.ptsNs == std::llround(double(i) * 1e9 / 60.0));
        CHECK(v.px.size() == 32u * 24u);
        CHECK(matchesPicture(v.px, 32, 24, false, 1));
    }
    if (!cap->video.empty()) {
        const std::vector<uint32_t>& px = cap->video[0].px;
        CHECK(closeTo(px[0], blockValue(0, 0), 1));                 // top-left
        CHECK(closeTo(px[23 * 32], blockValue(0, 23), 1));          // bottom-left: not flipped
        CHECK(closeTo(px[31], blockValue(31, 0), 1));               // top-right: not mirrored
        CHECK(!closeTo(px[0], px[23 * 32], 8));
    }
    CHECK(cap->fmt.width == 32 && cap->fmt.height == 24);
}

// poll() reads the GL state only when it has something to collect (#1277): a poll that finds the oldest read unfinished asks the fence
// and nothing else.  Counted through stateReads(); whether the GPU is done by a given poll is up to the driver, so the check is the
// relation that holds either way: one state read per capture, one per poll that delivered, none for a poll that did not.
void pollReadsStateOnlyToCollect(unsigned tex)
{
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 3);   // three reads fit the ring however slow the GPU: a fourth could be (correctly) skipped
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    const uint64_t afterInit = sc.stateReads();
    CHECK(afterInit == 1);
    sc.poll(r);   // nothing in flight: no reads at all
    CHECK(sc.stateReads() == afterInit);
    uint64_t captures = 0, collectingPolls = 0;
    for (uint64_t f = 1; f <= 3; ++f) {
        sc.capture(tex, 64, 48, f, &r);
        ++captures;
        for (int i = 0; i < 20; ++i) {
            const uint64_t before = sc.stateReads(), delivered = sc.delivered();
            sc.poll(r);
            const bool did = sc.delivered() != delivered;
            if (did) ++collectingPolls;
            CHECK(sc.stateReads() == before + (did ? 1 : 0));
        }
    }
    CHECK(sc.stateReads() == afterInit + captures + collectingPolls);
    sc.flush(r);
    r.stop();
    sc.shutdown();
    CHECK(sc.delivered() == 3 && sc.overflowDrops() == 0);
}

void exactCapture(Gl& gl, unsigned tex)
{
    // same size in and out: a 1:1 blit is the picture, byte for byte
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(64, 48), err));
    assignFrames(r, 1);
    ShaderCapture sc;
    CHECK(sc.init(64, 48));
    sc.capture(tex, 64, 48, 1, &r);
    sc.flush(r);
    r.stop();
    sc.shutdown();
    CHECK(cap->video.size() == 1);
    if (!cap->video.empty()) CHECK(matchesPicture(cap->video[0].px, 64, 48, true, 0));
    (void)gl;
}

// A 2x enlargement: with `nearest` every pixel is one of the picture's own (byte for byte); the linear blit blends across the
// 2x2 blocks' edges.  Both are checked, so the first is known to be a property of the filter and not of the picture.
void nearestVsLinear(unsigned tex)
{
    for (bool nearest : {true, false}) {
        auto cap = std::make_shared<Capture>();
        Recorder r;
        std::string err;
        CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(128, 96), err));
        assignFrames(r, 1);
        ShaderCapture sc;
        CHECK(sc.init(128, 96));
        sc.capture(tex, 64, 48, 1, &r, nearest);
        sc.flush(r);
        r.stop();
        sc.shutdown();
        CHECK(cap->video.size() == 1);
        if (cap->video.empty()) continue;
        bool exact = true;
        for (unsigned y = 0; y < 96 && exact; ++y)
            for (unsigned x = 0; x < 128; ++x)
                if (!closeTo(cap->video[0].px[size_t(y) * 128 + x], blockValue(x / 4, y / 4), 0)) {
                    exact = false;
                    break;
                }
        CHECK(exact == nearest);
    }
}

void zeroAndGap(unsigned tex)
{
    // recFrame 0 yields nothing; frames 1 then 4 are two packets and two skipped frames
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 4);
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    sc.capture(tex, 64, 48, 0, &r);
    sc.flush(r);
    CHECK(sc.delivered() == 0);
    CHECK(sc.lastCaptured() == 0);
    sc.capture(tex, 64, 48, 1, &r);
    sc.capture(tex, 64, 48, 4, &r);
    sc.capture(tex, 64, 48, 4, &r);   // the same number again: ignored
    sc.capture(tex, 64, 48, 3, &r);   // an older one: ignored
    sc.flush(r);
    CHECK(sc.delivered() == 2);
    CHECK(r.stats().skippedFrames == 2);
    r.stop();
    sc.shutdown();
    CHECK(cap->video.size() == 2);
    if (cap->video.size() == 2) {
        CHECK(cap->video[0].frame == 1);
        CHECK(cap->video[1].frame == 4);
        CHECK(cap->video[1].ptsNs == std::llround(3.0 * 1e9 / 60.0));
    }
}

void overflowAndNoRecorder(Gl& gl, unsigned tex)
{
    // Four captures without a poll: the fourth finds all three in flight.  With the GPU idle (glFinish) the oldest read is done,
    // so it is collected first and pushed, in order.
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 5);
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    for (uint64_t f = 1; f <= 3; ++f) sc.capture(tex, 64, 48, f, &r);
    gl.finish();
    sc.capture(tex, 64, 48, 4, &r);
    CHECK(sc.overflowReclaims() == 1 && sc.overflowDrops() == 0);
    CHECK(sc.droppedReads() == 0);
    CHECK(sc.lastCaptured() == 4);
    // without a Recorder the overflowing read is dropped and its number becomes a gap in the next delivery
    gl.finish();
    sc.capture(tex, 64, 48, 5, nullptr);
    CHECK(sc.droppedReads() == 1);
    sc.flush(r);
    r.stop();
    sc.shutdown();
    CHECK(cap->video.size() == 4);
    uint64_t prev = 0;
    for (const StoredVideo& v : cap->video) {
        CHECK(v.frame > prev);   // increasing order
        prev = v.frame;
    }
}

// The present path never waits for the GPU: whether the fourth capture finds the oldest read done depends on the driver, so
// both outcomes are accepted, but exactly one of them must happen, and a skipped picture is only a gap (never out of order).
void overflowNeverWaits(unsigned tex)
{
    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 4);
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    for (uint64_t f = 1; f <= 4; ++f) sc.capture(tex, 64, 48, f, &r);
    CHECK(sc.overflowReclaims() + sc.overflowDrops() == 1);
    CHECK(sc.lastCaptured() == (sc.overflowDrops() ? 3u : 4u));   // a skipped picture is not "captured": a later one may take its number
    sc.flush(r);
    CHECK(sc.delivered() == 4 - sc.overflowDrops());
    r.stop();
    sc.shutdown();
    // Four packets either way: a skipped fourth picture leaves frame 4 with audio and no picture, and the writer holds the
    // third picture through it (the shader tail), so the video still ends with the audio.
    CHECK(cap->video.size() == 4);
    uint64_t prev = 0;
    for (const StoredVideo& v : cap->video) {
        CHECK(v.frame > prev);
        prev = v.frame;
    }
}

struct Bindings {
    int readFb, drawFb, pack, align, rowLen, tex, active;
    bool scissor;
};

Bindings readBindings(Gl& gl)
{
    Bindings b{};
    gl.getIntegerv(GL_READ_FRAMEBUFFER_BINDING, &b.readFb);
    gl.getIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &b.drawFb);
    gl.getIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &b.pack);
    gl.getIntegerv(GL_PACK_ALIGNMENT, &b.align);
    gl.getIntegerv(GL_PACK_ROW_LENGTH, &b.rowLen);
    gl.getIntegerv(GL_TEXTURE_BINDING_2D, &b.tex);
    gl.getIntegerv(GL_ACTIVE_TEXTURE, &b.active);
    b.scissor = gl.isEnabled(GL_SCISSOR_TEST) != 0;
    return b;
}

bool same(const Bindings& a, const Bindings& b)
{
    return a.readFb == b.readFb && a.drawFb == b.drawFb && a.pack == b.pack && a.align == b.align && a.rowLen == b.rowLen &&
           a.tex == b.tex && a.active == b.active && a.scissor == b.scissor;
}

void stateRestored(Gl& gl, unsigned tex)
{
    // odd, non-default bindings the app might have: capture, poll, flush, init and shutdown leave every one alone
    while (gl.getError() != 0) {
    }
    unsigned fb = 0, buf = 0;
    gl.genFramebuffers(1, &fb);
    gl.bindFramebuffer(GL_FRAMEBUFFER, fb);
    gl.genBuffers(1, &buf);
    gl.bindBuffer(GL_PIXEL_PACK_BUFFER, buf);
    gl.bindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    gl.bindBuffer(GL_PIXEL_PACK_BUFFER, buf);
    gl.pixelStorei(GL_PACK_ALIGNMENT, 1);
    gl.pixelStorei(GL_PACK_ROW_LENGTH, 7);
    gl.enable(GL_SCISSOR_TEST);
    gl.bindTexture(GL_TEXTURE_2D, tex);
    const Bindings before = readBindings(gl);

    auto cap = std::make_shared<Capture>();
    Recorder r;
    std::string err;
    CHECK(r.start(std::make_unique<TestBackend>(cap), g_preset, shaderParams(32, 24), err));
    assignFrames(r, 2);
    ShaderCapture sc;
    CHECK(sc.init(32, 24));
    CHECK(same(before, readBindings(gl)));
    sc.capture(tex, 64, 48, 1, &r);
    CHECK(same(before, readBindings(gl)));
    sc.poll(r);
    CHECK(same(before, readBindings(gl)));
    sc.capture(tex, 64, 48, 2, &r);
    sc.flush(r);
    CHECK(same(before, readBindings(gl)));
    sc.shutdown();
    CHECK(same(before, readBindings(gl)));
    r.stop();
    CHECK(gl.getError() == 0);
    gl.bindTexture(GL_TEXTURE_2D, 0);
    gl.bindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    gl.bindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.pixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.pixelStorei(GL_PACK_ROW_LENGTH, 0);
}

void sizes()
{
    unsigned w = 0, h = 0;
    CHECK(ShaderCapture::fitSize(641, 479, w, h) && w == 640 && h == 478);
    CHECK(ShaderCapture::fitSize(5, 9, w, h) && w == 16 && h == 16);
    CHECK(ShaderCapture::fitSize(16, 17, w, h) && w == 16 && h == 16);
    CHECK(!ShaderCapture::fitSize(0, 100, w, h));
    // At most kMaxLines (1440) high, the width scaled to keep the aspect, both even.
    CHECK(ShaderCapture::kMaxLines == 1440);
    CHECK(ShaderCapture::fitSize(3840, 2880, w, h) && w == 1920 && h == 1440);   // a Retina full screen
    CHECK(ShaderCapture::fitSize(1920, 1440, w, h) && w == 1920 && h == 1440);   // exactly at the cap: untouched
    CHECK(ShaderCapture::fitSize(1280, 960, w, h) && w == 1280 && h == 960);     // below it: untouched
    CHECK(ShaderCapture::fitSize(3841, 2881, w, h) && w == 1920 && h == 1440);   // odd: 1919.7 -> 1920, 1440
    CHECK(ShaderCapture::fitSize(5120, 2880, w, h) && w == 2560 && h == 1440);   // 16:9
    CHECK(ShaderCapture::fitSize(7681, 1441, w, h) && h == 1440 && w == 7676);   // one line over the cap (7676.2, even)
    CHECK(ShaderCapture::fitSize(100, 4000, w, h) && h == 1440 && w == 36);       // tall and narrow: 36 (and >= 16)
    CHECK(ShaderCapture::fitSize(10, 4000, w, h) && h == 1440 && w == 16);        // the floor still holds
}

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    sizes();   // no GL needed
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::printf("SKIP: no SDL video: %s\n", SDL_GetError());
        return g_failures ? 1 : 77;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#ifdef __APPLE__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    SDL_Window* window = SDL_CreateWindow("shader capture test", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) {
        std::printf("SKIP: no test GL context: %s\n", SDL_GetError());
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
        return g_failures ? 1 : 77;
    }
    typedef const unsigned char*(GLCALL * GetStringFn)(unsigned);
    auto getString = reinterpret_cast<GetStringFn>(SDL_GL_GetProcAddress("glGetString"));
    const char* version = getString ? reinterpret_cast<const char*>(getString(0x1F02)) : nullptr;
    Gl gl;
    if (!vj::supportsDesktopGL33(version) || !gl.init()) {
        std::printf("SKIP: driver has no desktop GL 3.3 entry points: %s\n", version ? version : "unavailable");
        SDL_GL_DestroyContext(context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return g_failures ? 1 : 77;
    }
    std::printf("GL %s\n", version);

    const std::vector<uint32_t> pic = makePicture(64, 48);
    const unsigned tex = makeTexture(gl, 64, 48, pic);
    scaledCapture(gl, tex);
    exactCapture(gl, tex);
    pollReadsStateOnlyToCollect(tex);
    nearestVsLinear(tex);
    zeroAndGap(tex);
    overflowAndNoRecorder(gl, tex);
    overflowNeverWaits(tex);
    stateRestored(gl, tex);
    gl.deleteTextures(1, &tex);

    std::puts(g_failures ? "FAIL record_shader_capture" : "PASS record_shader_capture");
    const int rc = g_failures ? 1 : 0;
    if (vj::usingBundledSoftwareGL()) vj::exitWithoutUnloadingGL(rc);   // the bundled Mesa cannot be unloaded (#1167)
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return rc;
}
