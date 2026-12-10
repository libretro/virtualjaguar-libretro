// See shader_capture.h.  UI thread, GL context current.
#include "record/shader_capture.h"

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>

#include "record/recorder.h"

namespace vj::rec {

namespace {

#ifdef _WIN32
#define VJ_GLCALL __stdcall
#else
#define VJ_GLCALL
#endif

using GLenum_ = unsigned;
using GLuint_ = unsigned;
using GLint_ = int;
using GLsizei_ = int;

// Only the values this file uses.
constexpr GLenum_ kFramebuffer = 0x8D40, kReadFramebuffer = 0x8CA8, kDrawFramebuffer = 0x8CA9;
constexpr GLenum_ kReadFramebufferBinding = 0x8CAA, kDrawFramebufferBinding = 0x8CA6;
constexpr GLenum_ kColorAttachment0 = 0x8CE0, kFramebufferComplete = 0x8CD5;
constexpr GLenum_ kPixelPackBuffer = 0x88EB, kPixelPackBufferBinding = 0x88ED, kStreamRead = 0x88E1;
constexpr unsigned kMapReadBit = 0x0001;
constexpr GLenum_ kTexture2D = 0x0DE1, kTextureBinding2D = 0x8069;
constexpr GLenum_ kRgba8 = 0x8058, kRgba = 0x1908, kBgra = 0x80E1, kUnsignedByte = 0x1401;
constexpr unsigned kColorBufferBit = 0x4000;
constexpr GLenum_ kLinear = 0x2601, kNearest = 0x2600;
constexpr GLenum_ kTextureMinFilter = 0x2801, kTextureMagFilter = 0x2800, kTextureWrapS = 0x2802, kTextureWrapT = 0x2803;
constexpr GLint_ kClampToEdge = 0x812F;
constexpr GLenum_ kScissorTest = 0x0C11;
constexpr GLenum_ kPackAlignment = 0x0D05, kPackRowLength = 0x0D02, kPackSkipPixels = 0x0D04, kPackSkipRows = 0x0D03;
constexpr GLenum_ kSyncGpuCommandsComplete = 0x9117, kAlreadySignaled = 0x911A, kConditionSatisfied = 0x911C;
constexpr unsigned kSyncFlushCommandsBit = 0x00000001;

}  // namespace

struct ShaderCapture::Gl {
    void(VJ_GLCALL* genFramebuffers)(GLsizei_, GLuint_*) = nullptr;
    void(VJ_GLCALL* deleteFramebuffers)(GLsizei_, const GLuint_*) = nullptr;
    void(VJ_GLCALL* bindFramebuffer)(GLenum_, GLuint_) = nullptr;
    void(VJ_GLCALL* framebufferTexture2D)(GLenum_, GLenum_, GLenum_, GLuint_, GLint_) = nullptr;
    GLenum_(VJ_GLCALL* checkFramebufferStatus)(GLenum_) = nullptr;
    void(VJ_GLCALL* blitFramebuffer)(GLint_, GLint_, GLint_, GLint_, GLint_, GLint_, GLint_, GLint_, unsigned, GLenum_) = nullptr;
    void(VJ_GLCALL* genBuffers)(GLsizei_, GLuint_*) = nullptr;
    void(VJ_GLCALL* deleteBuffers)(GLsizei_, const GLuint_*) = nullptr;
    void(VJ_GLCALL* bindBuffer)(GLenum_, GLuint_) = nullptr;
    void(VJ_GLCALL* bufferData)(GLenum_, ptrdiff_t, const void*, GLenum_) = nullptr;
    void*(VJ_GLCALL* mapBufferRange)(GLenum_, ptrdiff_t, ptrdiff_t, unsigned) = nullptr;
    unsigned char(VJ_GLCALL* unmapBuffer)(GLenum_) = nullptr;
    void*(VJ_GLCALL* fenceSync)(GLenum_, unsigned) = nullptr;
    GLenum_(VJ_GLCALL* clientWaitSync)(void*, unsigned, uint64_t) = nullptr;
    void(VJ_GLCALL* deleteSync)(void*) = nullptr;
    void(VJ_GLCALL* genTextures)(GLsizei_, GLuint_*) = nullptr;
    void(VJ_GLCALL* deleteTextures)(GLsizei_, const GLuint_*) = nullptr;
    void(VJ_GLCALL* bindTexture)(GLenum_, GLuint_) = nullptr;
    void(VJ_GLCALL* texImage2D)(GLenum_, GLint_, GLint_, GLsizei_, GLsizei_, GLint_, GLenum_, GLenum_, const void*) = nullptr;
    void(VJ_GLCALL* texParameteri)(GLenum_, GLenum_, GLint_) = nullptr;
    void(VJ_GLCALL* readPixels)(GLint_, GLint_, GLsizei_, GLsizei_, GLenum_, GLenum_, void*) = nullptr;
    void(VJ_GLCALL* getIntegerv)(GLenum_, GLint_*) = nullptr;
    void(VJ_GLCALL* pixelStorei)(GLenum_, GLint_) = nullptr;
    unsigned char(VJ_GLCALL* isEnabled)(GLenum_) = nullptr;
    void(VJ_GLCALL* enable)(GLenum_) = nullptr;
    void(VJ_GLCALL* disable)(GLenum_) = nullptr;

    template <class F>
    static bool load(F& f, const char* name)
    {
        f = reinterpret_cast<F>(SDL_GL_GetProcAddress(name));
        return f != nullptr;
    }

    bool init()
    {
        return load(genFramebuffers, "glGenFramebuffers") && load(deleteFramebuffers, "glDeleteFramebuffers") &&
               load(bindFramebuffer, "glBindFramebuffer") && load(framebufferTexture2D, "glFramebufferTexture2D") &&
               load(checkFramebufferStatus, "glCheckFramebufferStatus") && load(blitFramebuffer, "glBlitFramebuffer") &&
               load(genBuffers, "glGenBuffers") && load(deleteBuffers, "glDeleteBuffers") && load(bindBuffer, "glBindBuffer") &&
               load(bufferData, "glBufferData") && load(mapBufferRange, "glMapBufferRange") &&
               load(unmapBuffer, "glUnmapBuffer") && load(fenceSync, "glFenceSync") &&
               load(clientWaitSync, "glClientWaitSync") && load(deleteSync, "glDeleteSync") &&
               load(genTextures, "glGenTextures") && load(deleteTextures, "glDeleteTextures") &&
               load(bindTexture, "glBindTexture") && load(texImage2D, "glTexImage2D") &&
               load(texParameteri, "glTexParameteri") && load(readPixels, "glReadPixels") &&
               load(getIntegerv, "glGetIntegerv") && load(pixelStorei, "glPixelStorei") && load(isEnabled, "glIsEnabled") &&
               load(enable, "glEnable") && load(disable, "glDisable");
    }
};

namespace {

// Everything capture/poll/flush change, put back on every path out of the scope.
struct GlStateGuard {
    ShaderCapture::Gl& g;
    GLint_ readFb = 0, drawFb = 0, packBuf = 0, align = 4, rowLen = 0, skipPx = 0, skipRows = 0;
    bool scissor = false;
    explicit GlStateGuard(ShaderCapture::Gl& gl) : g(gl)
    {
        g.getIntegerv(kReadFramebufferBinding, &readFb);
        g.getIntegerv(kDrawFramebufferBinding, &drawFb);
        g.getIntegerv(kPixelPackBufferBinding, &packBuf);
        g.getIntegerv(kPackAlignment, &align);
        g.getIntegerv(kPackRowLength, &rowLen);
        g.getIntegerv(kPackSkipPixels, &skipPx);
        g.getIntegerv(kPackSkipRows, &skipRows);
        scissor = g.isEnabled(kScissorTest) != 0;
    }
    ~GlStateGuard()
    {
        if (scissor) g.enable(kScissorTest);
        else g.disable(kScissorTest);
        g.pixelStorei(kPackAlignment, align);
        g.pixelStorei(kPackRowLength, rowLen);
        g.pixelStorei(kPackSkipPixels, skipPx);
        g.pixelStorei(kPackSkipRows, skipRows);
        g.bindBuffer(kPixelPackBuffer, (GLuint_)packBuf);
        g.bindFramebuffer(kReadFramebuffer, (GLuint_)readFb);
        g.bindFramebuffer(kDrawFramebuffer, (GLuint_)drawFb);
    }
    GlStateGuard(const GlStateGuard&) = delete;
    GlStateGuard& operator=(const GlStateGuard&) = delete;
};

}  // namespace

bool ShaderCapture::fitSize(unsigned rectW, unsigned rectH, unsigned& w, unsigned& h)
{
    if (rectW == 0 || rectH == 0) return false;
    uint64_t cw = rectW, ch = rectH;
    if (ch > kMaxLines) {   // keep the aspect: width * kMaxLines / height, rounded to nearest
        cw = (cw * kMaxLines + ch / 2) / ch;
        ch = kMaxLines;
    }
    w = unsigned(cw) & ~1u;
    h = unsigned(ch) & ~1u;
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    return true;
}

bool ShaderCapture::init(unsigned width, unsigned height)
{
    shutdown();
    if (width == 0 || height == 0) return false;
    Gl* g = new Gl;
    if (!g->init()) {
        delete g;
        return false;
    }
    gl_ = g;
    w_ = width;
    h_ = height;
    lastCaptured_ = lastDelivered_ = 0;
    delivered_ = overflowReclaims_ = overflowDrops_ = droppedReads_ = stateReads_ = 0;
    head_ = count_ = 0;

    bool complete = false;
    {
        GlStateGuard guard(*g);
        ++stateReads_;
        GLint_ prevTex = 0;
        g->getIntegerv(kTextureBinding2D, &prevTex);

        g->genTextures(1, &tex_);
        g->bindTexture(kTexture2D, tex_);
        g->texParameteri(kTexture2D, kTextureMinFilter, (GLint_)kNearest);
        g->texParameteri(kTexture2D, kTextureMagFilter, (GLint_)kNearest);
        g->texParameteri(kTexture2D, kTextureWrapS, kClampToEdge);
        g->texParameteri(kTexture2D, kTextureWrapT, kClampToEdge);
        g->texImage2D(kTexture2D, 0, (GLint_)kRgba8, (GLsizei_)w_, (GLsizei_)h_, 0, kRgba, kUnsignedByte, nullptr);
        g->bindTexture(kTexture2D, (GLuint_)prevTex);

        g->genFramebuffers(1, &fbo_);
        g->genFramebuffers(1, &readFbo_);
        g->bindFramebuffer(kFramebuffer, fbo_);
        g->framebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, tex_, 0);
        complete = g->checkFramebufferStatus(kFramebuffer) == kFramebufferComplete;

        unsigned pbos[kRing] = {};
        g->genBuffers(kRing, pbos);
        const ptrdiff_t bytes = (ptrdiff_t)w_ * h_ * 4;
        for (int i = 0; i < kRing; ++i) {
            ring_[i] = Pending();
            ring_[i].pbo = pbos[i];
            g->bindBuffer(kPixelPackBuffer, pbos[i]);
            g->bufferData(kPixelPackBuffer, bytes, nullptr, kStreamRead);
        }
    }   // the guard puts the bindings back
    ready_ = complete;
    if (!complete) shutdown();   // the names are deleted after the bindings are restored
    return complete;
}

void ShaderCapture::shutdown()
{
    if (gl_) {
        if (ready_ || tex_ || fbo_) {
            for (Pending& p : ring_) {
                if (p.sync) gl_->deleteSync(p.sync);
                if (p.pbo) gl_->deleteBuffers(1, &p.pbo);
                p = Pending();
            }
            if (fbo_) gl_->deleteFramebuffers(1, &fbo_);
            if (readFbo_) gl_->deleteFramebuffers(1, &readFbo_);
            if (tex_) gl_->deleteTextures(1, &tex_);
        }
        delete gl_;
        gl_ = nullptr;
    }
    fbo_ = readFbo_ = tex_ = 0;
    head_ = count_ = 0;
    ready_ = false;
}

namespace {

// What the Recorder asks after it copied the pixels out of the mapped buffer: was the buffer's data still intact?  (glUnmapBuffer
// says GL_FALSE when the contents were lost while it was mapped, e.g. by a display mode change.)
struct UnmapCheck {
    ShaderCapture::Gl* g;
    bool called = false, intact = true;
};

bool unmapIntact(void* p)
{
    UnmapCheck* c = static_cast<UnmapCheck*>(p);
    c->called = true;
    c->intact = c->g->unmapBuffer(kPixelPackBuffer) != 0;
    return c->intact;
}

}  // namespace

namespace {

// The Recorder as a sink.
class RecorderSink : public ShaderFrameSink {
public:
    explicit RecorderSink(Recorder& r) : r_(r) {}
    bool pushFrame(uint64_t frame, const uint32_t* pixels, unsigned w, unsigned h, bool (*stillValid)(void*), void* ctx) override
    {
        return r_.pushShaderFrame(frame, pixels, w, h, stillValid, ctx);
    }
    void noteSkipped(uint64_t count) override { r_.noteSkipped(count); }

private:
    Recorder& r_;
};

}  // namespace

void ShaderCapture::deliver(Pending& p, ShaderFrameSink& r)
{
    Gl& g = *gl_;
    g.bindBuffer(kPixelPackBuffer, p.pbo);
    const void* m = g.mapBufferRange(kPixelPackBuffer, 0, (ptrdiff_t)w_ * h_ * 4, kMapReadBit);
    if (m) {
        UnmapCheck chk{&g};
        // The Recorder copies the pixels into its own slot, unmaps through unmapIntact, and keeps the frame only if the data
        // survived (no second copy on this thread).  A frame it refused for another reason is the Recorder's to count.
        r.pushFrame(p.frame, static_cast<const uint32_t*>(m), w_, h_, unmapIntact, &chk);
        if (!chk.called) g.unmapBuffer(kPixelPackBuffer);   // it never read them (stale number, stopped)
        if (chk.intact) {
            if (p.frame > lastDelivered_ + 1) r.noteSkipped(p.frame - lastDelivered_ - 1);
            lastDelivered_ = p.frame;
            ++delivered_;
        }   // else: a lost buffer is a gap like any other: the next delivery counts it with the frames before it
    }
    if (p.sync) g.deleteSync(p.sync);
    p.sync = nullptr;
    p.used = false;
}

bool ShaderCapture::oldestFinished()
{
    if (count_ == 0) return false;
    // A zero timeout with the flush bit: never waits, but makes sure the commands are on their way to the GPU.  No binding or store state is touched.
    const GLenum_ s = gl_->clientWaitSync(ring_[head_].sync, kSyncFlushCommandsBit, 0);
    return s == kAlreadySignaled || s == kConditionSatisfied;
}

// The oldest read in flight.  wait == false: only if its fence has signalled (never waits).
bool ShaderCapture::collectOldest(ShaderFrameSink* r, bool wait)
{
    if (count_ == 0) return false;
    Pending& p = ring_[head_];
    if (!wait) {
        // A zero timeout with the flush bit: never waits, but makes sure the commands are on their way to the GPU.
        const GLenum_ s = gl_->clientWaitSync(p.sync, kSyncFlushCommandsBit, 0);
        if (s != kAlreadySignaled && s != kConditionSatisfied) return false;
    }
    if (r) {
        deliver(p, *r);
    } else {   // nobody to hand it to: the frame is lost, its number becomes a gap in the next delivery
        if (p.sync) gl_->deleteSync(p.sync);
        p.sync = nullptr;
        p.used = false;
        ++droppedReads_;
    }
    head_ = (head_ + 1) % kRing;
    --count_;
    return true;
}

void ShaderCapture::capture(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, Recorder* r, bool nearest)
{
    if (r) {
        RecorderSink sink(*r);
        captureImpl(srcTex, srcW, srcH, recFrame, &sink, nearest);
    } else {
        captureImpl(srcTex, srcW, srcH, recFrame, nullptr, nearest);
    }
}

void ShaderCapture::captureTo(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, ShaderFrameSink& sink, bool nearest)
{
    captureImpl(srcTex, srcW, srcH, recFrame, &sink, nearest);
}

void ShaderCapture::captureImpl(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, ShaderFrameSink* r, bool nearest)
{
    if (!ready_ || !srcTex || !srcW || !srcH || recFrame == 0 || recFrame <= lastCaptured_) return;
    Gl& g = *gl_;
    GlStateGuard guard(g);
    ++stateReads_;

    if (count_ == kRing) {   // the UI thread had not polled for three captures: take the oldest read if the GPU is done with it
        if (!collectOldest(r, false)) {   // it is not: never wait for the GPU on the present path, skip this picture instead
            ++overflowDrops_;             // (its number is a gap, counted when a later picture is delivered)
            return;
        }
        ++overflowReclaims_;
    }

    g.bindFramebuffer(kReadFramebuffer, readFbo_);
    g.framebufferTexture2D(kReadFramebuffer, kColorAttachment0, kTexture2D, srcTex, 0);
    g.bindFramebuffer(kDrawFramebuffer, fbo_);
    g.disable(kScissorTest);   // a blit honours it
    g.blitFramebuffer(0, 0, (GLint_)srcW, (GLint_)srcH, 0, 0, (GLint_)w_, (GLint_)h_, kColorBufferBit, nearest ? kNearest : kLinear);
    g.framebufferTexture2D(kReadFramebuffer, kColorAttachment0, kTexture2D, 0, 0);   // a shader change may delete srcTex

    Pending& p = ring_[(head_ + count_) % kRing];
    g.bindFramebuffer(kReadFramebuffer, fbo_);
    g.bindBuffer(kPixelPackBuffer, p.pbo);
    g.pixelStorei(kPackAlignment, 4);
    g.pixelStorei(kPackRowLength, 0);
    g.pixelStorei(kPackSkipPixels, 0);
    g.pixelStorei(kPackSkipRows, 0);
    g.readPixels(0, 0, (GLsizei_)w_, (GLsizei_)h_, kBgra, kUnsignedByte, nullptr);   // into the PBO: asynchronous
    p.sync = g.fenceSync(kSyncGpuCommandsComplete, 0);
    p.frame = recFrame;
    p.used = true;
    ++count_;
    lastCaptured_ = recFrame;
}

void ShaderCapture::poll(Recorder& r)
{
    RecorderSink sink(r);
    pollImpl(sink);
}

void ShaderCapture::pollTo(ShaderFrameSink& sink) { pollImpl(sink); }

void ShaderCapture::pollImpl(ShaderFrameSink& r)
{
    if (!ready_ || count_ == 0 || !oldestFinished()) return;   // most polls: the GPU is not done, and nothing of the GL state is read or changed
    GlStateGuard guard(*gl_);
    ++stateReads_;
    while (count_ > 0 && collectOldest(&r, false)) {
    }
}

void ShaderCapture::flush(Recorder& r)
{
    RecorderSink sink(r);
    flushImpl(sink);
}

void ShaderCapture::flushTo(ShaderFrameSink& sink) { flushImpl(sink); }

void ShaderCapture::flushImpl(ShaderFrameSink& r)
{
    if (!ready_ || count_ == 0) return;
    GlStateGuard guard(*gl_);
    ++stateReads_;
    while (count_ > 0) collectOldest(&r, true);
}

bool ShaderCapture::collectOldestTo(ShaderFrameSink& sink)
{
    if (!ready_ || count_ == 0) return false;
    GlStateGuard guard(*gl_);
    ++stateReads_;
    return collectOldest(&sink, true);
}

}  // namespace vj::rec
