// A recording preset without ffmpeg's vocabulary (#1271).  A Preset (record_presets.h) names ffmpeg encoders and options;
// describePreset() reads it as the neutral description every backend derives what it needs from: the codec family, the
// hardware preference, the container, the audio codec, quality or bit rate, the scale and the rate.  Nothing is stored in
// the user's preset file in this form: the file keeps its ffmpeg names, and old files and the built-in presets mean what
// they always did.  Pure: no OS API and no process, so it builds and is tested on every platform.
//
// An OS backend (macOS AVFoundation, Windows Media Foundation) describes what it can write as an OsCaps and
// osPresetErrors() turns every difference between a preset and those capabilities into one plain sentence, which
// presetErrors(p, BackendKind::Os) (record_flow.h) feeds to the same "(needs fixing)" label and Start check the ffmpeg
// rules use.  The ffmpeg-only expert fields (the speed word, the pixel format, extra arguments, an encoder named by the user)
// stay in the Preset: the OS backend ignores the first two and says so for the others.
#pragma once

#include <string>
#include <vector>

#include "record/record_presets.h"
#include "record/record_types.h"

namespace vj::rec {

enum class CodecFamily { Unknown, H264, HEVC, ProRes, AV1, VP9, VP8, FFV1, Image };
enum class HwPref { Auto, Hardware, Software };   // Auto: the platform picks (hardware when it has any)
enum class AudioFamily { None, AAC, ALAC, PCM, FLAC, Opus, Vorbis, Unknown };

struct NeutralPreset {
    CodecFamily codec = CodecFamily::Unknown;
    HwPref hw = HwPref::Auto;
    std::string container;       // "mp4" "mkv" "mov" "webm" "images" (as the preset)
    int quality = 20;            // 0 best .. 63; used when bitrateKbps == 0
    int bitrateKbps = 0;         // > 0 overrides quality
    bool lossless4444 = false;   // ProRes only: the 4:4:4 (RGB-preserving) profile instead of 4:2:2 HQ
    int scaleMultiple = 0;       // as the preset: integer upscale, 0 = off
    int minLines = 0;
    bool scaleSmooth = false;
    double fps = 0;              // 0 = the game's own rate
    AudioFamily audio = AudioFamily::Unknown;
    int audioKbps = 192;
    std::string imageFormat;     // container "images" only
    // What only ffmpeg understands:
    std::string rawEncoder;      // the preset's videoEncoder as written ("libx264", "auto-h264", ...)
    std::string rawAudio;        // the preset's audioCodec as written
    bool hasExtraArgs = false;   // extra ffmpeg arguments are set
};

NeutralPreset describePreset(const Preset& p);
const char* codecName(CodecFamily c);   // "H.264", "HEVC", "ProRes", "AV1", "VP9", "VP8", "FFV1", "an image sequence", "an unknown codec"
const char* audioName(AudioFamily a);   // "AAC", "ALAC", "PCM", "FLAC", "Opus", "Vorbis"

// ---- the picture, as every backend makes it ------------------------------------------------------------------------------------------
// The whole-number upscale the preset asks for at a game height (1 = none): scaleMultiple, else the smallest N that makes
// `height` * N reach minLines.  The same rule buildFfmpegArgs applies (the tests hold the two to each other).
unsigned neutralScale(const NeutralPreset& n, unsigned height);
// The recorded size: the game's size times neutralScale, each odd side padded by one (black, on the right / bottom edge) to
// an even number, as ffmpeg's pad filter does for 4:2:0 and 4:2:2 output.
void neutralSize(const NeutralPreset& n, unsigned gameW, unsigned gameH, unsigned& outW, unsigned& outH);
// Average bit rate, in kilobits per second, for a preset that gives a quality and no rate (the same scale as CRF: a rise of 6
// halves it; about 0.1 bit per pixel at 23; 500 kbps to 100 Mbps).  Equal to what buildFfmpegArgs asks the "_mf" and
// OpenH264 encoders for, so a preset costs about the same on every backend.  `gameW` x `gameH` are the game's picture (before the
// upscale and the padding); a preset's own frame rate replaces `gameFps`.
long long neutralBitrateKbps(const NeutralPreset& n, unsigned gameW, unsigned gameH, double gameFps);
// The pixel aspect ratio (horizontal : vertical, each at most `limit`) that gives a `w` x `h` picture the display aspect `dar`
// (0 or less: square pixels).  The closest fraction with such small terms; 1:1 when the display aspect is the picture's own.
void neutralPixelAspect(double dar, unsigned w, unsigned h, unsigned limit, unsigned& num, unsigned& den);

// ---- what an OS backend can write ---------------------------------------------------------------------------------------------------------
struct OsContainerCaps {
    const char* container;           // "mp4", "mov"
    std::vector<CodecFamily> video;
    std::vector<AudioFamily> audio;
};

struct OsCaps {
    const char* name;                         // "the macOS encoder": how the sentences below name the backend
    std::vector<OsContainerCaps> containers;
    bool anyFps = false;                      // writes a frame rate other than the game's
    bool smoothScale = false;                 // writes a bilinear upscale
    bool prores4444 = true;                   // ProRes 4:4:4 as well as 4:2:2 HQ
};

// What AVFoundation / VideoToolbox writes (macOS): H.264 and HEVC in MP4 and MOV, ProRes in MOV; AAC in both, ALAC and PCM in MOV.
// Data only, so every platform can test it.
const OsCaps& avfCaps();
// What Media Foundation writes (Windows): H.264 and HEVC in MP4, with AAC.  Data only, so every platform can test it.
const OsCaps& mfCaps();

// Why `p` cannot be recorded by the backend described by `caps`; one plain sentence each, empty when it can.  Every sentence
// says what to change or that the ffmpeg backend does it.  The speed and the pixel format are ignored (they are ffmpeg's
// encoder words), not reported.  Format problems that no backend could take (a bad container name) are presetErrors' job.
std::vector<std::string> osPresetErrors(const Preset& p, const OsCaps& caps);
// What the OS backend ignores in a preset that it otherwise writes (not errors): the sentences to show beside the choice.
std::vector<std::string> osPresetNotes(const Preset& p, const OsCaps& caps);
// Whether the sentences may offer "set the recording backend to ffmpeg" as the way out: false in an edition that has no ffmpeg (the Mac App
// Store).  Set once at start; true until then.
void setFfmpegAlternative(bool available);

}  // namespace vj::rec
