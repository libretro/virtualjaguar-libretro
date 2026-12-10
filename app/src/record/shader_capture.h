// Recording what the player sees after the shader chain (#1261, Source::Shader).
//
// The UI thread blits the drawn texture (the chain's output, or the plain frame) into a fixed-size framebuffer
// (linear filter, nearest when the plain picture is shown nearest; so a window resize or a shader change scales rather than
// changes the recording's size) and starts an
// asynchronous read into one of three pixel-buffer objects.  A frame or two later poll() finds the read finished (a fence
// sync polled with a zero timeout: it never waits) and hands the pixels straight from the mapped buffer to
// Recorder::pushShaderFrame.  Everything here runs on the UI thread with the GL context current.
//
// Row order: the app's textures (the core's frame and the chain's output) keep the top row of the picture in texture
// row 0, which is what glReadPixels returns first from a framebuffer holding the blit.  So the rows come out top-first
// and nothing is flipped.  Pixels are 32-bit, blue in the low byte (GL_BGRA / GL_UNSIGNED_BYTE, little-endian), the
// fourth byte is ignored.
//
// Frame numbers: capture() takes a frame only if its number is above the last one taken.  The gap between a delivered
// frame and the one before it (repeats the UI never saw, frames it skipped, or frames before the first capture) goes to
// Recorder::noteSkipped when the frame is delivered; the Recorder's timeline then holds the earlier frame longer.
//
// Waiting: only flush() (at stop) waits for the GPU.  capture() never does: when all three reads are in flight and the oldest
// has not finished, the new picture is skipped (overflowDrops()).
//
// GL state: capture/poll/flush change the read/draw framebuffer bindings, the pixel-pack buffer binding, the pixel-pack
// store state and GL_SCISSOR_TEST, and put every one back before returning.  init() also touches the 2D texture
// binding and puts it back.  The active texture unit is never changed.  The state is read (eight glGet / glIsEnabled calls) only when
// something is about to change it: a poll() whose oldest read is not finished yet reads and changes nothing but asks the fence.
#pragma once

#include <cstddef>
#include <cstdint>

namespace vj::rec {

class Recorder;

// Where a captured picture goes (#1274): the Recorder (through the overloads below) or any other taker, such as the export of a recording
// through a shader chain, which reads back the same way.  Called on the thread that polls, with the pixels mapped from the read-back buffer.
class ShaderFrameSink {
public:
    virtual ~ShaderFrameSink() = default;
    // As Recorder::pushShaderFrame: `pixels` is read once, then `stillValid(ctx)` (unmaps the buffer) tells whether the data survived; the
    // frame is kept only if it did.  Returns whether it was kept.
    virtual bool pushFrame(uint64_t frame, const uint32_t* pixels, unsigned w, unsigned h, bool (*stillValid)(void*), void* ctx) = 0;
    virtual void noteSkipped(uint64_t count) = 0;   // pictures between the last delivered one and this that never came
};

class ShaderCapture {
public:
    ShaderCapture() = default;
    ~ShaderCapture() { shutdown(); }
    ShaderCapture(const ShaderCapture&) = delete;
    ShaderCapture& operator=(const ShaderCapture&) = delete;

    // The most lines a recording of "what you see" holds: a 4K or Retina full screen is 44 MB a frame, copied on the UI thread.  A
    // taller present rectangle is scaled down to this height by the blit, its width scaled to keep the aspect.
    static constexpr unsigned kMaxLines = 1440;

    // The recording size for a present rectangle of `rectW` x `rectH` pixels: at most kMaxLines high (the width scaled to match),
    // each dimension rounded down to even, at least 16.  False for a rectangle with no area.
    static bool fitSize(unsigned rectW, unsigned rectH, unsigned& w, unsigned& h);

    // GL context current.  An FBO + colour texture of width x height, a read FBO, and 3 PBOs.  False (and nothing left
    // allocated) when an entry point is missing, the framebuffer is incomplete, or a size is 0.
    bool init(unsigned width, unsigned height);
    // GL context current (or already gone: then only the bookkeeping is reset).  Idempotent.
    void shutdown();
    bool ready() const { return ready_; }

    // Blit `srcTex` (srcW x srcH) into the recording-size framebuffer and start an async read: with the nearest filter when
    // `nearest` (the present itself is nearest: shader off, no smoothing or integer scaling), else linear.  Does nothing for
    // recFrame == 0 or a number not above the last captured one.  When all three reads are in flight the oldest is
    // collected first if its fence has signalled (pushed to `r`, counted in overflowReclaims(); with r == nullptr it is
    // dropped instead, counted in droppedReads()); if it has not, this picture is skipped (counted in overflowDrops()).
    void capture(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, Recorder* r = nullptr, bool nearest = false);
    // Hands the reads that have finished, oldest first, to r.pushShaderFrame.  Never waits.
    void poll(Recorder& r);
    // At stop: waits for every read in flight and hands it over.
    void flush(Recorder& r);

    // The same for any sink (#1274).  captureTo() never drops a picture the caller has room for: the caller checks inFlight() < kRing (and
    // calls collectOldestTo() when it is full), where the live recording skips the picture instead (overflowDrops()).
    void captureTo(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, ShaderFrameSink& sink, bool nearest = false);
    void pollTo(ShaderFrameSink& sink);
    void flushTo(ShaderFrameSink& sink);
    // Waits for the oldest read in flight and hands it to the sink; false when none is in flight.  (The one wait a caller that is not the
    // live present path may choose to make.)
    bool collectOldestTo(ShaderFrameSink& sink);
    static constexpr int kRingSize = 3;   // reads in flight at most
    int inFlight() const { return count_; }

    unsigned width() const { return w_; }
    unsigned height() const { return h_; }
    uint64_t lastCaptured() const { return lastCaptured_; }
    uint64_t delivered() const { return delivered_; }          // frames handed to the Recorder
    uint64_t overflowReclaims() const { return overflowReclaims_; }   // captures that found the ring full and freed the oldest read
    uint64_t overflowDrops() const { return overflowDrops_; }         // captures skipped: the ring was full and the oldest not done
    uint64_t droppedReads() const { return droppedReads_; }    // overflow with no Recorder to take the frame
    uint64_t stateReads() const { return stateReads_; }        // times the GL state was read to be put back (init, each capture, each poll or flush that did work)

    struct Gl;   // the entry points, fetched once in init() (public so the .cpp's state guard can name it)

private:
    static constexpr int kRing = kRingSize;

    struct Pending {
        unsigned pbo = 0;
        void* sync = nullptr;
        uint64_t frame = 0;
        bool used = false;
    };

    void deliver(Pending& p, ShaderFrameSink& r);   // map, push (which unmaps), the fence is deleted
    bool collectOldest(ShaderFrameSink* r, bool wait);   // the oldest in-flight read; false: not finished (wait == false)
    void captureImpl(unsigned srcTex, unsigned srcW, unsigned srcH, uint64_t recFrame, ShaderFrameSink* r, bool nearest);
    void pollImpl(ShaderFrameSink& r);
    void flushImpl(ShaderFrameSink& r);
    bool oldestFinished();                               // its fence has signalled (asks the GPU, changes no state; never waits)

    bool ready_ = false;
    unsigned w_ = 0, h_ = 0;
    unsigned fbo_ = 0, readFbo_ = 0, tex_ = 0;
    Pending ring_[kRing];
    int head_ = 0, count_ = 0;   // oldest in flight, how many
    uint64_t lastCaptured_ = 0, lastDelivered_ = 0;
    uint64_t delivered_ = 0, overflowReclaims_ = 0, overflowDrops_ = 0, droppedReads_ = 0, stateReads_ = 0;
    Gl* gl_ = nullptr;
};

}  // namespace vj::rec
