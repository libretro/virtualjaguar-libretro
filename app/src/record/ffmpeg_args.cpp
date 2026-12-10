#include "record/ffmpeg_args.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <locale>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace vj::rec {

namespace {

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x(suffix);
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}

// Always a dot, whatever LC_NUMERIC / the global C++ locale say.
std::string fixed6(double v)
{
    std::ostringstream o;
    o.imbue(std::locale::classic());
    o.setf(std::ios::fixed);
    o.precision(6);
    o << v;
    return o.str();
}

// image2 reads every '%' in the output name as a format specifier.
std::string escapePercent(const std::string& s)
{
    std::string r;
    for (char c : s) {
        r += c;
        if (c == '%') r += '%';
    }
    return r;
}

bool chroma420or422(const std::string& pixFmt)
{
    return pixFmt.find("420") != std::string::npos || pixFmt.find("422") != std::string::npos ||
           pixFmt == "nv12" || pixFmt == "nv21" || pixFmt == "p010le";
}

// The video encoder name for the images container.
std::string imageEncoder(const std::string& fmt)
{
    if (fmt == "jpg" || fmt == "jpeg") return "mjpeg";
    if (fmt == "webp") return "libwebp";
    return "png";
}

void push(std::vector<std::string>& a, std::initializer_list<const char*> items)
{
    for (const char* i : items) a.push_back(i);
}

bool startsWith(const std::string& s, const char* prefix)
{
    const std::string x(prefix);
    return s.compare(0, x.size(), x) == 0;
}

bool isHevc(const std::string& encoder)
{
    return encoder == "libx265" || startsWith(encoder, "hevc_");
}

// A YUV output: converted and tagged as BT.709 limited range (an RGB output, FFV1's bgr0 or PNG, is left alone).
bool yuvOutput(const std::string& pixFmt)
{
    if (startsWith(pixFmt, "yuvj")) return false;   // full range: the tags below would lie
    return startsWith(pixFmt, "yuv") || pixFmt == "nv12" || pixFmt == "nv21" || pixFmt == "p010le";
}

// The kilobits per second a quality stands for, for the encoders that take only a bitrate (libopenh264 has no CRF, nor does the
// Media Foundation one).  The same scale as CRF: a rise of 6 halves it; about 0.1 bit per pixel at 23.  500 kbps to 100 Mbps.
long long bitrateFromQuality(const Preset& p, const Format& f, unsigned scale)
{
    const double fps = p.fps > 0 ? p.fps : f.fps;
    const double px = double(f.width) * scale * double(f.height) * scale;
    const double kbps = px * (fps > 0 ? fps : 60.0) * 0.1 * std::pow(2.0, (23.0 - p.quality) / 6.0) / 1000.0;
    return std::clamp((long long)std::llround(kbps), 500LL, 100000LL);
}

// How an encoder takes the preset's speed word (#1277).  The words a preset holds are x264's; the encoders disagree on what they
// accept, and an unknown value makes ffmpeg refuse to start (checked against ffmpeg 9.1: libx264 and libx265 both fail with
// "Error setting preset/tune", libsvtav1 with "Unable to parse preset option value").
//   X264    libx264, libx265: ultrafast superfast veryfast faster fast medium slow slower veryslow placebo, as they are
//   Nvenc   *_nvenc: p1 (fastest) .. p7; the x264 words are mapped onto it (fast, medium and slow are NVENC's own legacy words)
//   Qsv     *_qsv: veryfast faster fast medium slow slower veryslow (ffmpeg's qsvenc target-usage names); ultrafast / superfast
//           become veryfast, placebo veryslow
//   Svt     libsvtav1: a number 0 (slowest) .. 13 (13 needs a recent SVT-AV1 library); the x264 words are mapped onto it
//   Vpx     libvpx-vp9, libvpx: no -preset (ffmpeg ignores it silently); -cpu-used -8..8 is the speed (checked on ffmpeg 9.1: 9 and -9 are
//           refused).  The x264 words map to 5 (fastest) .. 0 (slowest, best quality) -- the range libvpx's default "good" deadline uses
//   None    no -preset option, or one that does nothing (VideoToolbox, VAAPI, AMF, Media Foundation, OpenH264, VP9 -- libvpx has
//           -speed / -cpu-used and no -preset -- and the lossless and intra codecs): the speed is not passed, and not an error
//   Other   an encoder this code does not know: passed as it is, unchecked
enum class SpeedKind { X264, Nvenc, Qsv, Svt, Vpx, None, Other };

SpeedKind speedKind(const std::string& e)
{
    if (e == "libx264" || e == "libx265") return SpeedKind::X264;
    if (e == "libsvtav1") return SpeedKind::Svt;
    if (endsWith(e, "_nvenc")) return SpeedKind::Nvenc;
    if (endsWith(e, "_qsv")) return SpeedKind::Qsv;
    if (e == "libvpx-vp9" || e == "libvpx") return SpeedKind::Vpx;
    if (e == "libopenh264" || e == "ffv1" || e == "png" || startsWith(e, "prores") ||
        endsWith(e, "_mf") || endsWith(e, "_videotoolbox") || endsWith(e, "_vaapi") || endsWith(e, "_amf"))
        return SpeedKind::None;
    return SpeedKind::Other;
}

const char* const kX264Words[] = {"ultrafast", "superfast", "veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow", "placebo"};

bool isX264Word(const std::string& s)
{
    for (const char* w : kX264Words)
        if (s == w) return true;
    return false;
}

// The -preset to pass for the preset's speed, "" for none.  A word the encoder does not take is not passed either (presetErrors
// refuses it first; this keeps an unchecked caller from making ffmpeg fail).
std::string presetFor(const std::string& encoder, const std::string& speed)
{
    if (speed.empty()) return {};
    switch (speedKind(encoder)) {
    case SpeedKind::None: return {};
    case SpeedKind::Other: return speed;
    case SpeedKind::X264: return isX264Word(speed) ? speed : std::string();
    case SpeedKind::Nvenc: {
        if (speed.size() == 2 && speed[0] == 'p' && speed[1] >= '1' && speed[1] <= '7') return speed;
        // NVENC's legacy names: older ffmpeg builds take them, so a preset that used them keeps working unchanged.
        for (const char* w : {"default", "hq", "hp", "bd", "ll", "llhq", "llhp", "lossless", "losslesshp"})
            if (speed == w) return speed;
        static const char* const kMap[][2] = {{"ultrafast", "p1"}, {"superfast", "p1"}, {"veryfast", "p2"}, {"faster", "p3"},
                                              {"fast", "fast"},    {"medium", "medium"}, {"slow", "slow"},   {"slower", "p6"},
                                              {"veryslow", "p7"},  {"placebo", "p7"}};
        for (const auto& m : kMap)
            if (speed == m[0]) return m[1];
        return {};
    }
    case SpeedKind::Qsv: {
        if (speed == "ultrafast" || speed == "superfast") return "veryfast";
        if (speed == "placebo") return "veryslow";
        return isX264Word(speed) ? speed : std::string();
    }
    case SpeedKind::Vpx: {
        static const char* const kMap[][2] = {{"ultrafast", "5"}, {"superfast", "5"}, {"veryfast", "4"}, {"faster", "4"}, {"fast", "3"},
                                              {"medium", "2"},    {"slow", "1"},      {"slower", "1"},   {"veryslow", "0"}, {"placebo", "0"}};
        for (const auto& m : kMap)
            if (speed == m[0]) return m[1];
        // a number -8..8 as it is (leading zeros and a plus sign are not numbers here)
        const bool neg = speed[0] == '-';
        const std::string digits = neg ? speed.substr(1) : speed;
        if (digits.size() == 1 && digits[0] >= '0' && digits[0] <= '8') return neg && digits != "0" ? "-" + digits : digits;
        return {};
    }
    case SpeedKind::Svt: {
        static const char* const kMap[][2] = {{"ultrafast", "12"}, {"superfast", "11"}, {"veryfast", "10"}, {"faster", "9"},
                                              {"fast", "8"},       {"medium", "6"},     {"slow", "4"},      {"slower", "2"},
                                              {"veryslow", "1"},   {"placebo", "0"}};
        for (const auto& m : kMap)
            if (speed == m[0]) return m[1];
        if (speed.size() <= 2 && !speed.empty() && speed.find_first_not_of("0123456789") == std::string::npos && std::stoi(speed) <= 13)
            return std::to_string(std::stoi(speed));
        return {};
    }
    }
    return {};
}

// The user's extra arguments, split as splitExtraArgs says.
void appendExtra(std::vector<std::string>& a, const std::string& extra)
{
    for (std::string& e : splitExtraArgs(extra)) a.push_back(std::move(e));
}

void hwDeviceArgs(std::vector<std::string>& a, const std::string& encoder, const std::string& vaapiDevice)
{
    if (endsWith(encoder, "_vaapi")) {
        a.push_back("-vaapi_device");
        a.push_back(vaapiDevice.empty() ? kDefaultVaapiDevice : vaapiDevice);
    }
}

// Everything the encoder is told besides where the pictures come from and where the file goes: frame rate, filters, codec,
// quality, speed, pixel format, colour tags, aspect.  The recording and the hardware test use this one function, so a test that
// passes means the real arguments are accepted.
void videoEncodeArgs(std::vector<std::string>& a, const Preset& p, const Format& f, const std::string& encoder, bool images, bool inheritRate = false)
{
    const bool vaapi = endsWith(encoder, "_vaapi");
    const std::string q = std::to_string(p.quality);
    const bool yuv = !images && (vaapi || yuvOutput(p.pixFmt));

    const double rate = p.fps > 0 ? p.fps : f.fps;
    if (p.fps > 0 || (f.fps > 0 && !inheritRate)) {
        push(a, {"-fps_mode", "cfr", "-r"});
        a.push_back(fixed6(rate));
    } else if (f.fps > 0) {   // an export at the input's own rate: ffmpeg knows it exactly, where we only know the two decimals it prints
        push(a, {"-fps_mode", "cfr"});
    } else {                  // an input that states no frame rate (an export only): its own timestamps stand
        push(a, {"-fps_mode", "passthrough"});
    }

    // Video filter chain.
    std::vector<std::string> chain;
    const unsigned scale = f.prescaled ? 1u : presetScale(p, f.height);
    if (scale > 1) {
        const std::string n = std::to_string(scale);
        chain.push_back("scale=iw*" + n + ":ih*" + n + ":flags=" + (p.scaleSmooth ? "bilinear" : "neighbor"));
    }
    const bool oddOut = ((f.width * scale) % 2) != 0 || ((f.height * scale) % 2) != 0;
    if (oddOut && (vaapi || chroma420or422(p.pixFmt))) chain.push_back("pad=ceil(iw/2)*2:ceil(ih/2)*2");
    // The RGB picture becomes YUV here, by the BT.709 matrix and limited range the colour tags below promise (the conversion
    // ffmpeg would insert on its own uses BT.601).  setparams puts the tags on the frames: ffmpeg 7 and later take the colour
    // description from them, and ignore -color_primaries / -color_trc on the output (only the matrix and range survive).
    if (yuv) {
        chain.push_back("scale=out_color_matrix=bt709:out_range=tv");
        chain.push_back("setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv");
    }
    if (vaapi) {
        chain.push_back("format=nv12");
        chain.push_back("hwupload");
    }
    if (!chain.empty()) {
        std::string joined;
        for (size_t i = 0; i < chain.size(); ++i) joined += (i ? "," : "") + chain[i];
        a.push_back("-vf");
        a.push_back(joined);
    }

    a.push_back("-c:v");
    a.push_back(images ? imageEncoder(p.imageFormat) : encoder);
    // QuickTime and most players only open HEVC in MP4 / MOV when it is tagged hvc1 (ffmpeg's default tag is hev1).
    if (!images && isHevc(encoder) && (p.container == "mp4" || p.container == "mov")) push(a, {"-tag:v", "hvc1"});

    if (!images) {
        if (p.bitrateKbps > 0) {
            a.push_back("-b:v");
            a.push_back(std::to_string(p.bitrateKbps) + "k");
        } else if (encoder == "libx264" || encoder == "libx265" || encoder == "libsvtav1") {
            push(a, {"-crf"});
            a.push_back(q);
        } else if (encoder == "libopenh264" || endsWith(encoder, "_mf")) {
            a.push_back("-b:v");
            a.push_back(std::to_string(bitrateFromQuality(p, f, scale)) + "k");
        } else if (encoder == "libvpx-vp9") {
            push(a, {"-crf"});
            a.push_back(q);
            push(a, {"-b:v", "0"});
        } else if (endsWith(encoder, "_nvenc")) {
            push(a, {"-rc", "vbr", "-cq"});
            a.push_back(q);
        } else if (endsWith(encoder, "_qsv")) {
            push(a, {"-global_quality"});
            a.push_back(q);
        } else if (endsWith(encoder, "_amf")) {
            push(a, {"-rc", "cqp", "-qp_i"});
            a.push_back(q);
            push(a, {"-qp_p"});
            a.push_back(q);
        } else if (vaapi) {
            push(a, {"-qp"});
            a.push_back(q);
        } else if (encoder == "prores_ks" || encoder == "prores_videotoolbox") {   // 3 = 422 HQ in both; neither has a quality (the
            push(a, {"-profile:v", "3"});                                           // VideoToolbox one refuses -q:v)
        } else if (endsWith(encoder, "_videotoolbox")) {
            push(a, {"-q:v"});
            a.push_back(std::to_string(std::clamp(100 - 2 * p.quality, 1, 100)));
        } else if (encoder == "ffv1") {
            push(a, {"-level", "3"});
        }
    }
    const std::string preset = presetFor(encoder, p.speed);
    if (!preset.empty()) {
        a.push_back(speedKind(encoder) == SpeedKind::Vpx ? "-cpu-used" : "-preset");
        a.push_back(preset);
    }
    if (!vaapi && !p.pixFmt.empty()) {
        a.push_back("-pix_fmt");
        a.push_back(p.pixFmt);
    }
    if (yuv) push(a, {"-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv"});
    const double aspect = f.displayAspect > 0 ? double(f.displayAspect) : (f.height ? double(f.width) / f.height : 0);
    if (aspect > 0) {
        a.push_back("-aspect");
        a.push_back(fixed6(aspect));
    }
}

// The audio codec and its bitrate, shared by a recording and an export.
void audioEncodeArgs(std::vector<std::string>& a, const Preset& p)
{
    a.push_back("-c:a");
    a.push_back(p.audioCodec);
    if (p.audioCodec == "aac" || p.audioCodec == "libopus") {
        a.push_back("-b:a");
        a.push_back(std::to_string(p.audioKbps) + "k");
    }
}

}  // namespace

const char* const kDefaultVaapiDevice = "/dev/dri/renderD128";

unsigned presetScale(const Preset& p, unsigned height)
{
    unsigned scale = 1;
    if (p.scaleMultiple > 0) {
        scale = unsigned(p.scaleMultiple);
    } else if (p.minLines > 0 && height > 0) {
        while (height * scale < unsigned(p.minLines)) ++scale;
    }
    return scale;
}

std::vector<std::string> splitExtraArgs(const std::string& s)
{
    std::vector<std::string> out;
    std::string cur;
    bool have = false;    // an argument is under way: characters or a quote were seen (so a standalone "" is an empty argument, as before)
    bool quoted = false;  // inside double quotes
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"') {
            if (quoted && i + 1 < s.size() && s[i + 1] == '"') {   // "" inside quotes: one literal quote
                cur += '"';
                have = true;
                ++i;
            } else {
                quoted = !quoted;
                have = true;
            }
        } else if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (have) out.push_back(cur);
            cur.clear();
            have = false;
        } else {
            cur += c;   // backslashes and single quotes are ordinary everywhere
            have = true;
        }
    }
    if (have) out.push_back(cur);   // an unclosed double quote runs to the end
    return out;
}

std::string speedError(const std::string& encoder, const std::string& speed)
{
    if (speed.empty()) return {};
    const SpeedKind k = speedKind(encoder);
    if (k == SpeedKind::None || k == SpeedKind::Other || !presetFor(encoder, speed).empty()) return {};
    const std::string words = "ultrafast, superfast, veryfast, faster, fast, medium, slow, slower, veryslow or placebo";
    switch (k) {
    case SpeedKind::X264: return "Encoder speed \"" + speed + "\" is not one x264 and x265 take: use " + words + ".";
    case SpeedKind::Nvenc: return "Encoder speed \"" + speed + "\" is not one NVENC takes: use p1 (fastest) to p7, or one of " + words + ".";
    case SpeedKind::Qsv: return "Encoder speed \"" + speed + "\" is not one Intel Quick Sync takes: use veryfast, faster, fast, medium, slow, slower or veryslow.";
    case SpeedKind::Vpx: return "Encoder speed \"" + speed + "\" is not one VP9 takes: use a number from -8 to 8 (-cpu-used), or one of " + words + ".";
    case SpeedKind::Svt: return "Encoder speed \"" + speed + "\" is not one SVT-AV1 takes: use a number from 0 (slowest) to 13, or one of " + words + ".";
    default: break;
    }
    return {};
}

std::string videoEncoderFor(const Preset& p) { return p.container == "images" ? imageEncoder(p.imageFormat) : p.videoEncoder; }

std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out,
                                         const std::string& vaapiDevice)
{
    const bool images = p.container == "images";

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-y"});
    hwDeviceArgs(a, encoder, vaapiDevice);
    push(a, {"-f", "matroska", "-i", "pipe:0"});
    if (images) push(a, {"-map", "0:v"});
    videoEncodeArgs(a, p, f, encoder, images);

    if (images) {
        appendExtra(a, p.extraArgs);
        a.push_back(escapePercent(out) + "/frame_%06d." + p.imageFormat);
        push(a, {"-map", "0:a", "-c:a", "flac"});
        a.push_back(out + "/audio.flac");
        return a;
    }

    audioEncodeArgs(a, p);
    if (p.container == "mp4") {
        push(a, {"-movflags", "+frag_keyframe+empty_moov+default_base_moof"});
    } else if (p.container == "mov") {
        // All-intra codecs (ProRes) have a key frame on every frame: +frag_keyframe would make a fragment of each.
        push(a, {"-movflags", "+empty_moov+default_base_moof", "-frag_duration", "1000000"});
    }
    appendExtra(a, p.extraArgs);
    a.push_back(out);
    return a;
}

std::string probePixFmt(const std::string& encoder)
{
    // ProRes is a 4:2:2 / 4:4:4 codec and the Editing preset records it as yuv422p10le, so its test asks for that: the probe then
    // runs the format a recording would.  (On ffmpeg 9.1 / macOS prores_videotoolbox also took yuv420p, so this is not a fix for
    // a failure seen here: a test with a format the encoder is not meant for can only report it unusable wrongly.)
    if (startsWith(encoder, "prores")) return "yuv422p10le";
    return "yuv420p";
}

std::vector<std::string> buildExportArgs(const Preset& p, const InputInfo& in, const std::string& encoder, const std::string& inputPath, const std::string& out,
                                              const std::string& vaapiDevice)
{
    const bool images = p.container == "images";
    Format f;   // what the input is, where a recording has the game's
    f.width = in.width;
    f.height = in.height;
    f.fps = in.fps;
    f.displayAspect = in.displayAspect > 0 ? float(in.displayAspect) : 0.0f;

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-nostdin", "-y", "-progress", "pipe:1", "-nostats"});
    hwDeviceArgs(a, encoder, vaapiDevice);
    a.push_back("-i");
    a.push_back(inputPath);
    push(a, {"-map", "0:V:0"});
    if (!images && in.hasAudio) push(a, {"-map", "0:a:0"});
    videoEncodeArgs(a, p, f, encoder, images, true);

    if (images) {
        appendExtra(a, p.extraArgs);
        a.push_back(escapePercent(out) + "/frame_%06d." + p.imageFormat);
        if (in.hasAudio) {
            push(a, {"-map", "0:a:0", "-c:a", "flac"});
            a.push_back(out + "/audio.flac");
        }
        return a;
    }

    if (in.hasAudio) audioEncodeArgs(a, p);
    else a.push_back("-an");
    if (p.container == "mp4" || p.container == "mov") push(a, {"-movflags", "+faststart"});   // a finished file: moov first, not fragments
    appendExtra(a, p.extraArgs);
    a.push_back(out);
    return a;
}

std::vector<std::string> buildShaderDecodeArgs(const std::string& inputPath)
{
    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-nostdin", "-i"});
    a.push_back(inputPath);
    push(a, {"-map", "0:V:0", "-an", "-sn", "-dn", "-fps_mode", "passthrough", "-pix_fmt", "bgr0", "-f", "rawvideo", "pipe:1"});
    return a;
}

std::vector<std::string> buildShaderEncodeArgs(const Preset& preset, const InputInfo& in, unsigned outW, unsigned outH, const FrameRate& rate, const std::string& encoder,
                                               const std::string& inputPath, const std::string& out, const std::string& vaapiDevice, double startOffsetSec)
{
    Preset p = preset;
    p.scaleMultiple = 0;   // the shader made the picture the size that was asked for
    p.minLines = 0;
    const bool images = p.container == "images";
    Format f;
    f.width = outW;
    f.height = outH;
    f.fps = rate.value();
    f.displayAspect = in.displayAspect > 0 ? float(in.displayAspect) : (in.height ? float(double(in.width) / double(in.height)) : 0.0f);

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-y"});
    hwDeviceArgs(a, encoder, vaapiDevice);
    push(a, {"-f", "rawvideo", "-pix_fmt", "bgr0", "-s"});
    a.push_back(std::to_string(outW) + "x" + std::to_string(outH));
    a.push_back("-framerate");
    a.push_back(rate.text());
    // An image sequence has no timeline to start late on (its pictures are numbered, its audio is a file of its own): no offset there.
    // A positive offset puts the pictures that far into the timeline; a negative one (the video starts before the file's zero) puts the audio
    // that far later instead, which is the same gap, since the pictures themselves start at 0.
    const bool videoLate = startOffsetSec > 0.0005 && !images;
    const bool audioLate = startOffsetSec < -0.0005 && !images && in.hasAudio;
    char offBuf[48];
    std::snprintf(offBuf, sizeof offBuf, "%.6f", startOffsetSec < 0 ? -startOffsetSec : startOffsetSec);
    if (videoLate) {
        a.push_back("-itsoffset");
        a.push_back(offBuf);
    }
    push(a, {"-i", "pipe:0"});
    if (in.hasAudio) {
        if (audioLate) {
            a.push_back("-itsoffset");
            a.push_back(offBuf);
        }
        a.push_back("-i");
        a.push_back(inputPath);
    }
    push(a, {"-map", "0:v:0"});
    if (!images && in.hasAudio) push(a, {"-map", "1:a:0"});   // (an image sequence's audio is its own output, below)
    videoEncodeArgs(a, p, f, encoder, images, true);
    if (videoLate) {
        // The pictures are already on the file's own even grid, so their times stand: `cfr` would fill the gap before the first one with
        // copies of it, which starts the video at 0 again and adds pictures the master does not have.  A preset that sets its own frame
        // rate resamples with the `fps` filter instead (it keeps the first picture's time: no padding before it) and `passthrough`.
        for (size_t i = 0; i + 1 < a.size(); ++i) {
            if (a[i] != "-fps_mode" || a[i + 1] != "cfr") continue;
            a[i + 1] = "passthrough";
            if (p.fps > 0 && i + 3 < a.size() && a[i + 2] == "-r") {
                const std::string filter = "fps=" + a[i + 3];
                a.erase(a.begin() + (long)i + 2, a.begin() + (long)i + 4);
                size_t vf = 0;
                for (; vf + 1 < a.size(); ++vf)
                    if (a[vf] == "-vf") break;
                if (vf + 1 < a.size()) {
                    a[vf + 1] = filter + "," + a[vf + 1];
                } else {   // no filter chain yet: one for the rate alone, just before the encoder
                    for (size_t k = 0; k + 1 < a.size(); ++k)
                        if (a[k] == "-c:v") {
                            a.insert(a.begin() + (long)k, {"-vf", filter});
                            break;
                        }
                }
            }
            break;
        }
    }

    const bool copyAudio = in.hasAudio && containerHoldsAudio(p.container, in.audioCodec);
    if (images) {
        appendExtra(a, p.extraArgs);
        a.push_back(escapePercent(out) + "/frame_%06d." + p.imageFormat);
        if (in.hasAudio) {
            push(a, {"-map", "1:a:0", "-c:a", copyAudio ? "copy" : "flac"});
            a.push_back(out + "/audio.flac");
        }
        return a;
    }
    if (!in.hasAudio) a.push_back("-an");
    else if (copyAudio) push(a, {"-c:a", "copy"});
    else audioEncodeArgs(a, p);
    if (p.container == "mp4" || p.container == "mov") push(a, {"-movflags", "+faststart"});
    appendExtra(a, p.extraArgs);
    a.push_back(out);
    return a;
}

std::vector<std::string> buildProbeArgs(const std::string& encoder, const std::string& vaapiDevice)
{
    Preset p;
    p.container = "mp4";
    p.videoEncoder = encoder;
    p.quality = 20;
    p.speed = "veryfast";   // the built-in presets' speed
    p.pixFmt = probePixFmt(encoder);
    Format f;
    f.width = 320;
    f.height = 240;
    f.fps = 30;
    f.sampleRate = 48000;
    f.displayAspect = 4.0f / 3.0f;

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-v", "error"});
    hwDeviceArgs(a, encoder, vaapiDevice);
    // The recording's input is 32-bit RGB (bgr0) frames; so is this one.
    push(a, {"-f", "lavfi", "-i", "color=c=black:s=320x240:r=30,format=bgr0", "-frames:v", "1"});
    videoEncodeArgs(a, p, f, encoder, false);
    push(a, {"-f", "null", "-"});
    return a;
}

}  // namespace vj::rec
