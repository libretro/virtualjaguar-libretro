#include "record/ffmpeg_args.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <locale>
#include <sstream>
#include <string>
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

// Splits on whitespace; double quotes group words and are dropped.
std::vector<std::string> splitExtra(const std::string& s)
{
    std::vector<std::string> out;
    std::string cur;
    bool inQuote = false, have = false;
    for (char c : s) {
        if (c == '"') {
            inQuote = !inQuote;
            have = true;
        } else if (!inQuote && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (have) out.push_back(cur);
            cur.clear();
            have = false;
        } else {
            cur += c;
            have = true;
        }
    }
    if (have) out.push_back(cur);
    return out;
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

// The -preset to pass for the preset's speed, "" for none.  The speed words are x264's; ffmpeg's encoders disagree on what
// they accept, and an unknown value or option makes ffmpeg refuse to start.
std::string presetFor(const std::string& encoder, const std::string& speed)
{
    if (speed.empty()) return {};
    // No -preset option at all.
    if (encoder == "libopenh264" || endsWith(encoder, "_mf") || endsWith(encoder, "_videotoolbox") || endsWith(encoder, "_vaapi") ||
        endsWith(encoder, "_amf"))
        return {};
    if (endsWith(encoder, "_nvenc")) {   // p1 (fastest) .. p7, and fast / medium / slow; not x264's other words
        static const char* const kMap[][2] = {{"ultrafast", "p1"}, {"superfast", "p1"}, {"veryfast", "p2"},
                                              {"faster", "p3"},    {"slower", "p6"},    {"veryslow", "p7"}};
        for (const auto& m : kMap)
            if (speed == m[0]) return m[1];
    }
    return speed;
}

void hwDeviceArgs(std::vector<std::string>& a, const std::string& encoder)
{
    if (endsWith(encoder, "_vaapi")) push(a, {"-vaapi_device", "/dev/dri/renderD128"});
}

// Everything the encoder is told besides where the pictures come from and where the file goes: frame rate, filters, codec,
// quality, speed, pixel format, colour tags, aspect.  The recording and the hardware test use this one function, so a test that
// passes means the real arguments are accepted.
void videoEncodeArgs(std::vector<std::string>& a, const Preset& p, const Format& f, const std::string& encoder, bool images)
{
    const bool vaapi = endsWith(encoder, "_vaapi");
    const std::string q = std::to_string(p.quality);
    const bool yuv = !images && (vaapi || yuvOutput(p.pixFmt));

    a.push_back("-fps_mode");
    a.push_back("cfr");
    a.push_back("-r");
    a.push_back(fixed6(p.fps > 0 ? p.fps : f.fps));

    // Video filter chain.
    std::vector<std::string> chain;
    unsigned scale = 1;
    if (p.scaleMultiple > 0) {
        scale = unsigned(p.scaleMultiple);
    } else if (p.minLines > 0 && f.height > 0) {
        while (f.height * scale < unsigned(p.minLines)) ++scale;
    }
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
        a.push_back("-preset");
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

}  // namespace

std::string videoEncoderFor(const Preset& p) { return p.container == "images" ? imageEncoder(p.imageFormat) : p.videoEncoder; }

std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out)
{
    const bool images = p.container == "images";

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-y"});
    hwDeviceArgs(a, encoder);
    push(a, {"-f", "matroska", "-i", "pipe:0"});
    if (images) push(a, {"-map", "0:v"});
    videoEncodeArgs(a, p, f, encoder, images);

    if (images) {
        for (const std::string& e : splitExtra(p.extraArgs)) a.push_back(e);
        a.push_back(escapePercent(out) + "/frame_%06d." + p.imageFormat);
        push(a, {"-map", "0:a", "-c:a", "flac"});
        a.push_back(out + "/audio.flac");
        return a;
    }

    a.push_back("-c:a");
    a.push_back(p.audioCodec);
    if (p.audioCodec == "aac" || p.audioCodec == "libopus") {
        a.push_back("-b:a");
        a.push_back(std::to_string(p.audioKbps) + "k");
    }
    if (p.container == "mp4") {
        push(a, {"-movflags", "+frag_keyframe+empty_moov+default_base_moof"});
    } else if (p.container == "mov") {
        // All-intra codecs (ProRes) have a key frame on every frame: +frag_keyframe would make a fragment of each.
        push(a, {"-movflags", "+empty_moov+default_base_moof", "-frag_duration", "1000000"});
    }
    for (const std::string& e : splitExtra(p.extraArgs)) a.push_back(e);
    a.push_back(out);
    return a;
}

std::vector<std::string> buildProbeArgs(const std::string& encoder)
{
    Preset p;
    p.container = "mp4";
    p.videoEncoder = encoder;
    p.quality = 20;
    p.speed = "veryfast";   // the built-in presets' speed
    p.pixFmt = "yuv420p";
    Format f;
    f.width = 320;
    f.height = 240;
    f.fps = 30;
    f.sampleRate = 48000;
    f.displayAspect = 4.0f / 3.0f;

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-v", "error"});
    hwDeviceArgs(a, encoder);
    // The recording's input is 32-bit RGB (bgr0) frames; so is this one.
    push(a, {"-f", "lavfi", "-i", "color=c=black:s=320x240:r=30,format=bgr0", "-frames:v", "1"});
    videoEncodeArgs(a, p, f, encoder, false);
    push(a, {"-f", "null", "-"});
    return a;
}

}  // namespace vj::rec
