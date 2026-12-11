// Which recording backend a session uses (#1271): the setting record.backend, what was found on this machine, and the one-sentence
// reason the Settings screen shows.  Pure: the callers supply the facts (is ffmpeg usable, is there an OS encoder), so every
// combination is tested on every platform.
//
//   ffmpeg  the ffmpeg process backend (backend_ffmpeg.cpp); needs a user-installed ffmpeg
//   os      the operating system's encoder in this process: AVFoundation / VideoToolbox on macOS (backend_avf.mm), Media Foundation on
//           Windows (backend_mf.cpp)
//   auto    ffmpeg when a usable one is found, else the OS backend where the platform has one (the default)
#pragma once

#include <memory>
#include <string>

#include "record/preset_neutral.h"
#include "record/record_backend.h"
#include "record/record_presets.h"

namespace vj::rec {

enum class BackendKind { Ffmpeg, Os };
enum class BackendSetting { Auto, Ffmpeg, Os };
// What is known of the user's ffmpeg.  Unchecked: nobody has looked yet (the Settings screen and the first start look, off the UI thread).
enum class FfmpegState { Unchecked, Usable, Missing, TooOld };

// "auto", "ffmpeg", "os" -> the setting; anything else (including "") is Auto.
BackendSetting parseBackendSetting(const std::string& s);
const char* backendSettingName(BackendSetting s);   // "auto" "ffmpeg" "os"

// True where this build contains an OS encoder (macOS and Windows).  Compile-time: the Linux build has none.
bool osBackendCompiled();
// True when that encoder can be used on this machine: always on macOS; on Windows when Media Foundation is installed (the N editions
// without the Media Feature Pack and some Servers have none).  The first call may take a few milliseconds; the answer is remembered.
// Defined beside makeOsBackend().
bool osBackendAvailable();
// What the OS encoder can write on this platform (avfCaps() on macOS, mfCaps() on Windows; elsewhere an empty set that writes nothing).
const OsCaps& osCaps();
// The OS backend of this platform (defined by backend_avf.mm on macOS, backend_mf.cpp on Windows, backend_os_none.cpp elsewhere); null
// when osBackendAvailable() is false.
std::unique_ptr<RecordBackend> makeOsBackend();

struct BackendChoice {
    bool decided = false;       // false: an ffmpeg check has to come first (auto, nothing known yet)
    BackendKind kind = BackendKind::Ffmpeg;
    std::string why;            // "Using ffmpeg: it was found.", "Using the macOS encoder: ffmpeg was not found." ...
    std::string error;          // recording cannot start with these settings and facts; "" when it can (or is not decided yet)
};

struct BackendFacts {
    BackendSetting setting = BackendSetting::Auto;
    FfmpegState ffmpeg = FfmpegState::Unchecked;
    bool osAvailable = false;
    std::string osName = "the OS encoder";   // "the macOS encoder": how the sentences name the OS backend
    // The first reason the OS backend cannot record the preset (osPresetErrors), "" when it can.  Used only to word the error of
    // an auto choice that has nothing else to fall back on.
    std::string osPresetProblem;
    // The setting came from the command line (--record-backend os): asked for by name, so a system without one says so.  From a saved
    // setting (a config.ini written elsewhere) "os" on such a system means "automatic".
    bool explicitRequest = false;
};

BackendChoice chooseBackend(const BackendFacts& f);

}  // namespace vj::rec
