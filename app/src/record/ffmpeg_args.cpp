#include "record/ffmpeg_args.h"

#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>
#include <initializer_list>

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

}  // namespace

std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out)
{
    const bool images = p.container == "images";
    const bool vaapi = endsWith(encoder, "_vaapi");
    const std::string q = std::to_string(p.quality);

    std::vector<std::string> a;
    push(a, {"-hide_banner", "-loglevel", "warning", "-y"});
    if (vaapi) push(a, {"-vaapi_device", "/dev/dri/renderD128"});
    push(a, {"-f", "matroska", "-i", "pipe:0"});
    if (images) push(a, {"-map", "0:v"});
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

    if (!images) {
        if (p.bitrateKbps > 0) {
            a.push_back("-b:v");
            a.push_back(std::to_string(p.bitrateKbps) + "k");
        } else if (encoder == "libx264" || encoder == "libx265" || encoder == "libsvtav1") {
            push(a, {"-crf"});
            a.push_back(q);
        } else if (encoder == "libopenh264") {
            // No CRF here (Fedora's ffmpeg-free has no x264, and openh264 only takes a bitrate): the quality becomes one.  The
            // same scale as CRF, a rise of 6 halves it; about 0.1 bit per pixel at 23.  500 kbps to 100 Mbps.
            const double fps = p.fps > 0 ? p.fps : f.fps;
            const double px = double(f.width) * scale * double(f.height) * scale;
            const double kbps = px * (fps > 0 ? fps : 60.0) * 0.1 * std::pow(2.0, (23.0 - p.quality) / 6.0) / 1000.0;
            a.push_back("-b:v");
            a.push_back(std::to_string(std::clamp((long long)std::llround(kbps), 500LL, 100000LL)) + "k");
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
        } else if (endsWith(encoder, "_videotoolbox")) {
            push(a, {"-q:v"});
            a.push_back(std::to_string(std::clamp(100 - 2 * p.quality, 1, 100)));
        } else if (encoder == "ffv1") {
            push(a, {"-level", "3"});
        } else if (encoder == "prores_ks") {
            push(a, {"-profile:v", "3"});
        }
    }
    if (!p.speed.empty() && encoder != "libopenh264") {   // openh264 has no -preset
        a.push_back("-preset");
        a.push_back(p.speed);
    }
    if (!vaapi && !p.pixFmt.empty()) {
        a.push_back("-pix_fmt");
        a.push_back(p.pixFmt);
    }
    const double aspect = f.displayAspect > 0 ? double(f.displayAspect) : (f.height ? double(f.width) / f.height : 0);
    if (aspect > 0) {
        a.push_back("-aspect");
        a.push_back(fixed6(aspect));
    }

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
    if (p.container == "mp4" || p.container == "mov") push(a, {"-movflags", "+frag_keyframe+empty_moov+default_base_moof"});
    for (const std::string& e : splitExtra(p.extraArgs)) a.push_back(e);
    a.push_back(out);
    return a;
}

}  // namespace vj::rec
