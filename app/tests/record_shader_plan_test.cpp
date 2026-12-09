// planShaderFrame (#1261): the shader recording's per-present decision, without GL.
#include <cstdio>

#include "record/shader_capture_plan.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

static ShaderPlanIn in(uint64_t last, uint64_t numbered, uint64_t slot, bool tex = true, int64_t noTex = 0)
{
    ShaderPlanIn i;
    i.lastCaptured = last;
    i.numbered = numbered;
    i.slotNumber = slot;
    i.haveTexture = tex;
    i.noTextureNs = noTex;
    return i;
}

int main()
{
    ShaderPlanOut o;
    // first frame on a static picture: no slot was ever published, the picture on screen is captured under the newest number
    o = planShaderFrame(in(0, 0, 0));
    CHECK(o.act == ShaderPlanAct::None);   // nothing numbered yet: wait
    o = planShaderFrame(in(0, 3, 0));
    CHECK(o.act == ShaderPlanAct::Capture && o.frame == 3);
    // ... and for as long as the picture stays static it is not a failure
    o = planShaderFrame(in(3, 200, 0));
    CHECK(o.act == ShaderPlanAct::None);
    // the duplicate arriving later as a slot with the same number is skipped
    o = planShaderFrame(in(3, 4, 3));
    CHECK(o.act == ShaderPlanAct::None);
    // normal new slots
    o = planShaderFrame(in(3, 5, 4));
    CHECK(o.act == ShaderPlanAct::Capture && o.frame == 4);
    o = planShaderFrame(in(4, 5, 5));
    CHECK(o.act == ShaderPlanAct::Capture && o.frame == 5);
    // a jump (repeats the UI never saw): captured under its own number, the gap is the caller's noteSkipped
    o = planShaderFrame(in(5, 12, 9));
    CHECK(o.act == ShaderPlanAct::Capture && o.frame == 9);
    // the same slot number twice
    o = planShaderFrame(in(9, 12, 9));
    CHECK(o.act == ShaderPlanAct::None);
    // a stale number after a new session (lastCaptured reset, Recorder has numbered only 2): ignored
    o = planShaderFrame(in(0, 0, 5000));
    CHECK(o.act == ShaderPlanAct::None);
    o = planShaderFrame(in(5, 6, 3));   // going backwards
    CHECK(o.act == ShaderPlanAct::None);
    o = planShaderFrame(in(2, 3, 5000));
    CHECK(o.act == ShaderPlanAct::None);
    // a slot not recorded (paused: number 0)
    o = planShaderFrame(in(5, 6, 0));
    CHECK(o.act == ShaderPlanAct::None);
    // no texture: briefly fine, past the grace period a failure; a texture with that much time is no failure
    o = planShaderFrame(in(0, 10, 0, false, 100000000));
    CHECK(o.act == ShaderPlanAct::None);
    o = planShaderFrame(in(0, 40, 0, false, kShaderNoTextureGraceNs + 1));
    CHECK(o.act == ShaderPlanAct::Fail);
    o = planShaderFrame(in(0, 40, 0, true, 0));
    CHECK(o.act == ShaderPlanAct::Capture && o.frame == 40);
    // The tag: the core's aspect for the game; the picture's own shape for the shader capture (a stretched or overridden present)
    CHECK(recordingDisplayAspect(Source::Game, 4.0f / 3.0f, 704, 480) == 4.0f / 3.0f);
    CHECK(recordingDisplayAspect(Source::Shader, 4.0f / 3.0f, 1920, 1080) == 1920.0f / 1080.0f);   // stretched to a 16:9 window
    CHECK(recordingDisplayAspect(Source::Shader, 4.0f / 3.0f, 1440, 1080) == 1440.0f / 1080.0f);   // the core's own aspect fitted
    CHECK(recordingDisplayAspect(Source::Shader, 4.0f / 3.0f, 16, 0) == 0.0f);
    std::puts(g_failures ? "FAIL record_shader_plan" : "PASS record_shader_plan");
    return g_failures ? 1 : 0;
}
