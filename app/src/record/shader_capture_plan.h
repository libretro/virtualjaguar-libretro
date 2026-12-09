// What the UI thread does with a shader-source recording at each present (#1261): a pure decision, so it is tested without GL.
#pragma once

#include <cstdint>

#include "record/record_types.h"

namespace vj::rec {

struct ShaderPlanIn {
    uint64_t lastCaptured = 0;   // the number of the last picture captured this session (0 = none yet)
    uint64_t numbered = 0;       // the newest number the Recorder has handed out this session (0 = none yet)
    uint64_t slotNumber = 0;     // the number carried by the slot the UI is showing (0 = not recorded / none)
    bool haveTexture = false;    // draw() put a picture on screen this frame
    int64_t noTextureNs = 0;     // emulated time numbered while there was no texture (0 when there is one)
};

enum class ShaderPlanAct { None, Capture, Fail };

struct ShaderPlanOut {
    ShaderPlanAct act = ShaderPlanAct::None;
    uint64_t frame = 0;   // Capture: the number to capture the texture under
};

// Comfortably under the Recorder's one-second audio queue.
constexpr int64_t kShaderNoTextureGraceNs = 500000000;

inline ShaderPlanOut planShaderFrame(const ShaderPlanIn& in)
{
    ShaderPlanOut o;
    if (!in.haveTexture) {
        if (in.noTextureNs > kShaderNoTextureGraceNs) o.act = ShaderPlanAct::Fail;
        return o;
    }
    uint64_t f = 0;
    if (in.lastCaptured == 0 && in.numbered != 0)
        f = in.numbered;   // the first capture: the picture already on screen, even if no new slot was published
    else if (in.slotNumber != 0 && in.slotNumber <= in.numbered && in.slotNumber > in.lastCaptured)
        f = in.slotNumber;
    if (f != 0 && f > in.lastCaptured) {
        o.act = ShaderPlanAct::Capture;
        o.frame = f;
    }
    return o;
}

// The display aspect ratio to tag the file with.  A game recording is the core's picture, shown at the core's aspect.  A shader
// recording is already what the player sees: the blit scaled the picture to the presented rectangle (the core's aspect, an
// override, or stretched to the window), so its own shape is the display shape; the core's aspect would stretch it a second time.
inline float recordingDisplayAspect(Source source, float coreAspect, unsigned width, unsigned height)
{
    if (source == Source::Shader) return height ? float(width) / float(height) : 0.0f;
    return coreAspect;
}

}  // namespace vj::rec
