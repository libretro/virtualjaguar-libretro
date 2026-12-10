// Finding the user's ffmpeg and learning what it can do (#1261).  ffmpeg is never bundled.
#pragma once

#include <atomic>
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

// What `ffmpeg -protocols` lists under "Output:" (a protocol this ffmpeg can send to), and what `ffmpeg -muxers` lists (the second column).
// Both ignore headers and legends; an unparseable text is an empty set (#1275).
std::set<std::string> parseOutputProtocols(const std::string& protocolsOutput);
std::set<std::string> parseMuxers(const std::string& muxersOutput);

enum class HwState { Untested, Usable, Unusable };

struct FfmpegInfo {
    std::string path;
    Version version;
    bool tooOld = false;   // known to be older than 5.1; an unknown version is never too old
    std::set<std::string> encoders;
    std::map<std::string, std::pair<HwState, std::string>> hw;   // encoder -> state and, when unusable, the reason
    std::set<std::string> outputProtocols, muxers;   // probeStreamCaps (streaming only): what ffmpeg can send to, and the containers it writes
    std::set<std::string> constantBitRate;           // probeStreamCaps: VideoToolbox encoders that took -constant_bit_rate 1 (macOS 13 or newer; older systems refuse it)
    bool streamCapsKnown = false;                    // probeStreamCaps ran and found both lists
    std::vector<std::string> vaapiAlternatives;   // the render nodes found when no device was configured: a failed VAAPI test tries them in turn
    std::map<std::string, std::string> vaapiNodes;   // VAAPI encoder -> the render node its test passed on (each encoder has its own)
    std::string vaapiKey;                             // the device setting the VAAPI verdicts above were made under ("" = detected)
    bool vaapiKeyKnown = false;
    std::string vaapiDevice;   // the render node a VAAPI encoder opens ("" = ffmpeg_args.h's default); set by the caller, used by the tests and the recording
    // The render node a recording with `encoder` opens: the one its own test passed on, else the device below.
    std::string vaapiNodeFor(const std::string& encoder) const
    {
        const auto it = vaapiNodes.find(encoder);
        return it != vaapiNodes.end() ? it->second : vaapiDevice;
    }
};

// Where WinGet puts ffmpeg under `wingetRoot` (%LOCALAPPDATA%\Microsoft\WinGet, or %ProgramFiles%\WinGet for a machine-wide install):
// its Links folder (the alias WinGet makes for a portable package; Gyan.FFmpeg's ffmpeg.exe is reached through it), then the bin folder
// of every FFmpeg package in Packages\ (Gyan.FFmpeg_*\ffmpeg-<version>-full_build\bin, BtbN.FFmpeg*\ffmpeg-*\bin), newest version
// first, for when the alias was not made.  Only folders that exist are returned.  Pure file-system reads: no program is run.
std::vector<std::string> wingetFfmpegDirs(const std::string& wingetRoot);
// The per-platform install locations searched after PATH (a GUI app on macOS does not inherit the shell's PATH).
std::vector<std::string> ffmpegSearchDirs();
// In order: `userPath` (when it names an executable file), next to the app (`exeDir`, and the bundle's Resources),
// PATH, then `dirs`.  "" when nothing is found.
std::string findFfmpeg(const std::string& userPath, const std::string& exeDir, const std::vector<std::string>& dirs);
// Runs `-version` and `-encoders`.  False when `path` cannot be run or fails.  `cancel` (optional): set by another thread, it kills the
// child that is running and makes the call return false at once (the app is quitting).
bool probeFfmpeg(const std::string& path, FfmpegInfo& out, const std::atomic<bool>* cancel = nullptr);
// Runs `-protocols` and `-muxers` for a stream (#1275).  Separate from probeFfmpeg so a recording never depends on it; false (the sets
// stay empty, streamCapsKnown false) when either fails.  `cancel` as in probeFfmpeg.
bool probeStreamCaps(FfmpegInfo& info, const std::atomic<bool>* cancel = nullptr);
// One-frame encode to nowhere with `encoder`, through the video arguments a recording uses (buildProbeArgs); records Usable, or Unusable with the reason, in `info.hw`.
// `cancel` (optional) as in probeFfmpeg: a test that is cancelled is not recorded at all (the encoder stays untested).
void testHardwareEncoder(FfmpegInfo& info, const std::string& encoder, const std::atomic<bool>* cancel = nullptr);
// "auto-h264" / "auto-hevc" pick the first listed, not-Unusable candidate (hardware first, then software); a specific
// name is returned only when listed and not Unusable.  "" means nothing usable.
std::string resolveEncoder(const std::string& wanted, const FfmpegInfo& info);

}  // namespace vj::rec
