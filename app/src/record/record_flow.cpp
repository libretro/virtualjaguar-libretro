#include "record/record_flow.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "record/path_utf8.h"
#include "record/record_edition.h"
#if VJ_RECORD_FFMPEG
#include "record/ffmpeg_args.h"
#endif

namespace vj::rec {

namespace {

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x(suffix);
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}

#if VJ_RECORD_FFMPEG
struct Candidate {
    const char* name;
    const char* what;   // shown after the name
};

// The video encoders worth offering, hardware first.  ffmpeg lists hundreds (audio, subtitle, obscure video); a recording
// uses one of these.
const Candidate kHardware[] = {
    {"h264_videotoolbox", "H.264"}, {"h264_nvenc", "H.264"}, {"h264_qsv", "H.264"}, {"h264_amf", "H.264"},
    {"h264_vaapi", "H.264"},        {"h264_mf", "H.264"},    {"hevc_videotoolbox", "HEVC"}, {"hevc_nvenc", "HEVC"},
    {"hevc_qsv", "HEVC"},           {"hevc_amf", "HEVC"},    {"hevc_vaapi", "HEVC"},        {"av1_nvenc", "AV1"},
    {"av1_qsv", "AV1"},             {"av1_amf", "AV1"},      {"av1_vaapi", "AV1"},   {"prores_videotoolbox", "ProRes"},
};
const Candidate kSoftware[] = {
    {"libx264", "H.264"},   {"libopenh264", "H.264"}, {"libx265", "HEVC"},   {"libsvtav1", "AV1"}, {"libvpx-vp9", "VP9"},
    {"ffv1", "lossless"},   {"prores_ks", "ProRes"}, {"png", "images"},
};
#endif   // VJ_RECORD_FFMPEG

// WebM (the Matroska subset browsers play) holds only these; ffmpeg's webm muxer refuses anything else.
bool webmVideo(const std::string& e)
{
    return e.compare(0, 6, "libvpx") == 0 || e.find("vp8") != std::string::npos || e.find("vp9") != std::string::npos ||
           e.find("av1") != std::string::npos;
}

bool webmAudio(const std::string& c)
{
    return c == "libopus" || c == "opus" || c == "libvorbis" || c == "vorbis";
}

bool inList(const std::vector<std::string>& v, const std::string& s)
{
    return std::find(v.begin(), v.end(), s) != v.end();
}

std::string withSeparator(std::string dir)
{
    if (dir.empty() || dir.back() == '/' || dir.back() == '\\') return dir;
    dir += (dir.find('\\') != std::string::npos && dir.find('/') == std::string::npos) ? '\\' : '/';
    return dir;
}

}  // namespace

bool isHardwareEncoder(const std::string& e)
{
    for (const char* sfx : {"_videotoolbox", "_nvenc", "_qsv", "_amf", "_vaapi", "_mf"})
        if (endsWith(e, sfx)) return true;
    return false;
}

std::string formatDuration(int64_t ns)
{
    const int64_t total = ns > 0 ? ns / 1000000000LL : 0;
    const long long h = (long long)(total / 3600), m = (long long)(total / 60 % 60), s = (long long)(total % 60);
    char buf[48];
    if (h > 0) std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", h, m, s);
    else std::snprintf(buf, sizeof buf, "%02lld:%02lld", m, s);
    return buf;
}

std::string indicatorTail(const Stats& s)
{
    std::string t = formatDuration(s.durationNs);
    const uint64_t lost = s.droppedFrames + s.skippedFrames;
    if (lost > 0) t += "  " + std::to_string((unsigned long long)lost) + " dropped";
    return t;
}

std::string formatIndicator(const Stats& s, bool paused)
{
    return std::string(paused ? "PAUSED " : "REC ") + indicatorTail(s);
}

std::string streamIndicatorText(StreamState state, int64_t ns, int attempt, int maxAttempts, uint64_t dropped)
{
    std::string t;
    switch (state) {
    case StreamState::Starting: t = "CONNECTING\xE2\x80\xA6"; break;
    case StreamState::Live: t = "LIVE " + formatDuration(ns); break;
    case StreamState::Reconnecting:
        t = "RECONNECTING\xE2\x80\xA6";
        if (attempt > 0) t += " " + std::to_string(attempt) + "/" + std::to_string(maxAttempts);
        break;
    default: return {};
    }
    if (dropped > 0) t += "  " + std::to_string((unsigned long long)dropped) + " dropped";
    return t;
}

#if VJ_RECORD_FFMPEG
std::string chooseEncoder(const std::string& wanted, FfmpegInfo& info, const std::atomic<bool>* cancel)
{
    for (;;) {
        const std::string e = resolveEncoder(wanted, info);
        if (e.empty() || !isHardwareEncoder(e) || info.hw.count(e)) return e;
        if (cancel && cancel->load()) return {};
        testHardwareEncoder(info, e, cancel);   // records Usable / Unusable: the next resolve either keeps e or moves on
    }
}
#endif

const char* const kIndicatorFinishing = "Finishing\xE2\x80\xA6";
const char* const kIndicatorChecking = "Checking ffmpeg\xE2\x80\xA6";

std::string indicatorText(Phase phase, const Stats& s, bool paused)
{
    switch (phase) {
    case Phase::Checking: return kIndicatorChecking;
    case Phase::Finishing: return kIndicatorFinishing;
    case Phase::Recording: return formatIndicator(s, paused);
    case Phase::Idle: break;
    }
    return {};
}

// ---- the state machine -------------------------------------------------------------------------------------------------
FlowAct Flow::toggle(bool gameLoaded, bool ready, bool stream)
{
    switch (phase_) {
    case Phase::Finishing: return FlowAct::Ignored;
    case Phase::Recording:
        phase_ = Phase::Finishing;
        wantStart_ = false;
        stream_ = false;
        return FlowAct::StopNow;
    case Phase::Checking:
        if (!gameLoaded) {
            wantStart_ = false;
            stream_ = false;
            return FlowAct::NeedGame;
        }
        wantStart_ = !wantStart_;
        stream_ = wantStart_ && stream;   // armed by this toggle: its own mode; cancelled: nothing is left behind
        return wantStart_ ? FlowAct::None : FlowAct::CancelStart;
    case Phase::Idle: break;
    }
    if (!gameLoaded) return FlowAct::NeedGame;
    stream_ = stream;
    if (!ready) {
        phase_ = Phase::Checking;
        wantStart_ = true;
        return FlowAct::BeginCheck;
    }
    return FlowAct::StartNow;
}

void Flow::beginBackgroundCheck()
{
    if (phase_ == Phase::Idle) {
        phase_ = Phase::Checking;
        wantStart_ = false;
    }
}

bool Flow::checkDone(bool gameLoaded)
{
    if (phase_ != Phase::Checking) return false;
    phase_ = Phase::Idle;
    const bool go = wantStart_ && gameLoaded;
    wantStart_ = false;
    if (!go) stream_ = false;   // (when go, stream() still says what to start until the next toggle)
    return go;
}

void Flow::started(bool ok)
{
    if (phase_ == Phase::Idle && ok) phase_ = Phase::Recording;
}

FlowAct Flow::failed()
{
    if (phase_ != Phase::Recording) return FlowAct::None;
    phase_ = Phase::Finishing;
    return FlowAct::StopNow;
}

// ---- encoders ------------------------------------------------------------------------------------------------------------------
#if VJ_RECORD_FFMPEG
std::vector<EncoderChoice> encoderChoices(const FfmpegInfo& info)
{
    std::vector<EncoderChoice> out;
    out.push_back({"auto-h264", "Automatic (H.264)", false, true, false});
    out.push_back({"auto-hevc", "Automatic (HEVC)", false, true, false});
    for (const Candidate& c : kHardware) {
        if (!info.encoders.count(c.name)) continue;
        EncoderChoice e;
        e.value = c.name;
        e.hardware = true;
        e.label = std::string(c.name) + " (" + c.what + ", hardware)";
        const auto it = info.hw.find(c.name);
        if (it == info.hw.end() || it->second.first == HwState::Untested) {
            e.enabled = false;
            e.checking = true;
            e.label += " (checking\xE2\x80\xA6)";
        } else if (it->second.first == HwState::Unusable) {
            e.enabled = false;
            e.label += ": unavailable";
            if (!it->second.second.empty()) e.label += ", " + it->second.second;
        }
        out.push_back(std::move(e));
    }
    for (const Candidate& c : kSoftware) {
        if (!info.encoders.count(c.name)) continue;
        EncoderChoice e;
        e.value = c.name;
        e.label = std::string(c.name) + " (" + c.what + ")";
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<std::string> untestedHardware(const FfmpegInfo& info)
{
    std::vector<std::string> v;
    for (const Candidate& c : kHardware) {
        if (!info.encoders.count(c.name)) continue;
        const auto it = info.hw.find(c.name);
        if (it == info.hw.end() || it->second.first == HwState::Untested) v.push_back(c.name);
    }
    return v;
}
#endif   // VJ_RECORD_FFMPEG

// ---- presets -------------------------------------------------------------------------------------------------------------------
const std::vector<std::string>& containerChoices()
{
    static const std::vector<std::string> v = {"mp4", "mkv", "mov", "webm", "images"};
    return v;
}

std::vector<std::string> presetErrors(const Preset& p) { return presetErrors(p, BackendKind::Ffmpeg); }

std::vector<std::string> presetErrors(const Preset& p, BackendKind backend)
{
#if VJ_RECORD_FFMPEG
    const bool ff = backend == BackendKind::Ffmpeg;
#else
    const bool ff = false;
#endif
    // ff: the ffmpeg rules (an edition without ffmpeg holds every preset to the OS rules): its containers, its encoder names, its speed words
    std::vector<std::string> e;
    if (p.name.empty()) e.push_back("Give the preset a name.");
    if (!inList(containerChoices(), p.container)) e.push_back("Pick a container.");
    if (p.videoEncoder.empty()) e.push_back("Pick a video encoder.");
    if (p.quality < 0 || p.quality > 63) e.push_back("Quality is a number from 0 (best) to 63.");
    if (p.bitrateKbps < 0 || p.bitrateKbps > 500000) e.push_back("Bitrate is 0 (use the quality) or a number of kilobits per second.");
    if (p.scaleMultiple < 0 || p.scaleMultiple > 8) e.push_back("Scale is 0 (off) up to 8 times.");
    if (p.minLines < 0 || p.minLines > 4320) e.push_back("Minimum height is 0 (off) up to 4320 lines.");
    if (p.fps != 0 && (p.fps < 1 || p.fps > 240)) e.push_back("Frame rate is 0 (the game's own) or from 1 to 240.");
    if (p.audioKbps < 0 || p.audioKbps > 640) e.push_back("Audio bitrate is a number from 0 to 640 kilobits per second.");
    if (p.container == "images" && p.imageFormat != "png" && p.imageFormat != "jpg" && p.imageFormat != "webp")
        e.push_back("Pick an image format: png, jpg or webp.");
    if (ff && p.container == "webm") {
        if (!p.videoEncoder.empty() && !webmVideo(p.videoEncoder))
            e.push_back("WebM holds only VP8, VP9 or AV1 video: pick one of those encoders, or another container.");
        if (!webmAudio(p.audioCodec)) e.push_back("WebM holds only Opus or Vorbis audio: set the audio codec to libopus or libvorbis.");
    }
    // The speed goes to the encoder as its -preset; an auto pick may be any H.264 / HEVC encoder, and every one of them takes the x264 words.
    if (ff && p.container != "images" && !p.videoEncoder.empty()) {
        const bool autoPick = p.videoEncoder == "auto-h264" || p.videoEncoder == "auto-hevc";
#if VJ_RECORD_FFMPEG
        const std::string bad = speedError(autoPick ? std::string("libx264") : p.videoEncoder, p.speed);
        if (!bad.empty()) e.push_back(bad);
#else
        (void)autoPick;
#endif
    }
    if (p.extraArgs.find('\n') != std::string::npos || p.extraArgs.find('\r') != std::string::npos) {
        e.push_back("Extra arguments go on one line.");
    }
    // The OS backend's own capabilities: what it cannot write is said here, in the same list, so the label and the Start check agree.
    if (!ff) {
        const OsCaps& caps = osCaps();
        const std::vector<std::string> os = caps.containers.empty()
            ? std::vector<std::string>{"This system has no built-in video encoder to record with. Set the recording backend to ffmpeg."}
            : osPresetErrors(p, caps);
        e.insert(e.end(), os.begin(), os.end());
    }
    return e;
}

std::string presetBlockReason(const Preset& p) { return presetBlockReason(p, BackendKind::Ffmpeg); }

std::string presetBlockReason(const Preset& p, BackendKind backend)
{
    const std::vector<std::string> e = presetErrors(p, backend);
    return e.empty() ? std::string() : e.front();
}

Preset withEncoderOverride(const Preset& p, const std::string& encoderOverride)
{
    Preset q = p;
    if (!encoderOverride.empty()) q.videoEncoder = encoderOverride;
    return q;
}

std::string presetChoiceLabel(const Preset& p, const std::string& encoderOverride) { return presetChoiceLabel(p, encoderOverride, BackendKind::Ffmpeg); }

std::string presetChoiceLabel(const Preset& p, const std::string& encoderOverride, BackendKind backend)
{
    const Preset used = withEncoderOverride(p, encoderOverride);
    if (!presetBlockReason(used, backend).empty()) {
        // A built-in the OS encoder cannot write is not broken: it needs ffmpeg (which an edition without it does not have).
#if VJ_RECORD_FFMPEG
        if (p.builtin && backend == BackendKind::Os) return p.name + "  (needs ffmpeg)";
#else
        if (p.builtin && backend == BackendKind::Os) return p.name + "  (not available here)";
#endif
        return p.name + "  (needs fixing)";
    }
    return p.name + (p.builtin ? "  (built in)" : "");
}

std::string presetChoiceLabel(const Preset& p)
{
    if (!presetBlockReason(p).empty()) return p.name + "  (needs fixing)";
    return p.name + (p.builtin ? "  (built in)" : "");
}

// ---- small decisions the screens make ---------------------------------------------------------------------------------------------
bool pauseRequestShown(Phase phase, bool pauseRequested) { return phase == Phase::Recording && pauseRequested; }

std::string savedToastText(const std::string& path, bool tvMode)
{
    const size_t cut = path.find_last_of("/\\");
    const std::string name = cut == std::string::npos ? path : path.substr(cut + 1);
    if (!tvMode || cut == std::string::npos) return "Saved " + name;
    return "Saved " + name + " in " + folderToOpen(path.substr(0, cut + 1));
}

double savedToastSeconds(bool tvMode) { return tvMode ? 10.0 : 5.0; }

std::string folderToOpen(const std::string& folder)
{
    std::string f = folder;
    while (f.size() > 1 && (f.back() == '/' || f.back() == '\\') && !(f.size() == 3 && f[1] == ':')) f.pop_back();
    return f;
}

std::string folderToReveal(const std::string& folder)
{
    const std::string f = folderToOpen(folder);
    return f.empty() ? f : absoluteOperand(f);
}

// ---- folder -------------------------------------------------------------------------------------------------------------------
std::string recordingFolder(const std::string& configured, const std::string& videos, bool portable, const std::string& root)
{
    if (!configured.empty()) return withSeparator(configured);
    if (!portable && !videos.empty()) return withSeparator(videos) + "Virtual Jaguar/";
    return withSeparator(root) + "recordings/";
}

bool folderWritable(const std::string& folder)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    for (int n = 0; n < 100; ++n) {
        const std::string probe = folder + ".vj-write-test" + (n ? "-" + std::to_string(n) : std::string());
        const fs::path path = pathFromUtf8(probe);
        if (fs::exists(path, ec)) continue;   // somebody's file: not ours to open, truncate or remove
        {
            std::ofstream f(path, std::ios::binary);
            if (!f) return false;
        }
        fs::remove(path, ec);
        return true;
    }
    return false;
}

}  // namespace vj::rec
