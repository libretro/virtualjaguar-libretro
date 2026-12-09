// Finding the user's ffmpeg and learning what it can do (#1261).  ffmpeg is never bundled.
#pragma once

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace vj::rec {

struct Version {
    int major = 0, minor = 0;
    bool known = false;   // false for a string that carries no release number (a git build: "N-109542-g...")
    std::string text;     // the version token as printed: "9.1", "n6.1.1", "N-109542-gabc123"
};

// `versionOutput` is the output of `ffmpeg -version`.  An unparseable string is `known = false`.
Version parseVersion(const std::string& versionOutput);
// The encoder names listed by `ffmpeg -encoders` (video, audio and subtitle); legend and header lines are not names.
std::set<std::string> parseEncoders(const std::string& encodersOutput);

enum class HwState { Untested, Usable, Unusable };

struct FfmpegInfo {
    std::string path;
    Version version;
    bool tooOld = false;   // known to be older than 5.1; an unknown version is never too old
    std::set<std::string> encoders;
    std::map<std::string, std::pair<HwState, std::string>> hw;   // encoder -> state and, when unusable, the reason
};

// The per-platform install locations searched after PATH (a GUI app on macOS does not inherit the shell's PATH).
std::vector<std::string> ffmpegSearchDirs();
// In order: `userPath` (when it names an executable file), next to the app (`exeDir`, and the bundle's Resources),
// PATH, then `dirs`.  "" when nothing is found.
std::string findFfmpeg(const std::string& userPath, const std::string& exeDir, const std::vector<std::string>& dirs);
// Runs `-version` and `-encoders`.  False when `path` cannot be run or fails.
bool probeFfmpeg(const std::string& path, FfmpegInfo& out);
// One-frame encode to nowhere with `encoder`, through the video arguments a recording uses (buildProbeArgs); records Usable, or Unusable with the reason, in `info.hw`.
void testHardwareEncoder(FfmpegInfo& info, const std::string& encoder);
// "auto-h264" / "auto-hevc" pick the first listed, not-Unusable candidate (hardware first, then software); a specific
// name is returned only when listed and not Unusable.  "" means nothing usable.
std::string resolveEncoder(const std::string& wanted, const FfmpegInfo& info);

}  // namespace vj::rec
