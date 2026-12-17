// Shaders on existing recordings (#1274), the parts that need neither GL nor a real ffmpeg: the size and timing arithmetic, the framecrc
// and audio-codec parsers, the decoder / encoder arguments, planning and naming of shader jobs, the pump's budget and back-pressure with a
// fake processor, and the job against fake ffmpeg scripts (a short read, a trailing partial picture, a decoder that dies mid-picture, an
// encoder that dies, a cancel).  The fakes are #!/bin/sh scripts, so the job part is POSIX only.  The GL half is
// record_export_shader_gl_test, the real ffmpeg is record_export_shader_e2e.py.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "record/export_cli.h"
#include "record/export_job_ffmpeg.h"
#include "record/export_job_shader.h"
#include "record/export_mailbox.h"
#include "record/export_plan.h"
#include "record/export_queue.h"
#include "record/export_session.h"
#include "record/export_shader_plan.h"
#include "record/ffmpeg_args.h"
#include "record/ffmpeg_inspect.h"
#include "record/path_utf8.h"
#include "record/record_presets.h"
#include "record/shader_lane.h"
#include "record_test_dir.h"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/stat.h>
#endif

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

using namespace vj::rec;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static const long kPromptMs = 15000;   // far above a loaded runner's scheduling delay; the fake children run 30 s on their own
static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
static std::string fx(const char* name) { return slurp(std::string(VJ_TEST_FIXTURES) + "/record/" + name); }
static void touch(const fs::path& p, const std::string& body = "x")
{
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << body;
}
static const Preset& builtin(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no built-in preset %s\n", name);
    std::exit(1);
}
static bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
static long indexOf(const std::vector<std::string>& v, const std::string& s)
{
    const auto it = std::find(v.begin(), v.end(), s);
    return it == v.end() ? -1 : (long)(it - v.begin());
}

// ---- size, rate, timing --------------------------------------------------------------------------------------------------------------
static void sizes()
{
    unsigned w = 0, h = 0;
    std::string err;
    ShaderOutputSize m4;   // 4x
    CHECK(shaderOutputSize(320, 240, 4.0 / 3.0, m4, w, h, err) && w == 1280 && h == 960);
    ShaderOutputSize m1;
    m1.value = 1;
    CHECK(shaderOutputSize(321, 241, 0, m1, w, h, err) && w == 320 && h == 240);   // even
    CHECK(shaderOutputSize(8, 8, 0, m1, w, h, err) && w == 16 && h == 16);         // at least 16
    ShaderOutputSize m8;
    m8.value = 8;   // 2560 x 1920: too tall, scaled to 1440 lines keeping the shape
    CHECK(shaderOutputSize(320, 240, 4.0 / 3.0, m8, w, h, err) && h == 1440 && w == 1920);
    ShaderOutputSize l;
    l.kind = ShaderOutputSize::Kind::Lines;
    l.value = 1080;
    CHECK(shaderOutputSize(320, 240, 4.0 / 3.0, l, w, h, err) && w == 1440 && h == 1080);   // the display aspect, not 320:240 squares
    CHECK(shaderOutputSize(640, 360, 0, l, w, h, err) && w == 1920 && h == 1080);           // no aspect: the picture's own proportions
    ShaderOutputSize bad;
    bad.value = 0;
    CHECK(!shaderOutputSize(320, 240, 0, bad, w, h, err) && !err.empty());
    bad.value = 9;
    CHECK(!shaderOutputSize(320, 240, 0, bad, w, h, err));
    bad.kind = ShaderOutputSize::Kind::Lines;
    bad.value = 5000;
    CHECK(!shaderOutputSize(320, 240, 0, bad, w, h, err));
    bad.value = 8;
    CHECK(!shaderOutputSize(320, 240, 0, bad, w, h, err));
    CHECK(!shaderOutputSize(0, 240, 0, m4, w, h, err));
    CHECK(shaderOutputSizeText(m4) == "4x" && shaderOutputSizeText(l) == "1080 lines");

    // What a shaded export may hold (#1288): the usual sizes fit, a picture past the memory budget or the driver's texture limit does not.
    CHECK(shaderFrameBudget(326, 240, 1304, 960, 16384, err));
    CHECK(shaderFrameBudget(3840, 2160, 2560, 1440, 16384, err));
    CHECK(shaderFrameBudget(3840, 2160, 2560, 1440, 0, err));   // the limit not known yet: the memory alone
    CHECK(!shaderFrameBudget(16384, 16384, 1440, 1440, 16384, err) && err.find("too large to put through a shader") != std::string::npos && err.find("16384 x 16384") != std::string::npos);
    CHECK(!shaderFrameBudget(4294967295u, 4294967295u, 16, 16, 0, err));   // no overflow into "fits"
    CHECK(!shaderFrameBudget(5000, 240, 1304, 960, 4096, err) && err.find("larger than this graphics driver can take (4096 a side)") != std::string::npos);
    CHECK(!shaderFrameBudget(326, 240, 8000, 960, 4096, err) && err.find("Choose a smaller size") != std::string::npos);
    {   // exactly the budget fits; a row more of either picture does not (an output-heavy job counts its own, larger, share)
        const unsigned long long exact = 16ull * 16 * 4 * kShaderExportInputsHeld + 64ull * 64 * 4 * kShaderExportOutputsHeld;
        CHECK(shaderFrameBudget(16, 16, 64, 64, 64, err, exact) && !shaderFrameBudget(16, 16, 64, 65, 0, err, exact) && !shaderFrameBudget(16, 17, 64, 64, 0, err, exact));
        CHECK(kShaderExportOutputsHeld > kShaderExportInputsHeld);
    }
    // Two pictures whose sizes each fit 64 bits but whose sum would wrap: refused, at any budget.
    CHECK(!shaderFrameBudget(4294967295u, 4294967295u, 4294967295u, 4294967295u, 0, err, ~0ull));
    CHECK(!shaderFrameBudget(16, 16, 4294967295u, 4294967295u, 0, err, ~0ull));
}

static bool near(double a, double b, double eps) { return a > b - eps && a < b + eps; }

static void rates()
{
    CHECK(frameRateFromFps(60.0) == (FrameRate{60, 1}));
    CHECK(frameRateFromFps(59.94) == (FrameRate{60000, 1001}));
    CHECK(frameRateFromFps(23.98) == (FrameRate{24000, 1001}));
    CHECK(frameRateFromFps(29.97) == (FrameRate{30000, 1001}));
    CHECK(frameRateFromFps(25.0) == (FrameRate{25, 1}));
    CHECK(near(frameRateFromFps(60.05).value(), 60.05445, 1e-4));   // the Jaguar's own rate, printed with two decimals
    CHECK(near(frameRateFromFps(50.08).value(), 50.08013, 1e-4));
    CHECK(near(frameRateFromFps(12.5).value(), 12.5, 1e-9));        // not a usual rate: the printed value
    CHECK(!frameRateFromFps(0).valid() && !frameRateFromFps(-3).valid());

    FrameTiming t;
    CHECK(parseFrameTiming(fx("framecrc_ffv1_ntsc.txt"), t));
    CHECK(t.packets == 12 && t.tbNum == 1 && t.tbDen == 1000 && t.firstPts == 0 && t.lastPts == 184);
    CHECK(frameRateFromTiming(t, 59.94) == (FrameRate{60000, 1001}));   // 60 explains 184 ms too; the printed rate breaks the tie
    CHECK(frameRateFromTiming(t, 60.0) == (FrameRate{60, 1}));

    FrameTiming j;   // 301 pictures at the Jaguar's 60.05445 Hz in milliseconds: 5.0 s span
    j.packets = 301;
    j.tbNum = 1;
    j.tbDen = 1000;
    j.firstPts = 0;
    j.lastPts = 4995;
    const FrameRate jr = frameRateFromTiming(j, 60.05);
    CHECK(near(jr.value(), 60.05445, 1e-4));
    FrameTiming odd;   // 101 pictures over exactly 10 s: 10.1 Hz, no usual rate
    odd.packets = 101;
    odd.tbNum = 1;
    odd.tbDen = 1000;
    odd.lastPts = 10000;
    CHECK(near(frameRateFromTiming(odd, 10.10).value(), 10.0, 0.01) || near(frameRateFromTiming(odd, 10.10).value(), 10.1, 0.01));
    FrameTiming one;   // fewer than two packets: the printed rate
    one.packets = 1;
    one.tbNum = 1;
    one.tbDen = 1000;
    CHECK(frameRateFromTiming(one, 25.0) == (FrameRate{25, 1}));

    // Frame n at n/fps, with no drift and no overflow.
    const FrameRate ntsc{60000, 1001};
    CHECK(frameTimeNs(0, ntsc) == 0);
    CHECK(frameTimeNs(60, ntsc) == 1001000000LL);
    CHECK(frameTimeNs(1, FrameRate{25, 1}) == 40000000LL);
    CHECK(frameTimeNs(3, FrameRate{30, 1}) == 100000000LL);
    CHECK(frameTimeNs(1000000000ULL, FrameRate{25, 1}) == 40000000000000000LL);   // 463 days of video, no overflow
    CHECK(frameTimeNs(5, FrameRate{}) == 0);
    long long prev = -1;
    for (unsigned long long n = 0; n < 5000; ++n) {   // strictly rising, and never off by more than a nanosecond from the exact value
        const long long ns = frameTimeNs(n, ntsc);
        CHECK(ns > prev);
        prev = ns;
        const double exact = double(n) * 1001.0 / 60000.0 * 1e9;
        if (!near(double(ns), exact, 1.0)) {
            CHECK(false);
            break;
        }
    }
    CHECK(framesForDuration(2.0, FrameRate{60, 1}) == 120 && framesForDuration(0, FrameRate{60, 1}) == 0 && framesForDuration(2, FrameRate{}) == 0);
}

static void audioContainers()
{
    CHECK(containerHoldsAudio("mp4", "aac") && containerHoldsAudio("mov", "alac") && !containerHoldsAudio("mp4", "flac") && !containerHoldsAudio("mp4", "pcm_s16le"));
    CHECK(containerHoldsAudio("webm", "opus") && !containerHoldsAudio("webm", "aac"));
    CHECK(containerHoldsAudio("mkv", "flac") && containerHoldsAudio("mkv", "aac") && containerHoldsAudio("images", "flac") && !containerHoldsAudio("images", "aac"));
    CHECK(!containerHoldsAudio("mkv", "") && !containerHoldsAudio("avi", "aac"));
    InputInfo in;
    std::string err;
    CHECK(parseInputInfo(fx("inspect_ffv1_flac.txt"), in, err) && in.audioCodec == "flac");
    CHECK(parseInputInfo(fx("inspect_h264_aac_mp4.txt"), in, err) && in.audioCodec == "aac");
    CHECK(parseInputInfo(fx("inspect_video_only.txt"), in, err) && in.audioCodec.empty());
}

static void framecrcParser()
{
    FrameTiming t;
    CHECK(!parseFrameTiming("", t));
    CHECK(!parseFrameTiming("#tb 0: 1/25\n", t));   // no packets
    // A header line names the columns; a packet with no pts ("N/A") says nothing; only the first stream counts.
    const std::string text =
        "#format: frame checksums\n#version: 2\n#tb 0: 1/90000\n#tb 1: 1/48000\n"
        "#stream#, dts,        pts, duration,     size, hash\n"
        "0,          0,          0,     3600,     1000, 0x0\n"
        "1,          0,          0,     1024,      100, 0x0\n"
        "0,       3600,       N/A,     3600,     1000, 0x0\n"
        "0,       7200,       7200,    3600,     1000, 0x0\n"
        "0,      10800,      10800,    3600,     1000, 0x0\r\n";
    CHECK(parseFrameTiming(text, t));
    CHECK(t.tbNum == 1 && t.tbDen == 90000 && t.firstPts == 0 && t.lastPts == 10800);
    CHECK(t.packets == 3 || t.packets == 4);   // the stream-1 line may or may not be counted by the parser: it must not move the span
    CHECK(frameRateFromTiming(t, 25.0) == (FrameRate{25, 1}));
    CHECK(!t.evenlySpaced);   // (the packet with no time leaves a hole at 3600)

    // Even spacing: a constant rate (a container rounds each time to a tick: 17, 16, 17...) is even; so is one whose pictures come in
    // decode order with B-frame style reordering.
    CHECK(parseFrameTiming(fx("framecrc_ffv1_ntsc.txt"), t) && t.evenlySpaced && t.firstPts == 0);
    {
        std::string reordered = "#tb 0: 1/1000\n";
        for (int pts : {0, 40, 20, 80, 60, 120, 100, 160, 140}) reordered += "0, 0, " + std::to_string(pts) + ", 40, 100, 0x0\n";
        CHECK(parseFrameTiming(reordered, t) && t.evenlySpaced && t.firstPts == 0 && t.lastPts == 160);
    }
    // A gap (a paused or dropped picture) is a variable rate: a 25 fps list with picture 5 missing, and with a late one.
    {
        std::string gap = "#tb 0: 1/1000\n";
        for (int i = 0; i < 12; ++i)
            if (i != 5) gap += "0, 0, " + std::to_string(i * 40) + ", 40, 100, 0x0\n";
        CHECK(parseFrameTiming(gap, t) && !t.evenlySpaced);
        std::string jitter = "#tb 0: 1/1000\n";
        for (int i = 0; i < 12; ++i) jitter += "0, 0, " + std::to_string(i * 40 + (i == 7 ? 15 : 0)) + ", 40, 100, 0x0\n";
        CHECK(parseFrameTiming(jitter, t) && !t.evenlySpaced);
    }
    // The listing in pieces of any size gives what the whole gives; a limit stops it and is named (#1288).
    {
        std::string list = "#tb 0: 1/1000\r\n";
        for (int i = 0; i < 50; ++i) list += "0, 0, " + std::to_string(i * 40) + ", 40, 100, 0x0\n";
        list += "0, 0, 2000, 40, 100, 0x0";   // the last line has no newline
        for (size_t piece : {size_t(1), size_t(7), size_t(4096)}) {
            FrameTimingParser p;
            bool fed = true;
            for (size_t o = 0; o < list.size(); o += piece) fed = fed && p.feed(list.data() + o, std::min(piece, list.size() - o));
            FrameTiming s;
            CHECK(fed && p.finish(s) && s.packets == 51 && s.firstPts == 0 && s.lastPts == 2000 && s.tbDen == 1000 && s.evenlySpaced);
        }
        FrameTimingLimits few;
        few.maxPackets = 10;
        FrameTimingParser p(few);
        FrameTiming s;
        CHECK(!p.feed(list.data(), list.size()) && p.limit() == FrameTimingParser::Limit::Packets && p.packets() == 10 && !p.finish(s));
        CHECK(!p.feed("0, 0, 1, 1, 1, 0x0\n", 19));   // stays refused
        FrameTimingLimits small;
        small.maxBytes = 200;
        FrameTimingParser q(small);
        CHECK(!q.feed(list.data(), list.size()) && q.limit() == FrameTimingParser::Limit::Bytes && !q.finish(s));
        FrameTimingLimits exact;
        exact.maxPackets = 51;
        exact.maxBytes = list.size();
        FrameTimingParser r(exact);
        CHECK(r.feed(list.data(), list.size()) && r.finish(s) && s.packets == 51);   // exactly at the limits is within them
        // Packet lines with no time count toward the limit too: a file is as long as its packets, timed or not.
        {
            std::string mixed = "#tb 0: 1/1000\n";
            for (int i = 0; i < 30; ++i) mixed += i % 3 ? "0, 0, N/A, 40, 100, 0x0\n" : "0, 0, " + std::to_string(i * 40) + ", 40, 100, 0x0\n";
            FrameTimingParser m(few);   // 10 timed among 30 lines; the limit is 10 packets
            CHECK(!m.feed(mixed.data(), mixed.size()) && m.limit() == FrameTimingParser::Limit::Packets && m.packets() < 10);
            CHECK(m.limitText().find("more than 10 pictures") != std::string::npos);
        }
        // The packet past the limit as a last line with no newline: found at the end, and still named.
        {
            std::string tail = "#tb 0: 1/1000\n";
            for (int i = 0; i < 10; ++i) tail += "0, 0, " + std::to_string(i * 40) + ", 40, 100, 0x0\n";
            tail += "0, 0, 400, 40, 100, 0x0";
            FrameTimingParser e(few);
            CHECK(e.feed(tail.data(), tail.size()) && !e.finish(s) && e.limit() == FrameTimingParser::Limit::Packets && !e.limitText().empty());
        }
        // A line no listing has (megabytes with no newline) is not held and is not a packet.
        FrameTimingParser junk;
        const std::string longLine(300000, '7');
        CHECK(junk.feed(longLine.data(), longLine.size()) && junk.feed("\n#tb 0: 1/25\n0, 0, 0, 1, 1, 0x0\n0, 1, 1, 1, 1, 0x0\n", 51) && junk.finish(s) && s.packets == 2);
    }
    // ffmpeg's none-value is not a time.
    {
        std::string nopts = "#tb 0: 1/1000\n0, 0, -9223372036854775808, 40, 100, 0x0\n";
        for (int i = 0; i < 6; ++i) nopts += "0, 0, " + std::to_string(i * 40) + ", 40, 100, 0x0\n";
        CHECK(parseFrameTiming(nopts, t) && t.firstPts == 0 && t.packets == 6 && t.evenlySpaced);
    }
    // A time base as coarse as the frame period (one tick a picture): one lost picture is a step of two among steps of one.
    {
        std::string coarse = "#tb 0: 1/25\n", dropped = coarse, half = "#tb 0: 1/60\n", halfDrop = half;
        for (int i = 0; i < 30; ++i) {
            coarse += "0, 0, " + std::to_string(i) + ", 1, 100, 0x0\n";
            if (i != 14) dropped += "0, 0, " + std::to_string(i) + ", 1, 100, 0x0\n";
            half += "0, 0, " + std::to_string(i * 2) + ", 2, 100, 0x0\n";
            if (i != 14) halfDrop += "0, 0, " + std::to_string(i * 2) + ", 2, 100, 0x0\n";
        }
        CHECK(parseFrameTiming(coarse, t) && t.evenlySpaced);
        CHECK(parseFrameTiming(dropped, t) && !t.evenlySpaced);
        CHECK(parseFrameTiming(half, t) && t.evenlySpaced);
        CHECK(parseFrameTiming(halfDrop, t) && !t.evenlySpaced);
    }
    // The first picture's own time is kept (a video that starts after the sound does).
    {
        std::string late = "#tb 0: 1/1000\n";
        for (int i = 0; i < 6; ++i) late += "0, 0, " + std::to_string(500 + i * 40) + ", 40, 100, 0x0\n";
        CHECK(parseFrameTiming(late, t) && t.firstPts == 500 && t.evenlySpaced);
    }
}

// ---- arguments -----------------------------------------------------------------------------------------------------------------------
static InputInfo info(unsigned w, unsigned h, double fps, bool audio, const char* acodec)
{
    InputInfo in;
    in.width = w;
    in.height = h;
    in.fps = fps;
    in.displayAspect = 4.0 / 3.0;
    in.hasAudio = audio;
    in.audioCodec = audio ? acodec : "";
    in.videoCodec = "ffv1";
    in.durationSec = 2;
    return in;
}

static void args()
{
    const std::vector<std::string> d = buildShaderDecodeArgs("/in/a b.mkv");
    CHECK(has(d, "pipe:1") && has(d, "rawvideo") && has(d, "bgr0") && has(d, "-an") && has(d, "passthrough") && d.back() == "pipe:1");
    CHECK(indexOf(d, "-i") >= 0 && d[(size_t)indexOf(d, "-i") + 1] == "/in/a b.mkv");
    CHECK(has(d, "-nostdin"));
    CHECK(has(d, "0:V:0") && !has(d, "0:v:0"));   // V: the first real video stream, never cover art

    const Preset& share = builtin("Share (H.264 MP4)");
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    const Preset& images = builtin("Image sequence (PNG + FLAC)");
    const FrameRate ntsc{60000, 1001};

    // MP4 cannot hold FLAC: the audio is encoded with the preset's codec; the shaded size is given, no scaling is added.
    std::vector<std::string> e = buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "flac"), 1280, 960, ntsc, "libx264", "/in/a.mkv", "/out/a x.mp4");
    CHECK(has(e, "rawvideo") && has(e, "bgr0") && has(e, "1280x960") && has(e, "pipe:0") && has(e, "60000/1001"));
    CHECK(indexOf(e, "-i") >= 0 && indexOf(e, "/in/a.mkv") > indexOf(e, "pipe:0"));   // input 0 is the pipe, input 1 the original
    CHECK(has(e, "0:v:0") && has(e, "1:a:0") && has(e, "libx264") && has(e, "aac") && !has(e, "copy"));
    CHECK(!has(e, "-shortest") && e.back() == "/out/a x.mp4");
    for (const std::string& a : e) CHECK(a.find("scale=iw*") == std::string::npos);   // the preset's own scale-up is not applied: the shader made the size

    {   // a preset that scales up and has a minimum height: neither is applied to the shaded picture
        Preset scaled = share;
        scaled.scaleMultiple = 3;
        scaled.minLines = 1080;
        const std::vector<std::string> sc = buildShaderEncodeArgs(scaled, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4");
        for (const std::string& a : sc) CHECK(a.find("scale=iw*") == std::string::npos);
        CHECK(has(sc, "640x480"));
    }
    // MKV holds FLAC: copied.
    e = buildShaderEncodeArgs(lossless, info(320, 240, 60.0, true, "flac"), 640, 480, ntsc, "ffv1", "/in/a.mkv", "/out/a.mkv");
    CHECK(has(e, "-c:a") && indexOf(e, "copy") == indexOf(e, "-c:a") + 1 && has(e, "1:a:0"));
    // MP4 holds AAC: copied.
    e = buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4");
    CHECK(indexOf(e, "copy") == indexOf(e, "-c:a") + 1);
    // A silent input stays silent: no second input, no audio map.
    e = buildShaderEncodeArgs(share, info(320, 240, 60.0, false, ""), 640, 480, ntsc, "libx264", "/in/a.mkv", "/out/a.mp4");
    CHECK(has(e, "-an") && !has(e, "1:a:0") && !has(e, "/in/a.mkv"));
    // An image sequence: the pictures to the folder's pattern, the audio a second output (FLAC), not mapped onto the first.
    e = buildShaderEncodeArgs(images, info(320, 240, 60.0, true, "flac"), 640, 480, ntsc, "png", "/in/a.mkv", "/out/seq");
    CHECK(has(e, "1:a:0") && indexOf(e, "1:a:0") > indexOf(e, "0:v:0"));
    bool sawFlacFile = false, sawPattern = false;
    for (const std::string& a : e) {
        if (a.find("audio.flac") != std::string::npos) sawFlacFile = true;
        if (a.find("frame_") != std::string::npos) sawPattern = true;
    }
    CHECK(sawFlacFile && sawPattern);
    // The video's own start (it begins after the sound): -itsoffset on the pipe input, before it, and only then.
    e = buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4", "", 0.5);
    CHECK(has(e, "-itsoffset") && e[(size_t)indexOf(e, "-itsoffset") + 1] == "0.500000" && indexOf(e, "-itsoffset") + 2 == indexOf(e, "-i"));
    CHECK(e[(size_t)indexOf(e, "-i") + 1] == "pipe:0");
    CHECK(e[(size_t)indexOf(e, "-fps_mode") + 1] == "passthrough");   // (cfr would pad the gap before the first picture with copies of it)
    e = buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4", "", 0.0);
    CHECK(!has(e, "-itsoffset") && e[(size_t)indexOf(e, "-fps_mode") + 1] == "cfr");
    e = buildShaderEncodeArgs(images, info(320, 240, 60.0, true, "flac"), 640, 480, ntsc, "png", "/in/a.mkv", "/out/seq", "", 0.5);
    CHECK(!has(e, "-itsoffset"));   // an image sequence has no timeline to start late on
    // A video that starts before the file's zero: the audio is the one placed later (the same gap), the pictures start at 0.
    e = buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4", "", -0.25);
    CHECK(has(e, "-itsoffset") && e[(size_t)indexOf(e, "-itsoffset") + 1] == "0.250000");
    CHECK(indexOf(e, "-itsoffset") > indexOf(e, "pipe:0") && indexOf(e, "-itsoffset") + 2 == indexOf(e, "/in/a.mp4") - 1);   // (before the audio's -i, after the pipe's)
    CHECK(e[(size_t)indexOf(e, "-fps_mode") + 1] == "cfr");
    // A preset with its own frame rate and a late start: the `fps` filter resamples from the first picture on; no copies of it fill the gap.
    {
        Preset fps15 = share;
        fps15.fps = 15;
        e = buildShaderEncodeArgs(fps15, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4", "", 0.5);
        CHECK(e[(size_t)indexOf(e, "-fps_mode") + 1] == "passthrough" && !has(e, "-r"));
        const std::string vf = e[(size_t)indexOf(e, "-vf") + 1];
        CHECK(vf.compare(0, 3, "fps") == 0 && vf.find("fps=15") == 0);
        e = buildShaderEncodeArgs(fps15, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4", "", 0.0);
        CHECK(e[(size_t)indexOf(e, "-fps_mode") + 1] == "cfr" && has(e, "-r"));   // no late start: the plain rate conversion
    }
    // Stable: the same call gives the same arguments.
    CHECK(buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4") == buildShaderEncodeArgs(share, info(320, 240, 60.0, true, "aac"), 640, 480, ntsc, "libx264", "/in/a.mp4", "/out/a.mp4"));
}

// ---- planning --------------------------------------------------------------------------------------------------------------------------
static std::string leaf(const std::string& p) { return fileNameOf(p); }

static void planning()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "plan");
    const Preset& share = builtin("Share (H.264 MP4)");
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    const std::string in1 = pathToUtf8(d / "in" / "Clip.mkv"), in2 = pathToUtf8(d / "in" / "Two.mkv");
    touch(d / "in" / "Clip.mkv");
    touch(d / "in" / "Two.mkv");
    const std::string out = pathToUtf8(d / "out");
    const ShaderChoice crt{"crt-easymode", "/s/crt/crt-easymode.slangp"}, scan{"vj-scanlines", "/s/vj-scanlines.slangp"};

    ExportRequest r;
    r.inputs = {in1, in2};
    r.presets = {lossless};
    r.shaders = {crt, scan, crt};   // a repeat counts once
    r.shaderEncoder = share;
    r.folder = out;
    CHECK(exportJobCount(r) == 2 * (1 + 3));   // before repeats are looked at
    std::vector<PlannedJob> plan = planExport(r);
    CHECK(plan.size() == 6);
    if (plan.size() == 6) {   // input by input: its plain re-encodes, then its shaders
        CHECK(plan[0].input == in1 && plan[0].shaderPath.empty() && plan[0].preset.name == lossless.name);
        CHECK(plan[1].input == in1 && plan[1].shaderPath == crt.path && plan[1].shaderName == "crt-easymode" && plan[1].preset.name == share.name);
        CHECK(plan[2].shaderPath == scan.path && plan[3].input == in2 && plan[3].shaderPath.empty());
        CHECK(leaf(plan[1].output) == "Clip crt-easymode.mp4" && leaf(plan[2].output) == "Clip vj-scanlines.mp4" && leaf(plan[4].output) == "Two crt-easymode.mp4");
        CHECK(plan[1].shaderSize.value == 4);
    }
    // Never over an existing file or another job's output; the same shader from two folders into one folder is numbered.
    touch(d / "out" / "Clip crt-easymode.mp4");
    plan = planExport(r);
    bool sawNumbered = false;
    for (const PlannedJob& j : plan)
        if (j.input == in1 && j.shaderPath == crt.path) sawNumbered = leaf(j.output) == "Clip crt-easymode (2).mp4";
    CHECK(sawNumbered);
    ExportRequest again = r;
    again.taken = {pathToUtf8(d / "out" / "Two vj-scanlines.mp4")};
    bool sawTaken = false;
    for (const PlannedJob& j : planExport(again))
        if (j.input == in2 && j.shaderPath == scan.path) sawTaken = leaf(j.output) == "Two vj-scanlines (2).mp4";
    CHECK(sawTaken);
    // Shaders alone (no plain presets): one output per pair.
    ExportRequest only;
    only.inputs = {in1};
    only.shaders = {scan};
    only.shaderEncoder = lossless;
    only.folder = out;
    plan = planExport(only);
    CHECK(plan.size() == 1 && leaf(plan[0].output) == "Clip vj-scanlines.mkv");
    // An empty encoder name = the first built-in preset.
    ExportRequest dflt = only;
    dflt.shaderEncoder = Preset();
    plan = planExport(dflt);
    CHECK(plan.size() == 1 && plan[0].preset.name == builtinPresets().front().name);
    // An output is never an input: this input is called what the shader's output would be.
    touch(d / "same" / "Take.mkv");
    touch(d / "same" / "Take vj-scanlines.mkv");
    ExportRequest t;
    t.inputs = {pathToUtf8(d / "same" / "Take.mkv"), pathToUtf8(d / "same" / "Take vj-scanlines.mkv")};
    t.shaders = {scan};
    t.shaderEncoder = lossless;
    plan = planExport(t);
    CHECK(plan.size() == 2 && plan[0].output != t.inputs[1] && plan[0].output != plan[1].output);
    // Two inputs are the same file when the filesystem says so, not when their lowercased names agree: names that differ only by case are two
    // jobs on a case-sensitive volume (and one input on a case-insensitive one, where they are one file); a symlink to a file is that file.
    {
        touch(d / "case" / "Take.mkv");
        touch(d / "case" / "take.mkv");
        size_t files = 0;
        for (const fs::directory_entry& e : fs::directory_iterator(d / "case")) { (void)e; ++files; }
        ExportRequest c;
        c.inputs = {pathToUtf8(d / "case" / "Take.mkv"), pathToUtf8(d / "case" / "take.mkv")};
        c.shaders = {scan};
        c.shaderEncoder = lossless;
        CHECK(planExport(c).size() == files);   // (2 on a case-sensitive volume, 1 on a case-insensitive one)
        std::error_code lec;
        fs::create_symlink(d / "case" / "Take.mkv", d / "case" / "link.mkv", lec);
        if (!lec) {
            ExportRequest l;
            l.inputs = {pathToUtf8(d / "case" / "Take.mkv"), pathToUtf8(d / "case" / "link.mkv")};
            l.shaders = {scan};
            l.shaderEncoder = lossless;
            CHECK(planExport(l).size() == 1);
        }
    }
    // The job's description names the shader and the encoder.
    CHECK(planExport(ExportRequest()).empty());
}

static void selection()
{
    ExportSelection sel;
    sel.files = {"/a/one.mkv"};
    sel.presets = builtinPresets();
    sel.ticked = {"Lossless (FFV1 + FLAC, MKV)"};
    sel.defaultFolder = "/v/";
    sel.shaders = {{"a", "/s/a.slangp"}, {"b", "/s/b.slangp"}, {"c", "/s/c.slangp"}};
    sel.tickedShaders = {"/s/c.slangp", "/s/a.slangp", "/s/gone.slangp"};
    sel.shaderSize.value = 2;
    ExportRequest r = requestFromSelection(sel);
    CHECK(r.presets.size() == 1);   // plain: the ticked preset
    CHECK(r.shaders.size() == 2 && r.shaders[0].name == "a" && r.shaders[1].name == "c");   // the list's order; the one that vanished is dropped
    CHECK(r.shaderEncoder.name == "Lossless (FFV1 + FLAC, MKV)");   // no name given: the first ticked preset
    CHECK(r.shaderSize.value == 2 && exportJobCount(r) == 3);
    sel.shaderEncoderName = "Share (H.264 MP4)";
    CHECK(requestFromSelection(sel).shaderEncoder.name == "Share (H.264 MP4)");
    sel.shaderEncoderName = "Deleted preset";
    CHECK(requestFromSelection(sel).shaderEncoder.name == "Lossless (FFV1 + FLAC, MKV)");
    sel.plain = false;   // "None" off: only the shaded files
    r = requestFromSelection(sel);
    CHECK(r.presets.empty() && r.shaders.size() == 2 && exportJobCount(r) == 2);
    sel.tickedShaders.clear();
    sel.plain = true;
    r = requestFromSelection(sel);
    CHECK(r.shaders.empty() && r.presets.size() == 1);   // no shaders: the plain batch of #1273, unchanged
}

// ---- the pump, with a fake processor -----------------------------------------------------------------------------------------------
namespace {
struct FakeClock {
    std::atomic<int64_t> now{0};
};

// What a processor did, kept where the test can read it after the pump has let the processor go.
struct FakeState {
    bool prepared = false, flushed = false, released = false, failPrepare = false;
    int64_t failAt = -1;
    std::vector<uint64_t> seen;
    size_t inFlight = 0;
};

class FakeProc : public LaneProcessor {
public:
    std::shared_ptr<FakeState> st;
    FakeProc(FakeClock* c, int64_t costNs, size_t holdBack, std::shared_ptr<FakeState> st = std::make_shared<FakeState>()) : st(std::move(st)), clock_(c), cost_(costNs), hold_(holdBack) {}
    bool prepare(ShaderLane&, std::string&) override { st->prepared = true; return !st->failPrepare; }
    bool process(ShaderLane&, std::vector<uint32_t>& pic, uint64_t index, std::string& err) override
    {
        if (st->failAt >= 0 && (int64_t)index == st->failAt) {
            err = "the shader broke";
            return false;
        }
        clock_->now += cost_;
        st->seen.push_back(index);
        pending_.push_back(pic);
        return true;
    }
    // Results are handed over once more than `hold_` are waiting (a read-back ring that keeps a few in flight), the rest at flush.
    void poll(ShaderLane& lane) override
    {
        while (pending_.size() > hold_) {
            lane.putOutput(std::move(pending_.front()));
            pending_.erase(pending_.begin());
        }
    }
    size_t inFlight() const override { return pending_.size(); }
    void flush(ShaderLane& lane) override
    {
        for (std::vector<uint32_t>& p : pending_) lane.putOutput(std::move(p));
        pending_.clear();
        st->flushed = true;
    }
    void release() override { st->released = true; }

private:
    FakeClock* clock_;
    int64_t cost_;
    size_t hold_;
    std::vector<std::vector<uint32_t>> pending_;
};
}  // namespace

static LaneParams lp(unsigned w = 4, unsigned h = 4)
{
    LaneParams p;
    p.label = "fake";
    p.inW = p.outW = w;
    p.inH = p.outH = h;
    return p;
}

static std::vector<uint32_t> pic(uint32_t tag, size_t n = 16) { return std::vector<uint32_t>(n, tag); }

static void pumpBudgetAndOrder()
{
    FakeClock clock;
    auto st = std::make_shared<FakeState>();
    ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 1000000, 0, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); },
                    [&] { return clock.now.load(); });
    CHECK(pump.idle());
    std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
    CHECK(!pump.idle());
    // Three pictures wait; each costs 1 ms of the (fake) clock.  A 2.5 ms budget lets two through and stops at the third, whatever is waiting.
    for (uint32_t i = 0; i < 3; ++i) {
        std::vector<uint32_t> p = pic(i + 1);
        CHECK(lane->tryPushInput(p));
    }
    ShaderPump::Result r = pump.run(2500000);
    CHECK(r.pictures == 3 || r.pictures == 2);   // the budget is checked before each picture: 0, 1, 2 ms elapsed < 2.5 -> three
    CHECK(st->prepared);
    // Whatever the budget, a waiting picture with room is shaded: a zero budget still makes progress (a slow GPU would never finish).
    std::vector<uint32_t> p4 = pic(4);
    // The encoder has not taken anything yet: the out queue is full (outDepth 3), so nothing more is shaded.
    CHECK(lane->outputsQueued() == 3 && lane->inputRoom());
    CHECK(lane->tryPushInput(p4));
    r = pump.run(0);
    CHECK(r.pictures == 0);   // back-pressure: the encoder is behind
    std::vector<uint32_t> o;
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(1));
    r = pump.run(0);
    CHECK(r.pictures == 1);   // room again; budget 0 still shades one
    // Order: out in the order in.
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(2));
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(3));
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(4));
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Empty);
    lane->finishInput();
    pump.run(1000000);
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::End);
    CHECK(st->flushed && st->released);
    CHECK(st->seen == (std::vector<uint64_t>{0, 1, 2, 3}));   // numbered from 0 in order
    CHECK(lane->picturesIn() == 4 && lane->picturesOut() == 4);
    CHECK(pump.idle());
}

static void pumpHeldBackAndFlush()
{
    FakeClock clock;
    auto st = std::make_shared<FakeState>();
    ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 2, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); },
                    [&] { return clock.now.load(); });
    std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
    for (uint32_t i = 0; i < 2; ++i) {
        std::vector<uint32_t> p = pic(i + 1);
        lane->tryPushInput(p);
    }
    pump.run(1000000);
    CHECK(st->seen.size() == 2 && lane->outputsQueued() == 0);   // held by the "GPU": not out yet
    lane->finishInput();
    pump.run(1000000);   // the input is over: flush collects the rest
    std::vector<uint32_t> o;
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(1));
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::Picture && o == pic(2));
    CHECK(lane->tryTakeOutput(o) == ShaderLane::Take::End);
}

static void pumpFailureAndShutdown()
{
    FakeClock clock;
    {   // a shader that does not build: the lane fails with the reason, the worker sees it
        auto st = std::make_shared<FakeState>();
        st->failPrepare = true;
        ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
        std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
        pump.run(1000000);
        std::string why;
        std::vector<uint32_t> o;
        CHECK(lane->failure(why) && !why.empty() && lane->tryTakeOutput(o) == ShaderLane::Take::Failed && pump.idle());
    }
    {   // a picture the chain refuses: the lane fails with its reason
        auto st = std::make_shared<FakeState>();
        st->failAt = 1;
        ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
        std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
        for (uint32_t i = 0; i < 3; ++i) {
            std::vector<uint32_t> p = pic(i);
            lane->tryPushInput(p);
        }
        pump.run(1000000);
        std::string why;
        CHECK(lane->failure(why) && why == "the shader broke" && !lane->inputRoom());
    }
    {   // a factory that gives nothing
        ShaderPump pump([&](const LaneParams&) { return std::unique_ptr<LaneProcessor>(); });
        std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
        pump.run(0);
        std::string why;
        CHECK(lane->failure(why));
    }
    {   // the worker cancels (a cancelled job): the pump lets go of the lane and releases its GL
        auto st = std::make_shared<FakeState>();
        ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
        std::shared_ptr<ShaderLane> lane = pump.openLane(lp());
        pump.run(0);
        lane->cancel();
        pump.run(0);
        CHECK(st->released && pump.idle());
    }
    {   // shutdown with a lane open and one not yet adopted: both cancelled, GL released; a lane opened afterwards is failed at once
        auto st = std::make_shared<FakeState>();
        ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0, st)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
        std::shared_ptr<ShaderLane> a = pump.openLane(lp());
        pump.run(0);
        std::shared_ptr<ShaderLane> b = pump.openLane(lp());
        pump.shutdown();
        CHECK(a->cancelled() && b->cancelled() && st->released && pump.idle());
        std::shared_ptr<ShaderLane> c = pump.openLane(lp());
        std::string why;
        CHECK(c->failure(why) && why == "The app is closing");
    }
}

static void laneBuffers()
{
    ShaderLane lane(lp(), 2, 2);
    std::vector<uint32_t> a = lane.acquire(16);
    CHECK(a.size() == 16);
    const uint32_t* data = a.data();
    lane.recycle(std::move(a));
    std::vector<uint32_t> b = lane.acquire(16);
    CHECK(b.data() == data && b.size() == 16);   // steady state allocates nothing
    std::vector<uint32_t> x = pic(1), y = pic(2), z = pic(3);
    CHECK(lane.tryPushInput(x) && lane.tryPushInput(y) && !lane.inputRoom() && !lane.tryPushInput(z) && z == pic(3));   // full: the picture stays with the caller
    lane.finishInput();
    CHECK(!lane.inputRoom());
    CHECK(!lane.inputEnded());   // pictures still waiting
    const auto t0 = Clock::now();
    lane.waitWorker(20);   // no event: returns after about the time asked, not never
    CHECK(msSince(t0) < kPromptMs);
}

// ---- the job against fake ffmpeg scripts -------------------------------------------------------------------------------------------
#if !defined(_WIN32)
static std::string fakeDir;
static const unsigned kW = 16, kH = 16;                          // the fake input's size: 1024 bytes a picture
static const unsigned kFrameBytes = kW * kH * 4;

static const char* kInspect =
    "Input #0, matroska,webm, from 'in.mkv':\n  Duration: 00:00:01.00, start: 0.000000, bitrate: 100 kb/s\n"
    "  Stream #0:0: Video: ffv1, bgr0, 16x16, SAR 1:1 DAR 1:1, 25 fps, 25 tbr, 1k tbn\n"
    "  Stream #0:1: Audio: flac, 48000 Hz, stereo, s16\nAt least one output file must be specified\n";

static void writeFake()
{
    const std::string path = fakeDir + "/ffmpeg";
    std::ofstream f(path, std::ios::binary);
    f << "#!/bin/sh\n"
         "D=\"$(dirname \"$0\")\"\n"
         "MODE=$(cat \"$D/mode\")\n"
         "for a in \"$@\"; do case \"$a\" in\n"
         "  -version) echo 'ffmpeg version 7.0 Copyright (c) the FFmpeg developers'; exit 0;;\n"
         "  -encoders) printf 'Encoders:\\n ------\\n V....D libx264 x\\n V.S..D ffv1 x\\n A....D flac x\\n A....D aac x\\n'; exit 0;;\n"
         "  framecrc) if [ -f \"$D/nocrc\" ]; then echo 'moov atom not found' >&2; exit 1; fi; if [ -f \"$D/pts\" ]; then while read -r P; do case \"$P\" in '#'*) echo \"$P\";; *) echo \"0, $P, $P, 1, 1024, 0x0\";; esac; done < \"$D/pts\"; exit 0; fi; echo '#tb 0: 1/25'; PACKETS=$(cat \"$D/packets\"); i=0; while [ $i -lt $PACKETS ]; do echo \"0, $i, $i, 1, 1024, 0x0\"; i=$((i+1)); done; exit 0;;\n"
         "  pipe:1) DEC=1;;\n"
         "  pipe:0) ENC=1;;\n"
         "esac; done\n"
         "if [ -n \"$DEC\" ]; then\n"
         "  echo $$ > \"$D/decpid\"\n"
         "  N=$(cat \"$D/frames\")\n"
         "  case \"$MODE\" in\n"
         "    short) head -c $((N*" << kFrameBytes << " + 100)) /dev/zero; exit 0;;\n"
         "    die) head -c $((" << kFrameBytes << " + 500)) /dev/zero; echo 'decode failed: boom' >&2; exit 1;;\n"
         "    empty) exit 0;;\n"
         "    hang) head -c " << kFrameBytes << " /dev/zero; exec sleep 30;;\n"
         "    encdie|ok) head -c $((N*" << kFrameBytes << ")) /dev/zero; exit 0;;\n"
         "  esac\n"
         "fi\n"
         "if [ -n \"$ENC\" ]; then\n"
         "  OUT=\"\"; for a in \"$@\"; do OUT=\"$a\"; done\n"
         "  echo $$ > \"$D/encpid\"\n"
         "  printf '%s\\n' \"$@\" > \"$D/encargs\"\n"
         "  case \"$MODE\" in\n"
         "    encdie) head -c " << kFrameBytes << " > /dev/null; echo 'Error while opening encoder' >&2; exit 1;;\n"
         "    hang) cat > \"$OUT\"; exit 0;;\n"
         "    *) cat > \"$OUT\"; exit 0;;\n"
         "  esac\n"
         "fi\n"
         "cat \"$D/inspect.txt\" >&2; exit 1\n";
    f.close();
    chmod(path.c_str(), 0755);
}

static void setFake(const std::string& mode, unsigned frames, unsigned packets)
{
    touch(fs::path(fakeDir) / "mode", mode);
    touch(fs::path(fakeDir) / "frames", std::to_string(frames));
    touch(fs::path(fakeDir) / "packets", std::to_string(packets));
    touch(fs::path(fakeDir) / "inspect.txt", kInspect);
    std::remove((fakeDir + "/nocrc").c_str());
    std::remove((fakeDir + "/pts").c_str());   // (a test that wants other times writes the file after this call)
    std::remove((fakeDir + "/decpid").c_str());
    std::remove((fakeDir + "/encpid").c_str());
}

static std::shared_ptr<FfmpegHandle> fakeHandle()
{
    FfmpegInfo i;
    i.path = fakeDir + "/ffmpeg";
    i.version.known = true;
    i.version.major = 7;
    i.version.text = "7.0";
    i.encoders = {"libx264", "ffv1", "flac", "aac"};
    return std::make_shared<FfmpegHandle>(FfmpegHandle::Config(), i);
}

// A thread that plays the GL thread: runs the pump (with a fake pass-through processor, or the given one) until told to stop.
struct PumpThread {
    explicit PumpThread(ShaderPump& p) : pump(p), th([this] {
        while (!stop.load()) {
            pump.run(2000000);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        pump.shutdown();
    }) {}
    ~PumpThread()
    {
        stop = true;
        th.join();
    }
    ShaderPump& pump;
    std::atomic<bool> stop{false};
    std::thread th;
};

static ShaderJobSpec spec(const std::string& in, const std::string& out)
{
    ShaderJobSpec s;
    s.preset = builtin("Lossless (FFV1 + FLAC, MKV)");
    s.input = in;
    s.output = out;
    s.shaderPath = "/s/fake.slangp";
    s.shaderName = "fake";
    s.size.value = 1;
    return s;
}

static JobView runJob(ShaderLaneHost* host, const ShaderJobSpec& s, int ms = 30000)
{
    ExportQueue q;
    const int id = q.add(makeShaderExportJob(fakeHandle(), host, s), JobInfo{s.input, s.shaderName, s.output});
    q.waitIdle(ms);
    for (const JobView& v : q.snapshot())
        if (v.id == id) return v;
    return JobView();
}

static void shaderJob()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "job");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(d / "in.mkv");
    FakeClock clock;
    ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 1)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
    PumpThread gl(pump);

    // Success: every picture goes through and arrives at the encoder, in order, whole; the output is kept.
    setFake("ok", 7, 7);
    const std::string out1 = pathToUtf8(d / "out" / "in fake.mkv");
    JobView v = runJob(&pump, spec(in, out1));
    CHECK(v.state == JobState::Done && v.progress == 1.0 && v.error.empty());
    CHECK(slurp(out1).size() == 7u * kFrameBytes);   // frames in == frames out (the fake encoder stores what it reads)
    CHECK(v.detail.empty());                          // 7 decoded, 7 packets: nothing to say
    const std::string eargs = slurp(fakeDir + "/encargs");
    CHECK(eargs.find("\n16x16\n") != std::string::npos && eargs.find("\n25/1\n") != std::string::npos && eargs.find("1:a:0") != std::string::npos);

    // More pictures than the lane holds: back-pressure both ways, nothing lost.
    setFake("ok", 40, 40);
    const std::string out2 = pathToUtf8(d / "out" / "in fake (2).mkv");
    v = runJob(&pump, spec(in, out2));
    CHECK(v.state == JobState::Done && slurp(out2).size() == 40u * kFrameBytes);

    // A decoded count that differs from the packet count is noted, not failed.
    setFake("ok", 6, 7);
    const std::string out3 = pathToUtf8(d / "out" / "in fake (3).mkv");
    v = runJob(&pump, spec(in, out3));
    CHECK(v.state == JobState::Done && v.detail.find("decoded 6 pictures") != std::string::npos);

    // A short read: the decoder ends with a part of a picture.  The job fails and says so; nothing is left.
    setFake("short", 3, 3);
    const std::string out4 = pathToUtf8(d / "out" / "short.mkv");
    v = runJob(&pump, spec(in, out4));
    CHECK(v.state == JobState::Failed && v.error.find("in the middle of a picture") != std::string::npos);
    CHECK(!fs::exists(pathFromUtf8(out4)));

    // The decoder dies in the middle of a picture: Failed with ffmpeg's own words, the partial output gone.
    setFake("die", 3, 3);
    const std::string out5 = pathToUtf8(d / "out" / "die.mkv");
    v = runJob(&pump, spec(in, out5));
    CHECK(v.state == JobState::Failed && v.error == "ffmpeg failed: decode failed: boom");
    CHECK(!fs::exists(pathFromUtf8(out5)));

    // No pictures at all.
    setFake("empty", 0, 0);
    const std::string out6 = pathToUtf8(d / "out" / "empty.mkv");
    v = runJob(&pump, spec(in, out6));
    CHECK(v.state == JobState::Failed && v.error.find("picture times") != std::string::npos && !fs::exists(pathFromUtf8(out6)));   // (a file with no picture packets has no timing)

    // The encoder dies: its reason, and the decoder is ended too.
    setFake("encdie", 50, 50);
    const std::string out7 = pathToUtf8(d / "out" / "encdie.mkv");
    v = runJob(&pump, spec(in, out7));
    CHECK(v.state == JobState::Failed && v.error.find("Error while opening encoder") != std::string::npos && !fs::exists(pathFromUtf8(out7)));

    // An output that is there is never touched.
    const std::string out8 = pathToUtf8(d / "out" / "taken.mkv");
    touch(pathFromUtf8(out8), "precious");
    setFake("ok", 3, 3);
    v = runJob(&pump, spec(in, out8));
    CHECK(v.state == JobState::Failed && v.error.find("already exists") != std::string::npos && slurp(out8) == "precious");

    // No window (a run with --headless): a plain refusal before anything starts.
    setFake("ok", 3, 3);
    v = runJob(nullptr, spec(in, pathToUtf8(d / "out" / "nowin.mkv")));
    CHECK(v.state == JobState::Failed && v.error.find("needs the app's window") != std::string::npos && slurp(fakeDir + "/decpid").empty());
    // A missing input.
    v = runJob(&pump, spec(pathToUtf8(d / "nothere.mkv"), pathToUtf8(d / "out" / "missing.mkv")));
    CHECK(v.state == JobState::Failed && v.error == "The file nothere.mkv does not exist");
}

// A host whose graphics driver takes only small pictures.
struct SmallTextureHost : ShaderLaneHost {
    ShaderLaneHost* inner;
    unsigned limit;
    SmallTextureHost(ShaderLaneHost* i, unsigned l) : inner(i), limit(l) {}
    std::shared_ptr<ShaderLane> openLane(const LaneParams& p) override { return inner->openLane(p); }
    unsigned maxTextureSize() const override { return limit; }
};

// A host that throws once the output has been claimed, as an allocation that fails would.
struct ThrowingHost : ShaderLaneHost {
    std::shared_ptr<ShaderLane> openLane(const LaneParams&) override { throw std::bad_alloc(); }
};

static void shaderJobTimingAndThrow()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "timing");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(d / "in.mkv");
    FakeClock clock;
    ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
    PumpThread gl(pump);

    // A video that starts 0.4 s into the file (pts 400 in milliseconds): the encoder is told, on the pipe input.
    setFake("ok", 6, 6);
    touch(fs::path(fakeDir) / "pts", "#tb 0: 1/1000\n400\n440\n480\n520\n560\n600\n");
    const std::string out1 = pathToUtf8(d / "out" / "late.mkv");
    JobView v = runJob(&pump, spec(in, out1));
    CHECK(v.state == JobState::Done);
    const std::string eargs = slurp(fakeDir + "/encargs");
    CHECK(eargs.find("-itsoffset\n0.400000\n-f") == std::string::npos);   // (its place is after -framerate and before the pipe input)
    CHECK(eargs.find("-itsoffset\n0.400000\n-i\npipe:0\n") != std::string::npos);

    // A video that starts with the file: no offset.
    setFake("ok", 4, 4);
    const std::string out2 = pathToUtf8(d / "out" / "early.mkv");
    v = runJob(&pump, spec(in, out2));
    CHECK(v.state == JobState::Done && slurp(fakeDir + "/encargs").find("-itsoffset") == std::string::npos);

    // A variable frame rate (one picture missing from an even run) is refused, in plain words, before anything is made.
    setFake("ok", 5, 5);
    touch(fs::path(fakeDir) / "pts", "#tb 0: 1/1000\n0\n40\n80\n120\n200\n240\n280\n320\n360\n400\n440\n480\n");
    const std::string out3 = pathToUtf8(d / "out" / "vfr.mkv");
    v = runJob(&pump, spec(in, out3));
    CHECK(v.state == JobState::Failed && v.error.find("not evenly spaced") != std::string::npos && !fs::exists(pathFromUtf8(out3)));
    CHECK(slurp(fakeDir + "/decpid").empty());   // no decoder was started

    // A timing probe that fails: the job says so (no guess from the printed rate), and makes nothing.
    setFake("ok", 3, 3);
    touch(fs::path(fakeDir) / "nocrc", "1");
    const std::string out5 = pathToUtf8(d / "out" / "nocrc.mkv");
    v = runJob(&pump, spec(in, out5));
    CHECK(v.state == JobState::Failed && v.error.find("Could not read the picture times") != std::string::npos && v.error.find("in.mkv") != std::string::npos);
    CHECK(!fs::exists(pathFromUtf8(out5)) && slurp(fakeDir + "/decpid").empty());

    // A file past the timing limits: ffmpeg is stopped and the reason is the file's length, not a silent wait or a guess (#1288).
    {
        setFake("ok", 3, 3);
        touch(fs::path(fakeDir) / "packets", "40");
        FrameTimingLimits few;
        few.maxPackets = 5;
        FrameTiming ft;
        std::string terr;
        CHECK(!inspectFrameTiming(fakeDir + "/ffmpeg", in, nullptr, ft, terr, few) && terr.find("too long to check its picture times (more than 5 pictures)") != std::string::npos);
        FrameTimingLimits tiny;
        tiny.maxBytes = 64;
        CHECK(!inspectFrameTiming(fakeDir + "/ffmpeg", in, nullptr, ft, terr, tiny) && terr.find("too long to check its picture times") != std::string::npos);
        CHECK(inspectFrameTiming(fakeDir + "/ffmpeg", in, nullptr, ft, terr) && ft.packets == 40 && ft.tbDen == 25 && ft.evenlySpaced);
        std::atomic<bool> stop{true};
        CHECK(!inspectFrameTiming(fakeDir + "/ffmpeg", in, &stop, ft, terr) && terr == "Cancelled");
    }

    // A picture larger than the graphics driver takes: refused before anything is made or started (#1288).
    {
        setFake("ok", 3, 3);
        SmallTextureHost small(&pump, 8);   // the fake input is 16 x 16
        const std::string out7 = pathToUtf8(d / "out" / "toolarge.mkv");
        v = runJob(&small, spec(in, out7));
        CHECK(v.state == JobState::Failed && v.error.find("larger than this graphics driver can take (8 a side)") != std::string::npos);
        CHECK(!fs::exists(pathFromUtf8(out7)) && slurp(fakeDir + "/decpid").empty());
    }

    // The output is made beside its name and moved over the placeholder at the end: the encoder was given a hidden work name, never the final one.
    setFake("ok", 4, 4);
    const std::string out6 = pathToUtf8(d / "out" / "staged.mkv");
    v = runJob(&pump, spec(in, out6));
    CHECK(v.state == JobState::Done);
    const std::string eargs6 = slurp(fakeDir + "/encargs");
    CHECK(eargs6.find(".vjexport-") != std::string::npos && eargs6.find("\n" + out6 + "\n") == std::string::npos);
    CHECK(slurp(out6).size() == 4u * kFrameBytes);
    for (const fs::directory_entry& e : fs::directory_iterator(d / "out")) CHECK(e.path().filename().string().compare(0, 10, ".vjexport-") != 0);   // no work file left

    // A throw after the output was claimed: a failed job, and the claimed (empty) file is gone.
    setFake("ok", 3, 3);
    ThrowingHost bad;
    const std::string out4 = pathToUtf8(d / "out" / "thrown.mkv");
    v = runJob(&bad, spec(in, out4));
    CHECK(v.state == JobState::Failed && v.error.find("stopped unexpectedly") != std::string::npos);
    CHECK(!fs::exists(pathFromUtf8(out4)));
}

// What the claim does when another process replaces the placeholder: the replacement is never overwritten and never removed.
static void outputClaimIdentity()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "claim");
    const std::string fin = pathToUtf8(d / "o" / "x.mkv");
    {   // the plain run: claim, write the work, publish
        OutputClaim c(fin, false);
        std::string err;
        CHECK(c.claim(err) && fs::exists(pathFromUtf8(fin)) && fs::exists(pathFromUtf8(c.workPath())) && c.workPath() != fin);
        touch(pathFromUtf8(c.workPath()), "result");
        CHECK(c.publish(err) && slurp(fin) == "result" && !c.owned());
    }
    {   // a second claim of the same name fails and touches nothing
        OutputClaim c(fin, false);
        std::string err;
        CHECK(!c.claim(err) && slurp(fin) == "result" && !c.owned());
    }
    const std::string fin2 = pathToUtf8(d / "o" / "y.mkv");
    {   // the placeholder is replaced by another file before the end: the job fails, the other file stays, the work goes
        OutputClaim c(fin2, false);
        std::string err;
        CHECK(c.claim(err));
        const std::string work = c.workPath();
        fs::remove(pathFromUtf8(fin2));
        touch(pathFromUtf8(fin2), "someone else's");
        touch(pathFromUtf8(work), "result");
        CHECK(!c.publish(err) && err.find("replaced") != std::string::npos);
        CHECK(slurp(fin2) == "someone else's" && !fs::exists(pathFromUtf8(work)));
    }
    // Replaced in the instant between the check and the move (#1288): where the move is an atomic exchange, the other file keeps its
    // name and its content and the result goes; nothing is renamed over it.
    for (const bool images : {false, true}) {
        const std::string probe = pathToUtf8(d / "o" / (images ? "probe_seq" : "probe.mkv"));
        OutputClaim pc(probe, images);
        std::string err;
        CHECK(pc.claim(err) && pc.publish(err));
#if defined(__APPLE__) || defined(__linux__)
        if (!pc.publishedAtomically()) std::puts("note: this filesystem has no atomic exchange; the race case is not run");
#endif
        if (!pc.publishedAtomically()) continue;
        const std::string finR = pathToUtf8(d / "o" / (images ? "race_seq" : "race.mkv"));
        OutputClaim c(finR, images);
        CHECK(c.claim(err));
        const std::string work = c.workPath();
        if (images) touch(pathFromUtf8(work) / "frame_000001.png", "p");
        else touch(pathFromUtf8(work), "result");
        const bool ok = c.publish(err, [&] {
            fs::remove(pathFromUtf8(finR));
            if (images) {
                fs::create_directory(pathFromUtf8(finR));
                touch(pathFromUtf8(finR) / "theirs.txt", "someone else's");
            } else {
                touch(pathFromUtf8(finR), "someone else's");
            }
        });
        CHECK(!ok && err.find("replaced") != std::string::npos && !c.owned());
        CHECK(slurp(images ? pathToUtf8(pathFromUtf8(finR) / "theirs.txt") : finR) == "someone else's");
        CHECK(!fs::exists(pathFromUtf8(work)));
        if (images) CHECK(!fs::exists(pathFromUtf8(finR) / "frame_000001.png"));
    }
    const std::string fin3 = pathToUtf8(d / "o" / "z.mkv");
    {   // discard() removes the placeholder only while it is still the one this claim made
        OutputClaim c(fin3, false);
        std::string err;
        CHECK(c.claim(err));
        const std::string work = c.workPath();
        c.discard();
        CHECK(!fs::exists(pathFromUtf8(fin3)) && !fs::exists(pathFromUtf8(work)));
        OutputClaim c2(fin3, false);
        CHECK(c2.claim(err));
        fs::remove(pathFromUtf8(fin3));
        touch(pathFromUtf8(fin3), "theirs");
        c2.discard();
        CHECK(slurp(fin3) == "theirs");
    }
    {   // a final name at the filesystem's component limit still gets a working name that fits (it does not repeat the final name)
        const std::string longName = std::string(250, 'n') + ".mkv";   // 254 bytes: valid on a 255-byte limit
        OutputClaim c(pathToUtf8(d / "o" / longName), false);
        std::string err;
        const bool ok = c.claim(err);
        CHECK(ok);
        if (ok) {
            CHECK(pathFromUtf8(c.workPath()).filename().string().size() < 60 && pathFromUtf8(c.workPath()).extension() == ".mkv");
            c.discard();
        }
    }
    const std::string seq = pathToUtf8(d / "o" / "seq");
    {   // an image sequence: the folder is the result
        OutputClaim c(seq, true);
        std::string err;
        CHECK(c.claim(err) && fs::is_directory(pathFromUtf8(c.workPath())));
        touch(pathFromUtf8(c.workPath()) / "frame_000001.png", "p");
        CHECK(c.publish(err) && fs::exists(pathFromUtf8(seq) / "frame_000001.png"));
    }
}

// The dialogs' answers belong to the opening of the window that asked.
static void mailbox()
{
    ExportMailbox m;
    const char* const two[] = {"/a.mkv", "/b.mkv", nullptr};
    const char* const folder[] = {"/out", nullptr};
    std::vector<std::string> files;
    std::string dir;
    bool dirSet = false;
    void* first = m.token();
    m.filesPicked(first, two);
    m.folderPicked(first, folder);
    m.take(files, dirSet, dir);
    CHECK(files.size() == 2 && dirSet && dir == "/out");
    m.take(files, dirSet, dir);
    CHECK(files.empty() && !dirSet);
    // A dialog asked in one opening answers after the window was closed and opened again: nothing lands in the new list.
    m.filesPicked(first, two);
    m.reopened();
    m.filesPicked(first, two);
    m.folderPicked(first, folder);
    m.take(files, dirSet, dir);
    CHECK(files.empty() && !dirSet);
    m.filesPicked(m.token(), two);   // the new opening's own dialog is heard
    m.take(files, dirSet, dir);
    CHECK(files.size() == 2);
    m.folderPicked(m.token(), nullptr);   // a cancelled folder dialog: an answer of nothing
    m.take(files, dirSet, dir);
    CHECK(dirSet && dir.empty());
}

// The shared ffmpeg handle when the setting changes under a probe (an injected prober stands in for finding and running ffmpeg).
static FfmpegInfo infoAt(const std::string& path)
{
    FfmpegInfo i;
    i.path = path;
    i.version.known = true;
    i.version.major = 7;
    i.version.text = "7.0";
    i.encoders = {"libx264", "ffv1", "flac", "aac"};
    return i;
}

static void handleGeneration()
{
    FfmpegHandle::Config a;
    a.userPath = "/a/ffmpeg";
    FfmpegHandle::Config b = a;
    b.userPath = "/b/ffmpeg";
    {   // a failure that belongs to the old setting is not the answer: the probe looks again with the new one
        FfmpegHandle h(a);
        std::vector<std::string> seen;
        h.setProber([&](const FfmpegHandle::Config& c, FfmpegInfo& info, std::string& err, const std::atomic<bool>*) {
            seen.push_back(c.userPath);
            if (seen.size() == 1) {
                h.configure(b);   // the person corrected the setting while the first probe ran
                err = "ffmpeg was not found";
                return false;
            }
            info = infoAt(c.userPath);
            return true;
        });
        std::string err;
        CHECK(h.ensureProbed(err) && seen.size() == 2 && seen[1] == "/b/ffmpeg" && h.snapshot().path == "/b/ffmpeg");
    }
    {   // a success for the old setting is not stored either, and resolve() answers with the new one
        FfmpegHandle h(a);
        int calls = 0;
        h.setProber([&](const FfmpegHandle::Config& c, FfmpegInfo& info, std::string&, const std::atomic<bool>*) {
            info = infoAt(c.userPath);
            if (++calls == 1) h.configure(b);
            return true;
        });
        std::string path, enc, vaapi, err;
        std::atomic<bool> cancel{false};
        CHECK(h.resolve("auto-h264", cancel, path, enc, vaapi, err) && calls == 2 && path == "/b/ffmpeg" && enc == "libx264");
    }
    {   // a probe that ends after the setting changed and still fails: the failure is for the setting now in use, which is reported
        FfmpegHandle h(a);
        h.setProber([&](const FfmpegHandle::Config& c, FfmpegInfo&, std::string& err, const std::atomic<bool>*) {
            err = "no ffmpeg at " + c.userPath;
            return false;
        });
        std::string err;
        CHECK(!h.ensureProbed(err) && err == "no ffmpeg at /a/ffmpeg");
        h.configure(b);
        CHECK(!h.ensureProbed(err) && err == "no ffmpeg at /b/ffmpeg");
    }
    {   // the window's probe thread: a probeAsync() that comes while one runs is not lost
        ExportSession session(a);
        std::atomic<bool> release{false};
        std::atomic<int> calls{0};
        std::mutex mu;
        std::string last;
        session.ffmpeg()->setProber([&](const FfmpegHandle::Config& c, FfmpegInfo& info, std::string&, const std::atomic<bool>*) {
            ++calls;
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            info = infoAt(c.userPath);
            std::lock_guard<std::mutex> lk(mu);
            last = c.userPath;
            return true;
        });
        session.probeAsync();
        while (calls.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        session.configure(b);   // while the first probe is inside the prober
        release = true;
        const auto t0 = Clock::now();
        while ((session.probing() || session.ffmpeg()->snapshot().path != "/b/ffmpeg") && msSince(t0) < kPromptMs) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(!session.probing() && session.ffmpeg()->snapshot().path == "/b/ffmpeg");
    }
}

static void plainJobThrow()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "plainthrow");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(d / "in.mkv");
    setFake("ok", 3, 3);
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    const std::string out = pathToUtf8(d / "out" / "plain.mkv");
    ExportQueue q;
    q.add(makeFfmpegExportJob(fakeHandle(), lossless, in, out, [&] {
        CHECK(fs::exists(pathFromUtf8(out)));   // the claim is there when the throw comes
        throw std::bad_alloc();
    }), JobInfo{in, lossless.name, out});
    q.waitIdle(30000);
    const std::vector<JobView> jobs = q.snapshot();
    CHECK(jobs.size() == 1 && jobs[0].state == JobState::Failed && jobs[0].error.find("stopped unexpectedly") != std::string::npos);
    CHECK(!fs::exists(pathFromUtf8(out)));
}

static void shaderJobShaderFails()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "fail");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(d / "in.mkv");
    FakeClock clock;
    auto fst = std::make_shared<FakeState>();
    fst->failAt = 2;
    ShaderPump pump([&](const LaneParams&) { auto p = std::unique_ptr<FakeProc>(new FakeProc(&clock, 0, 0, fst)); return std::unique_ptr<LaneProcessor>(std::move(p)); });
    PumpThread gl(pump);
    setFake("ok", 30, 30);
    const std::string out = pathToUtf8(d / "out" / "f.mkv");
    const JobView v = runJob(&pump, spec(in, out));
    CHECK(v.state == JobState::Failed && v.error == "the shader broke" && !fs::exists(pathFromUtf8(out)));
}

static void shaderJobCancel()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "cancel");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(d / "in.mkv");
    FakeClock clock;
    // A pump that never serves: the lane stays full, both children wait, and the cancel has to end everything promptly.
    ShaderPump pump([&](const LaneParams&) { return std::unique_ptr<LaneProcessor>(new FakeProc(&clock, 0, 0)); });
    setFake("hang", 5, 5);   // the decoder gives one picture and sleeps 30 s
    const std::string out = pathToUtf8(d / "out" / "c.mkv");
    ExportQueue q;
    const ShaderJobSpec s = spec(in, out);
    const int id = q.add(makeShaderExportJob(fakeHandle(), &pump, s), JobInfo{s.input, s.shaderName, s.output});
    const auto t0 = Clock::now();
    for (int i = 0; i < 400 && slurp(fakeDir + "/encpid").empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK(!slurp(fakeDir + "/encpid").empty());   // both children are running
    q.cancel(id);
    CHECK(q.waitIdle(kPromptMs));
    CHECK(msSince(t0) < kPromptMs);
    JobView v;
    for (const JobView& j : q.snapshot())
        if (j.id == id) v = j;
    CHECK(v.state == JobState::Cancelled);
    CHECK(!fs::exists(pathFromUtf8(out)));
    // The children are gone (the decoder slept 30 s on its own).
    const std::string decpid = slurp(fakeDir + "/decpid");
    if (!decpid.empty()) CHECK(::kill((pid_t)std::atoi(decpid.c_str()), 0) != 0);

    // The queue's destructor with a job running is prompt too (the app quits).
    setFake("hang", 5, 5);
    const auto t1 = Clock::now();
    {
        ExportQueue q2;
        const std::string out2 = pathToUtf8(d / "out" / "c2.mkv");
        q2.add(makeShaderExportJob(fakeHandle(), &pump, spec(in, out2)), JobInfo{in, "fake", out2});
        for (int i = 0; i < 400 && slurp(fakeDir + "/encpid").empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    CHECK(msSince(t1) < kPromptMs);
}

// The CLI: --export-shader NAME through runExportCli with a host, against the fake ffmpeg.
static void cliShaders()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export_shader", "cli");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    writeFake();
    setFake("ok", 5, 5);
    touch(d / "a.mkv");
    PresetStore store(pathToUtf8(d / "presets.ini"));
    FfmpegHandle::Config cfg;
    cfg.userPath = fakeDir + "/ffmpeg";
    FakeClock clock;
    ShaderPump pump([&](const LaneParams&) { return std::unique_ptr<LaneProcessor>(new FakeProc(&clock, 0, 0)); });
    ExportCliShaders sh;
    sh.host = &pump;
    sh.resolve = [](const std::string& n) { return n == "fake" ? std::string("/s/fake.slangp") : std::string(); };
    sh.pump = [&pump] { pump.run(2000000); };

    auto run = [&](const ExportCliArgs& a, const ExportCliShaders* shp, std::string& out, std::string& err) {
        std::FILE* fo = std::tmpfile();
        std::FILE* fe = std::tmpfile();
        const int rc = runExportCli(a, store, cfg, fo, fe, {}, shp);
        auto drain = [](std::FILE* f) {
            std::string r;
            std::rewind(f);
            char buf[512];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) r.append(buf, n);
            std::fclose(f);
            return r;
        };
        out = drain(fo);
        err = drain(fe);
        return rc;
    };
    std::string out, err;
    ExportCliArgs a;
    a.files = {pathToUtf8(d / "a.mkv")};
    a.presets = {"Lossless (FFV1 + FLAC, MKV)"};
    a.dir = pathToUtf8(d / "o");
    a.shaders = {"fake"};
    // No window (a headless run passes no shaders): refused with one line, exit 2, nothing run.
    CHECK(run(a, nullptr, out, err) == 2 && err == "--export-shader needs a window\n" && out.empty());
    ExportCliShaders none;
    CHECK(run(a, &none, out, err) == 2 && err == "--export-shader needs a window\n");
    // An unknown shader, two encoders, a bad size: usage errors.
    ExportCliArgs b = a;
    b.shaders = {"fake", "nope"};
    CHECK(run(b, &sh, out, err) == 2 && err.find("unknown --export-shader 'nope'") == 0 && out.empty());
    b = a;
    b.presets = {"Lossless (FFV1 + FLAC, MKV)", "Share (H.264 MP4)"};
    CHECK(run(b, &sh, out, err) == 2 && err.find("--export-shader takes one --export-preset") == 0);
    b = a;
    b.shaderSize = "huge";
    CHECK(run(b, &sh, out, err) == 2 && err.find("--export-shader-size: 'huge' is not a size") == 0);
    b = a;
    b.shaders.clear();
    b.shaderSize = "2x";
    CHECK(run(b, &sh, out, err) == 2 && err == "--export-shader-size needs --export-shader\n");
    // The run: only the shaded file is made (the plain re-encode is --export alone), named after the shader, at the size asked.
    a.shaderSize = "1x";
    CHECK(run(a, &sh, out, err) == 0 && err.empty());
    CHECK(out.find("export: 1 job(s), 0 failed\n") != std::string::npos);
    CHECK(out.find("-> " + pathToUtf8(d / "o" / "a fake.mkv") + "\n") != std::string::npos && fs::exists(d / "o" / "a fake.mkv"));
    CHECK(!fs::exists(d / "o" / "a Lossless (FFV1 + FLAC, MKV).mkv"));
    CHECK(run(a, &sh, out, err) == 0 && fs::exists(d / "o" / "a fake (2).mkv"));   // again: numbered, never over
    // A failing job: exit 1 and the reason.
    setFake("short", 3, 3);
    a.dir = pathToUtf8(d / "o2");
    CHECK(run(a, &sh, out, err) == 1 && err.find("export: FAIL ") != std::string::npos && err.find("in the middle of a picture") != std::string::npos);

    ShaderOutputSize sz;
    std::string e;
    CHECK(parseShaderSizeText("4x", sz, e) && sz.kind == ShaderOutputSize::Kind::Multiple && sz.value == 4);
    CHECK(parseShaderSizeText("2X", sz, e) && sz.value == 2);
    CHECK(parseShaderSizeText("1080", sz, e) && sz.kind == ShaderOutputSize::Kind::Lines && sz.value == 1080);
    CHECK(parseShaderSizeText("720p", sz, e) && sz.kind == ShaderOutputSize::Kind::Lines && sz.value == 720);
    for (const char* bad : {"", "x", "0x", "9x", "4 x", "-2x", "1e3", "15", "1441", "99999999999", "p"}) CHECK(!parseShaderSizeText(bad, sz, e) && !e.empty());
}
#endif

int main()
{
    sizes();
    rates();
    audioContainers();
    framecrcParser();
    args();
    planning();
    selection();
    pumpBudgetAndOrder();
    pumpHeldBackAndFlush();
    pumpFailureAndShutdown();
    laneBuffers();
#if defined(_WIN32)
    std::printf("NOTE: the child-process tests need a POSIX shell and were left out\n");
#else
    shaderJob();
    shaderJobTimingAndThrow();
    plainJobThrow();
    outputClaimIdentity();
    handleGeneration();
    mailbox();
    shaderJobShaderFails();
    shaderJobCancel();
    cliShaders();
#endif
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_export_shader_unit: OK\n");
    return 0;
}
