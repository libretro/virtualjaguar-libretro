#include "record/preset_neutral.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace vj::rec {

namespace {

bool startsWith(const std::string& s, const char* prefix) { return s.compare(0, std::char_traits<char>::length(prefix), prefix) == 0; }

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x(suffix);
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}

bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

CodecFamily codecOf(const std::string& e)
{
    if (e == "auto-h264" || e == "libx264" || e == "libopenh264" || startsWith(e, "h264_")) return CodecFamily::H264;
    if (e == "auto-hevc" || e == "libx265" || startsWith(e, "hevc_")) return CodecFamily::HEVC;
    if (startsWith(e, "prores")) return CodecFamily::ProRes;
    if (e == "libsvtav1" || e == "libaom-av1" || e == "librav1e" || startsWith(e, "av1_")) return CodecFamily::AV1;
    if (e == "libvpx-vp9" || startsWith(e, "vp9_")) return CodecFamily::VP9;
    if (e == "libvpx" || e == "vp8_vaapi") return CodecFamily::VP8;
    if (e == "ffv1") return CodecFamily::FFV1;
    return CodecFamily::Unknown;
}

HwPref hwOf(const std::string& e)
{
    // The "auto-*" picks and the Media Foundation encoders ("_mf": hardware where the machine has it) leave the choice to the platform.
    if (startsWith(e, "auto-") || endsWith(e, "_mf")) return HwPref::Auto;
    if (endsWith(e, "_videotoolbox") || endsWith(e, "_nvenc") || endsWith(e, "_qsv") || endsWith(e, "_amf") || endsWith(e, "_vaapi"))
        return HwPref::Hardware;
    if (startsWith(e, "lib") || e == "prores_ks" || e == "ffv1") return HwPref::Software;
    return HwPref::Auto;
}

AudioFamily audioOf(const std::string& a)
{
    if (a.empty()) return AudioFamily::None;
    if (a == "aac" || a == "libfdk_aac" || a == "aac_at") return AudioFamily::AAC;
    if (a == "alac") return AudioFamily::ALAC;
    if (startsWith(a, "pcm_")) return AudioFamily::PCM;
    if (a == "flac") return AudioFamily::FLAC;
    if (a == "libopus" || a == "opus") return AudioFamily::Opus;
    if (a == "libvorbis" || a == "vorbis") return AudioFamily::Vorbis;
    return AudioFamily::Unknown;
}

// A pixel format that keeps full-resolution colour: the ProRes 4:4:4 profile.
bool fullChroma(const std::string& pixFmt)
{
    return has(pixFmt, "444") || startsWith(pixFmt, "gbr") || startsWith(pixFmt, "rgb") || startsWith(pixFmt, "bgr") || startsWith(pixFmt, "yuva");
}

std::string upper(std::string s)
{
    for (char& c : s) c = (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c;
    return s;
}

template <class T>
bool listed(const std::vector<T>& v, T x)
{
    return std::find(v.begin(), v.end(), x) != v.end();
}

}  // namespace

NeutralPreset describePreset(const Preset& p)
{
    NeutralPreset n;
    n.container = p.container;
    n.quality = p.quality;
    n.bitrateKbps = p.bitrateKbps;
    n.scaleMultiple = p.scaleMultiple;
    n.minLines = p.minLines;
    n.scaleSmooth = p.scaleSmooth;
    n.fps = p.fps;
    n.audioKbps = p.audioKbps;
    n.imageFormat = p.imageFormat;
    n.rawEncoder = p.videoEncoder;
    n.rawAudio = p.audioCodec;
    n.hasExtraArgs = p.extraArgs.find_first_not_of(" \t") != std::string::npos;
    if (p.container == "images") {
        n.codec = CodecFamily::Image;
        n.hw = HwPref::Software;
    } else {
        n.codec = codecOf(p.videoEncoder);
        n.hw = hwOf(p.videoEncoder);
    }
    n.lossless4444 = n.codec == CodecFamily::ProRes && fullChroma(p.pixFmt);
    n.audio = audioOf(p.audioCodec);
    return n;
}

const char* codecName(CodecFamily c)
{
    switch (c) {
    case CodecFamily::H264: return "H.264";
    case CodecFamily::HEVC: return "HEVC";
    case CodecFamily::ProRes: return "ProRes";
    case CodecFamily::AV1: return "AV1";
    case CodecFamily::VP9: return "VP9";
    case CodecFamily::VP8: return "VP8";
    case CodecFamily::FFV1: return "FFV1";
    case CodecFamily::Image: return "an image sequence";
    case CodecFamily::Unknown: break;
    }
    return "an unknown codec";
}

const char* audioName(AudioFamily a)
{
    switch (a) {
    case AudioFamily::AAC: return "AAC";
    case AudioFamily::ALAC: return "ALAC";
    case AudioFamily::PCM: return "PCM";
    case AudioFamily::FLAC: return "FLAC";
    case AudioFamily::Opus: return "Opus";
    case AudioFamily::Vorbis: return "Vorbis";
    case AudioFamily::None:
    case AudioFamily::Unknown: break;
    }
    return "this audio codec";
}

unsigned neutralScale(const NeutralPreset& n, unsigned height)
{
    if (n.scaleMultiple > 0) return unsigned(n.scaleMultiple);
    unsigned scale = 1;
    if (n.minLines > 0 && height > 0)
        while (height * scale < unsigned(n.minLines)) ++scale;
    return scale;
}

void neutralSize(const NeutralPreset& n, unsigned gameW, unsigned gameH, unsigned& outW, unsigned& outH)
{
    const unsigned s = neutralScale(n, gameH);
    outW = gameW * s;
    outH = gameH * s;
    outW += outW & 1u;
    outH += outH & 1u;
}

long long neutralBitrateKbps(const NeutralPreset& n, unsigned gameW, unsigned gameH, double gameFps)
{
    const double fps = n.fps > 0 ? n.fps : gameFps;
    const unsigned s = neutralScale(n, gameH);
    const double px = double(gameW) * s * double(gameH) * s;
    const double kbps = px * (fps > 0 ? fps : 60.0) * 0.1 * std::pow(2.0, (23.0 - n.quality) / 6.0) / 1000.0;
    return std::clamp((long long)std::llround(kbps), 500LL, 100000LL);
}

void neutralPixelAspect(double dar, unsigned w, unsigned h, unsigned limit, unsigned& num, unsigned& den)
{
    num = den = 1;
    if (!(dar > 0) || w == 0 || h == 0 || limit == 0) return;
    const double r = dar * double(h) / double(w);   // SAR = DAR / (w / h)
    // The smallest denominator whose fraction is within 1e-5 of the ratio (a display aspect given as a float is only that exact), else the closest.
    double best = 1e300;
    for (unsigned d = 1; d <= limit; ++d) {
        const double nn = std::floor(r * d + 0.5);
        if (nn < 1 || nn > double(limit)) continue;
        const double err = std::fabs(nn / d - r) / r;
        if (err < best) {
            best = err;
            num = unsigned(nn);
            den = d;
        }
        if (err < 1e-5) return;
    }
}

const OsCaps& avfCaps()
{
    static const OsCaps caps = {
        "The macOS encoder",
        {
            {"mp4", {CodecFamily::H264, CodecFamily::HEVC}, {AudioFamily::AAC}},
            {"mov", {CodecFamily::H264, CodecFamily::HEVC, CodecFamily::ProRes}, {AudioFamily::AAC, AudioFamily::ALAC, AudioFamily::PCM}},
        },
        false,   // anyFps
        false,   // smoothScale
        true,    // prores4444
    };
    return caps;
}

const OsCaps& mfCaps()
{
    static const OsCaps caps = {
        "The Windows encoder",
        {
            {"mp4", {CodecFamily::H264, CodecFamily::HEVC}, {AudioFamily::AAC}},
        },
        false,   // anyFps
        false,   // smoothScale
        false,   // prores4444
    };
    return caps;
}

namespace {
std::atomic<bool> g_ffmpegAlternative{true};   // set once at start, read from the UI and the headless run
}  // namespace

void setFfmpegAlternative(bool available) { g_ffmpegAlternative = available; }

std::vector<std::string> osPresetErrors(const Preset& p, const OsCaps& caps)
{
    std::vector<std::string> e;
    const NeutralPreset n = describePreset(p);
    const std::string who = caps.name;
    const std::string orFfmpeg = g_ffmpegAlternative ? ", or set the recording backend to ffmpeg" : "";

    std::string writes;   // "MP4 or MOV"
    std::vector<CodecFamily> anyVideo;
    std::vector<AudioFamily> anyAudio;
    for (const OsContainerCaps& c : caps.containers) {
        writes += (writes.empty() ? "" : " or ") + upper(c.container);
        for (CodecFamily f : c.video)
            if (!listed(anyVideo, f)) anyVideo.push_back(f);
        for (AudioFamily a : c.audio)
            if (!listed(anyAudio, a)) anyAudio.push_back(a);
    }

    std::string pickVideo;   // "H.264, HEVC or ProRes"
    for (size_t i = 0; i < anyVideo.size(); ++i)
        pickVideo += std::string(i == 0 ? "" : i + 1 == anyVideo.size() ? " or " : ", ") + codecName(anyVideo[i]);
    // The container that takes a codec the preset's own container does not ("MOV").
    const auto videoHome = [&](CodecFamily f) {
        for (const OsContainerCaps& c : caps.containers)
            if (listed(c.video, f)) return upper(c.container);
        return std::string();
    };
    const auto audioHome = [&](AudioFamily a) {
        for (const OsContainerCaps& c : caps.containers)
            if (listed(c.audio, a)) return upper(c.container);
        return std::string();
    };
    std::string useAudio = "Use aac";   // "Use aac (or alac or pcm_s16le in MOV)"
    {
        std::string more, home;
        for (AudioFamily a : anyAudio) {
            const char* word = a == AudioFamily::ALAC ? "alac" : a == AudioFamily::PCM ? "pcm_s16le" : nullptr;
            if (!word) continue;
            more += std::string(more.empty() ? "" : " or ") + word;
            home = audioHome(a);
        }
        if (!more.empty()) useAudio += " (or " + more + " in " + home + ")";
    }

    if (n.container == "images") {
        e.push_back(who + " writes " + writes + " files, not image sequences. Pick a " + writes + " container" + orFfmpeg + ".");
        return e;   // the codec and audio of an image sequence are not the preset's own
    }
    const OsContainerCaps* cc = nullptr;
    for (const OsContainerCaps& c : caps.containers)
        if (n.container == c.container) cc = &c;
    if (!cc) {
        e.push_back(who + " cannot write " + upper(n.container) + " files. Pick " + writes + orFfmpeg + ".");
    }

    // The codec, against the container when the OS writes it, else against anything it writes (so the sentence is still true).
    const std::vector<CodecFamily>& video = cc ? cc->video : anyVideo;
    if (n.codec == CodecFamily::Unknown) {
        e.push_back(who + " does not know the video encoder \"" + n.rawEncoder + "\". Pick " + pickVideo + orFfmpeg + ".");
    } else if (!listed(video, n.codec)) {
        if (cc && listed(anyVideo, n.codec)) {
            e.push_back(std::string(codecName(n.codec)) + " goes in a " + videoHome(n.codec) + " file, not " + upper(n.container) + ": pick the " + videoHome(n.codec) + " container" + orFfmpeg + ".");
        } else {
            e.push_back(who + " cannot encode " + codecName(n.codec) + " video. Pick " + pickVideo + orFfmpeg + ".");
        }
    }
    if (n.codec == CodecFamily::ProRes && n.lossless4444 && !caps.prores4444)
        e.push_back(who + " writes only the 4:2:2 ProRes profile: use a 4:2:2 pixel format" + orFfmpeg + ".");

    const std::vector<AudioFamily>& audio = cc ? cc->audio : anyAudio;
    if (n.audio == AudioFamily::None || n.audio == AudioFamily::Unknown) {
        e.push_back(who + " does not know the audio codec \"" + n.rawAudio + "\". " + useAudio + orFfmpeg + ".");
    } else if (!listed(audio, n.audio)) {
        if (cc && listed(anyAudio, n.audio)) {
            e.push_back(std::string(audioName(n.audio)) + " audio goes in a " + audioHome(n.audio) + " file, not " + upper(n.container) + ": use aac, or pick the " + audioHome(n.audio) + " container" + orFfmpeg + ".");
        } else {
            e.push_back(who + " cannot encode " + audioName(n.audio) + " audio. " + useAudio + orFfmpeg + ".");
        }
    }

    if (n.fps > 0 && !caps.anyFps)
        e.push_back(who + " records at the game's own frame rate: set the preset's frame rate to 0" + orFfmpeg + ".");
    if (n.scaleSmooth && !caps.smoothScale)
        e.push_back(who + " scales up in whole steps without smoothing: turn off Smooth scaling" + orFfmpeg + ".");
    return e;
}

// Not errors: what this backend leaves out of the preset.  The extra ffmpeg arguments are an expert field of the ffmpeg backend; a preset
// shared between editions keeps them (nothing is stripped from the file), and the OS backend ignores them and says so.
std::vector<std::string> osPresetNotes(const Preset& p, const OsCaps& caps)
{
    std::vector<std::string> n;
    if (describePreset(p).hasExtraArgs)
        n.push_back(std::string("The extra ffmpeg arguments of this preset are not used by ") + caps.name + ".");
    return n;
}

}  // namespace vj::rec
