#include "record/backend_select.h"

#include <memory>
#include <string>

namespace vj::rec {

BackendSetting parseBackendSetting(const std::string& s)
{
    if (s == "ffmpeg") return BackendSetting::Ffmpeg;
    if (s == "os") return BackendSetting::Os;
    return BackendSetting::Auto;
}

const char* backendSettingName(BackendSetting s)
{
    switch (s) {
    case BackendSetting::Ffmpeg: return "ffmpeg";
    case BackendSetting::Os: return "os";
    case BackendSetting::Auto: break;
    }
    return "auto";
}

bool osBackendCompiled()
{
#if defined(__APPLE__) || defined(_WIN32)
    return true;
#else
    return false;
#endif
}

const OsCaps& osCaps()
{
#ifdef __APPLE__
    return avfCaps();
#elif defined(_WIN32)
    return mfCaps();
#else
    static const OsCaps none = {"The OS encoder", {}, false, false, false};
    return none;
#endif
}

BackendChoice chooseBackend(const BackendFacts& f)
{
    BackendChoice c;
    c.decided = true;
    switch (f.setting) {
    case BackendSetting::Ffmpeg:
        c.kind = BackendKind::Ffmpeg;
        c.why = "Using ffmpeg: it is chosen in Settings.";
        return c;
    case BackendSetting::Os:
        if (!f.osAvailable && !f.explicitRequest) break;   // a saved "os" on a system without one: the automatic choice, which says so below
        c.kind = BackendKind::Os;
        if (!f.osAvailable) {
            c.error = "This system has no built-in video encoder to record with. Set the recording backend to ffmpeg or auto.";
            return c;
        }
        c.why = "Using " + f.osName + ": it is chosen in Settings.";
        return c;
    case BackendSetting::Auto:
        break;
    }
    if (!f.osAvailable) {   // nothing to fall back on: the ffmpeg flow says what is missing
        c.kind = BackendKind::Ffmpeg;
        c.why = f.setting == BackendSetting::Os ? "Using ffmpeg: this system has no built-in encoder, so the saved choice of one is not used."
                : f.ffmpeg == FfmpegState::Usable ? "Using ffmpeg: it was found." : "Using ffmpeg: this system has no built-in encoder.";
        return c;
    }
    switch (f.ffmpeg) {
    case FfmpegState::Usable:
        c.kind = BackendKind::Ffmpeg;
        c.why = "Using ffmpeg: it was found.";
        return c;
    case FfmpegState::Unchecked:
        c.decided = false;
        c.kind = BackendKind::Ffmpeg;
        c.why = "Looking for ffmpeg\xE2\x80\xA6";
        return c;
    case FfmpegState::Missing:
    case FfmpegState::TooOld:
        break;
    }
    c.kind = BackendKind::Os;
    const std::string gone = f.ffmpeg == FfmpegState::TooOld ? "the ffmpeg found is too old (5.1 or newer is needed)" : "ffmpeg was not found";
    c.why = "Using " + f.osName + ": " + gone + ".";
    if (!f.osPresetProblem.empty()) c.error = gone + ". " + f.osPresetProblem;
    return c;
}

}  // namespace vj::rec
