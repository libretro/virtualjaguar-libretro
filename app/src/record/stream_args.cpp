#include "record/stream_args.h"

#include <algorithm>
#include <cstdio>
#include <utility>
#include <string>
#include <vector>

#include "record/ffmpeg_args.h"

namespace vj::rec {
namespace {

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x(suffix);
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}
bool startsWith(const std::string& s, const char* prefix) { return s.compare(0, std::string(prefix).size(), prefix) == 0; }

bool isHevc(const std::string& e) { return e == "libx265" || startsWith(e, "hevc_"); }
bool isH264(const std::string& e) { return e == "libx264" || e == "libopenh264" || startsWith(e, "h264_"); }

void put(std::vector<std::string>& a, std::initializer_list<const char*> items)
{
    for (const char* i : items) a.push_back(i);
}

}  // namespace

std::string streamAudioEncoder(StreamProto proto, const std::set<std::string>& encoders)
{
    const char* want = proto == StreamProto::Whip ? "libopus" : "aac";
    return encoders.count(want) ? want : std::string();
}

std::string streamEncoderProblem(StreamProto proto, const std::string& e)
{
    if (isH264(e)) return {};
    if (isHevc(e)) {
        if (proto == StreamProto::Srt) return {};
        if (proto == StreamProto::Whip) return "ffmpeg's WHIP muxer takes H.264 video only.";
        return "RTMP ingests take H.264 video only.";
    }
    return "The encoder " + e + " is not a live streaming encoder: use an H.264 one" + (proto == StreamProto::Srt ? " (or HEVC)." : ".");
}

std::vector<std::string> lowLatencyEncoderArgs(const std::string& e)
{
    std::vector<std::string> a;
    if (e == "libx264") {
        put(a, {"-preset", "veryfast", "-tune", "zerolatency", "-nal-hrd", "cbr", "-sc_threshold", "0"});
    } else if (e == "libx265") {
        put(a, {"-preset", "veryfast", "-tune", "zerolatency"});   // keyint / scenecut / bframes go through -x265-params (added with the GOP)
    } else if (endsWith(e, "_videotoolbox")) {
        put(a, {"-realtime", "1", "-prio_speed", "1"});
    } else if (endsWith(e, "_nvenc")) {
        put(a, {"-preset", "p4", "-tune", "ll", "-rc", "cbr", "-zerolatency", "1", "-no-scenecut", "1", "-forced-idr", "1"});
    } else if (endsWith(e, "_qsv")) {
        put(a, {"-preset", "veryfast", "-scenario", "livestreaming", "-forced_idr", "1", "-adaptive_i", "0", "-adaptive_b", "0"});
        if (e == "h264_qsv") put(a, {"-look_ahead", "0"});   // (an H.264-only option)
    } else if (endsWith(e, "_amf")) {
        put(a, {"-usage", "ultralowlatency", "-rc", "cbr"});
    } else if (endsWith(e, "_vaapi")) {
        put(a, {"-rc_mode", "CBR", "-async_depth", "1"});
    }
    return a;
}

std::string streamProtoUnavailable(StreamProto proto, const std::set<std::string>& prot, const std::set<std::string>& mux)
{
    switch (proto) {
    case StreamProto::Rtmp:
        if (!prot.count("rtmp")) return "This ffmpeg cannot send RTMP (no rtmp protocol).";
        if (!mux.count("flv")) return "This ffmpeg cannot write FLV, which RTMP needs.";
        return {};
    case StreamProto::Rtmps:
        if (!prot.count("rtmps")) return "This ffmpeg cannot send RTMPS (it was built without TLS support).";
        if (!mux.count("flv")) return "This ffmpeg cannot write FLV, which RTMPS needs.";
        return {};
    case StreamProto::Srt:
        if (!prot.count("srt")) return "This ffmpeg cannot send SRT (it was built without libsrt).";
        if (!mux.count("mpegts")) return "This ffmpeg cannot write MPEG-TS, which SRT needs.";
        return {};
    case StreamProto::Whip:
        if (!mux.count("whip")) return "This ffmpeg has no WHIP muxer (ffmpeg 7.1 or newer, built with DTLS support).";
        return {};
    default: return "Unknown protocol.";
    }
}

unsigned streamScale(const StreamSettings& s, const Format& f)
{
    if (f.height == 0 || f.prescaled) return 1;   // (prescaled: the overlay writer already made the picture this big)
    return std::max(1u, unsigned(std::max(s.maxLines, 1)) / f.height);
}

int streamGop(const StreamSettings& s) { return 2 * std::max(s.fps, 1); }

std::vector<std::string> buildStreamArgs(const StreamSettings& s, const Format& f, const std::string& encoder, const std::string& audioEncoder,
                                         const StreamTarget& target, const std::string& vaapiDevice, bool constantBitRate)
{
    const bool vaapi = endsWith(encoder, "_vaapi");
    const int gop = streamGop(s);
    const unsigned scale = streamScale(s, f);

    std::vector<std::string> a;
    put(a, {"-hide_banner", "-loglevel", "warning"});
    if (vaapi) {
        a.push_back("-vaapi_device");
        a.push_back(vaapiDevice.empty() ? kDefaultVaapiDevice : vaapiDevice);
    }
    put(a, {"-f", "matroska", "-i", "pipe:0"});
    put(a, {"-fps_mode", "cfr", "-r"});
    a.push_back(std::to_string(s.fps));

    std::vector<std::string> chain;
    if (scale > 1) {
        const std::string n = std::to_string(scale);
        chain.push_back("scale=iw*" + n + ":ih*" + n + ":flags=neighbor");
    }
    if (((f.width * scale) % 2) != 0 || ((f.height * scale) % 2) != 0) chain.push_back("pad=ceil(iw/2)*2:ceil(ih/2)*2");
    // The RGB picture becomes YUV 4:2:0 here, by the BT.709 matrix and limited range the colour tags below promise.
    chain.push_back("scale=out_color_matrix=bt709:out_range=tv");
    chain.push_back("setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv");
    if (vaapi) {
        chain.push_back("format=nv12");
        chain.push_back("hwupload");
    }
    std::string joined;
    for (size_t i = 0; i < chain.size(); ++i) joined += (i ? "," : "") + chain[i];
    a.push_back("-vf");
    a.push_back(joined);

    a.push_back("-c:v");
    a.push_back(encoder);
    const std::string kb = std::to_string(s.videoKbps) + "k";
    put(a, {"-b:v"});
    a.push_back(kb);
    if (!endsWith(encoder, "_videotoolbox")) {
        put(a, {"-maxrate"});
        a.push_back(kb);
        put(a, {"-bufsize"});
        a.push_back(std::to_string(2 * s.videoKbps) + "k");
    } else if (constantBitRate) {
        put(a, {"-constant_bit_rate", "1"});
    }
    put(a, {"-g"});
    a.push_back(std::to_string(gop));
    put(a, {"-keyint_min"});
    a.push_back(std::to_string(gop));
    put(a, {"-bf", "0"});
    for (std::string& x : lowLatencyEncoderArgs(encoder)) a.push_back(std::move(x));
    if (encoder == "libx265") {
        a.push_back("-x265-params");
        a.push_back("keyint=" + std::to_string(gop) + ":min-keyint=" + std::to_string(gop) + ":scenecut=0:bframes=0");
    }
    if (!vaapi) put(a, {"-pix_fmt", "yuv420p"});
    put(a, {"-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv"});
    const double aspect = f.displayAspect > 0 ? double(f.displayAspect) : (f.height ? double(f.width) / f.height : 0);
    if (aspect > 0) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.6f", aspect);
        a.push_back("-aspect");
        a.push_back(buf);
    }

    put(a, {"-c:a"});
    a.push_back(audioEncoder);
    put(a, {"-b:a"});
    a.push_back(std::to_string(s.audioKbps) + "k");
    // Always 48 kHz: the core's own rate is a little off (48044 Hz for the Jaguar), which FLV (RTMP) and Opus (WHIP) refuse; ffmpeg resamples.
    put(a, {"-ar", "48000"});
    put(a, {"-ac", "2"});

    switch (target.proto) {
    case StreamProto::Rtmp:
    case StreamProto::Rtmps: put(a, {"-flvflags", "no_duration_filesize", "-f", "flv"}); break;
    case StreamProto::Srt: put(a, {"-f", "mpegts"}); break;
    case StreamProto::Whip:
        if (!target.authorization.empty()) {
            a.push_back("-authorization");
            a.push_back(target.authorization);
        }
        put(a, {"-f", "whip"});
        break;
    default: break;
    }
    a.push_back(target.url);
    return a;
}

}  // namespace vj::rec
