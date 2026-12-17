#include "record/export_shader_gl.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "present_util.h"
#include "record/export_shader_plan.h"
#include "record/shader_capture.h"
#include "shaders.h"

namespace vj::rec {

namespace {

#ifdef _WIN32
#define VJ_GLCALL __stdcall
#else
#define VJ_GLCALL
#endif

constexpr unsigned kTexture2D = 0x0DE1, kTextureBinding2D = 0x8069, kRgba8 = 0x8058, kBgra = 0x80E1, kUnsignedByte = 0x1401;
constexpr unsigned kNearest = 0x2600, kTextureMinFilter = 0x2801, kTextureMagFilter = 0x2800, kTextureWrapS = 0x2802, kTextureWrapT = 0x2803;
constexpr int kClampToEdge = 0x812F;
constexpr unsigned kTextureSwizzleA = 0x8E45, kTextureMaxLevel = 0x813D, kOne = 1;
constexpr unsigned kUnpackAlignment = 0x0CF5, kUnpackRowLength = 0x0CF2, kUnpackSkipPixels = 0x0CF4, kUnpackSkipRows = 0x0CF3;
constexpr unsigned kTexture0 = 0x84C0, kActiveTexture = 0x84E0, kMaxTextureSize = 0x0D33;

struct UploadGl {
    void(VJ_GLCALL* genTextures)(int, unsigned*) = nullptr;
    void(VJ_GLCALL* deleteTextures)(int, const unsigned*) = nullptr;
    void(VJ_GLCALL* bindTexture)(unsigned, unsigned) = nullptr;
    void(VJ_GLCALL* texImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
    void(VJ_GLCALL* texSubImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
    void(VJ_GLCALL* texParameteri)(unsigned, unsigned, int) = nullptr;
    void(VJ_GLCALL* pixelStorei)(unsigned, int) = nullptr;
    void(VJ_GLCALL* getIntegerv)(unsigned, int*) = nullptr;
    void(VJ_GLCALL* activeTexture)(unsigned) = nullptr;

    template <class F>
    static bool load(F& f, const char* n)
    {
        f = reinterpret_cast<F>(SDL_GL_GetProcAddress(n));
        return f != nullptr;
    }
    bool init()
    {
        return load(genTextures, "glGenTextures") && load(deleteTextures, "glDeleteTextures") && load(bindTexture, "glBindTexture") &&
               load(texImage2D, "glTexImage2D") && load(texSubImage2D, "glTexSubImage2D") && load(texParameteri, "glTexParameteri") &&
               load(pixelStorei, "glPixelStorei") && load(getIntegerv, "glGetIntegerv") && load(activeTexture, "glActiveTexture");
    }
};

class GlLaneProcessor : public LaneProcessor, private ShaderFrameSink {
public:
    explicit GlLaneProcessor(std::string dataRoot) : dataRoot_(std::move(dataRoot)) {}
    ~GlLaneProcessor() override { releaseAll(); }

    bool prepare(ShaderLane& lane, std::string& err) override
    {
        const LaneParams& p = lane.params();
        label_ = p.label.empty() ? p.presetPath : p.label;
        chain_.reset(new ShaderChain);
        chain_->loadSettings(Config(), dataRoot_);   // where the runtime may be (the screen's chain looks in the same places)
        chain_->enabled = true;
        chain_->reuseOutput = false;   // every picture is a new frame, even when it equals the last
        if (!ShaderChain::builtWithHeaders()) {
            err = "This build has no shader support";
            return false;
        }
        if (!chain_->probeLibrary()) {
            err = chain_->libraryStatus() == ShaderChain::LibraryStatus::LoadFailed
                      ? "The shader runtime failed to load: " + chain_->libraryError()
                      : "The shader runtime (librashader) was not found. See Settings > Video > Shader.";
            return false;
        }
        std::string perr;
        if (!chain_->usePreset(p.presetPath, perr)) {
            err = "The shader " + label_ + " cannot be used: " + perr;
            return false;
        }
        chain_->probeGlCaps();
        if (!chain_->glHasArraysOfArrays() && presetNeedsArraysOfArrays(p.presetPath)) {
            err = "The shader " + label_ + " needs OpenGL 4.3, which this system does not have (it has " + chain_->glVersionText() + ")";
            return false;
        }
        if (!gl_.init()) {
            err = "The graphics driver lacks what a shader export needs";
            return false;
        }
        {   // the job checked this when it could (the limit is known once the pump has run); here it is certain
            int maxTex = 0;
            gl_.getIntegerv(kMaxTextureSize, &maxTex);
            if (!shaderFrameBudget(p.inW, p.inH, p.outW, p.outH, maxTex > 0 ? unsigned(maxTex) : 0u, err)) return false;
        }
        {
            Guard g(gl_);
            gl_.genTextures(1, &srcTex_);
            gl_.bindTexture(kTexture2D, srcTex_);
            gl_.texParameteri(kTexture2D, kTextureMinFilter, (int)kNearest);
            gl_.texParameteri(kTexture2D, kTextureMagFilter, (int)kNearest);
            gl_.texParameteri(kTexture2D, kTextureWrapS, kClampToEdge);
            gl_.texParameteri(kTexture2D, kTextureWrapT, kClampToEdge);
            gl_.texParameteri(kTexture2D, kTextureSwizzleA, (int)kOne);   // the X byte of a bgr0 picture must never reach the shader as alpha
            gl_.texParameteri(kTexture2D, kTextureMaxLevel, 0);           // level 0 only: the chain samples with mipmapped filters
            gl_.pixelStorei(kUnpackAlignment, 4);
            gl_.pixelStorei(kUnpackRowLength, 0);
            gl_.pixelStorei(kUnpackSkipPixels, 0);
            gl_.pixelStorei(kUnpackSkipRows, 0);
            gl_.texImage2D(kTexture2D, 0, (int)kRgba8, (int)p.inW, (int)p.inH, 0, kBgra, kUnsignedByte, nullptr);
        }
        if (!cap_.init(p.outW, p.outH)) {
            err = "The graphics driver cannot read the shaded picture back";
            return false;
        }
        prepared_ = true;
        return true;
    }

    bool process(ShaderLane& lane, std::vector<uint32_t>& pic, uint64_t index, std::string& err) override
    {
        const LaneParams& p = lane.params();
        lane_ = &lane;
        if (pic.size() != size_t(p.inW) * p.inH) {
            err = "A picture of the wrong size reached the shader";
            return false;
        }
        while (cap_.inFlight() >= ShaderCapture::kRingSize) cap_.collectOldestTo(*this);   // (the pump's depth keeps this from happening)
        {
            Guard g(gl_);
            gl_.bindTexture(kTexture2D, srcTex_);
            gl_.pixelStorei(kUnpackAlignment, 4);
            gl_.pixelStorei(kUnpackRowLength, 0);
            gl_.pixelStorei(kUnpackSkipPixels, 0);
            gl_.pixelStorei(kUnpackSkipRows, 0);
            gl_.texSubImage2D(kTexture2D, 0, 0, 0, (int)p.inW, (int)p.inH, kBgra, kUnsignedByte, pic.data());
        }
        ShaderFrame sf;
        sf.srcTex = srcTex_;
        sf.srcW = p.inW;
        sf.srcH = p.inH;
        sf.outW = p.outW;
        sf.outH = p.outH;
        sf.frameCount = index + 1;   // the first picture is frame 1, as it is on the screen
        sf.aspect = p.aspect > 0 ? p.aspect : (p.outH ? float(p.outW) / float(p.outH) : 0.0f);
        sf.fps = float(p.fps);
        const unsigned out = chain_->render(sf);
        if (!out) {
            std::string why = chain_->lastError();
            if (why.empty()) chain_->takeNotice(why);
            err = "The shader " + label_ + " failed" + (why.empty() ? std::string() : ": " + why);
            return false;
        }
        cap_.captureTo(out, p.outW, p.outH, index + 1, *this, true);
        if (cap_.overflowDrops() || cap_.droppedReads()) {
            err = "A shaded picture could not be read back";
            return false;
        }
        return true;
    }

    void poll(ShaderLane& lane) override
    {
        lane_ = &lane;
        if (prepared_) cap_.pollTo(*this);
    }
    size_t inFlight() const override { return prepared_ ? size_t(cap_.inFlight()) : 0; }
    void flush(ShaderLane& lane) override
    {
        lane_ = &lane;
        if (prepared_) cap_.flushTo(*this);
    }

    void release() override { releaseAll(); }

private:
    void releaseAll()
    {
        prepared_ = false;
        cap_.shutdown();
        if (srcTex_ && gl_.deleteTextures) gl_.deleteTextures(1, &srcTex_);
        srcTex_ = 0;
        if (chain_) chain_->destroyGL();
        chain_.reset();
    }

    // The texture binding and unpack state an upload changes, put back.
    struct Guard {
        UploadGl& g;
        int tex = 0, align = 4, rowLen = 0, skipPx = 0, skipRows = 0, active = (int)kTexture0;
        explicit Guard(UploadGl& gl) : g(gl)
        {
            g.getIntegerv(kActiveTexture, &active);
            g.activeTexture(kTexture0);
            g.getIntegerv(kTextureBinding2D, &tex);
            g.getIntegerv(kUnpackAlignment, &align);
            g.getIntegerv(kUnpackRowLength, &rowLen);
            g.getIntegerv(kUnpackSkipPixels, &skipPx);
            g.getIntegerv(kUnpackSkipRows, &skipRows);
        }
        ~Guard()
        {
            g.pixelStorei(kUnpackAlignment, align);
            g.pixelStorei(kUnpackRowLength, rowLen);
            g.pixelStorei(kUnpackSkipPixels, skipPx);
            g.pixelStorei(kUnpackSkipRows, skipRows);
            g.bindTexture(kTexture2D, (unsigned)tex);
            g.activeTexture((unsigned)active);
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
    };

    // ShaderFrameSink: a picture read back.
    bool pushFrame(uint64_t frame, const uint32_t* pixels, unsigned w, unsigned h, bool (*stillValid)(void*), void* ctx) override
    {
        std::vector<uint32_t> v = lane_->acquire(size_t(w) * h);
        std::memcpy(v.data(), pixels, size_t(w) * h * sizeof(uint32_t));
        const bool intact = !stillValid || stillValid(ctx);
        if (!intact || frame != nextOut_ + 1) {
            lane_->fail("The graphics driver lost a shaded picture");
            return false;
        }
        ++nextOut_;
        lane_->putOutput(std::move(v));
        return true;
    }
    void noteSkipped(uint64_t) override {}   // (a gap is caught by the number check above)

    std::string dataRoot_, label_;
    std::unique_ptr<ShaderChain> chain_;
    ShaderCapture cap_;
    UploadGl gl_;
    unsigned srcTex_ = 0;
    ShaderLane* lane_ = nullptr;
    uint64_t nextOut_ = 0;   // pictures handed over so far (the next one read back is number nextOut_ + 1)
    bool prepared_ = false;
};

}  // namespace

ExportShaderHost::ExportShaderHost(const std::string& dataRoot)
    : pump_([dataRoot](const LaneParams&) { return std::unique_ptr<LaneProcessor>(new GlLaneProcessor(dataRoot)); })
{
}

ExportShaderHost::~ExportShaderHost() = default;

std::shared_ptr<ShaderLane> ExportShaderHost::openLane(const LaneParams& p) { return pump_.openLane(p); }
void ExportShaderHost::probeLimits()
{
    if (maxTexture_.load(std::memory_order_relaxed)) return;
    using GetIntegerv = void(VJ_GLCALL*)(unsigned, int*);
    if (GetIntegerv get = reinterpret_cast<GetIntegerv>(SDL_GL_GetProcAddress("glGetIntegerv"))) {
        int v = 0;
        get(kMaxTextureSize, &v);
        if (v > 0) maxTexture_.store(unsigned(v), std::memory_order_relaxed);
    }
}

ShaderPump::Result ExportShaderHost::run(int64_t budgetNs)
{
    probeLimits();
    return pump_.run(budgetNs);
}

// The budget's counts (export_shader_plan.h) are these.
static_assert(kShaderExportLaneBuffers == ShaderLane::kInDepth + ShaderLane::kOutDepth + 3, "the frame budget counts the lane's buffers");
static_assert(kShaderExportRing == unsigned(ShaderCapture::kRingSize), "the frame budget counts the read-back ring");
bool ExportShaderHost::idle() const { return pump_.idle(); }
void ExportShaderHost::shutdown() { pump_.shutdown(); }

}  // namespace vj::rec
