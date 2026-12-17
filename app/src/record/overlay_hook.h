// What the Recorder knows of overlays (#1272): a hook it calls on its WRITER thread, so nothing of the overlay work runs on the core's thread.
// overlay_engine.h is the implementation; the Recorder and the tests that only need the seam include this.
#pragma once

#include <cstdint>

namespace vj::rec {

struct FrameInfo {
    uint64_t frame = 0;     // the recording's frame number, from 1
    int64_t ptsNs = 0;      // its time on the emulated timeline
    uint64_t dropped = 0;   // pictures the Recorder dropped so far
};

class FrameOverlay {
public:
    virtual ~FrameOverlay() {}
    // Writer thread, once, when the first frame arrives (a Source::Game session): the whole-step upscale (1, 2, 3, ...) the finished picture
    // gets over the game's w x h.  The Recorder scales the game's picture by this (nearest neighbour, whole steps) BEFORE compose() and tells the
    // encoder the picture is already scaled; a result that would make the picture too big is lowered by the Recorder.
    virtual unsigned scaleFor(unsigned w, unsigned h) = 0;
    // Writer thread, once per written picture.  `base` is the clean picture, `px` the same size: it holds `base` everywhere outside the
    // rectangles this call drew into the last time (and everywhere at the first call, and after the Recorder made a new picture), and is what
    // the encoder gets.  Restores those rectangles from `base`, then draws.
    virtual void compose(uint32_t* px, const uint32_t* base, unsigned w, unsigned h, const FrameInfo& info) = 0;
};

}  // namespace vj::rec
