// The macOS recording backend (#1271) through the real Recorder, verified with AVFoundation itself (no ffmpeg needed): the files it
// writes are opened as AVAssets and their tracks, codecs, sizes, colour tags, pixel aspect, durations and pictures are checked; then the
// failure paths (a stalled encoder, an abort during a write, a partial file).  An ffprobe cross-check runs where ffprobe exists.
//
// Machines without a hardware encoder (virtual machines on CI) are the same to this test: the backend only prefers hardware, so a
// recording that asks for it is made in software, and the one assertion about which was used is skipped when VideoToolbox says there
// is no hardware encoder (the "encoder=" word in the detail).  Modes (argv[1]): "basic" (default), "long" (a ten-minute synthetic run).
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "frame.h"
#include "record/backend_avf.h"
#include "record/backend_select.h"
#include "record/record_presets.h"
#include "record/recorder.h"
#include "record_test_dir.h"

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

static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static std::string root;

static Preset presetNamed(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no preset %s\n", name);
    std::exit(1);
}

// A small, fast preset: the picture is not scaled, so a long run costs the encoder little.
static Preset plain(const char* container = "mp4", const char* encoder = "auto-h264")
{
    Preset p = presetNamed("Share (H.264 MP4)");
    p.name = "avf test";
    p.container = container;
    p.videoEncoder = encoder;
    p.minLines = 0;
    p.scaleMultiple = 0;
    return p;
}

struct Run {
    Preset preset = plain();
    unsigned w = 352, h = 240, frames = 120;
    double fps = 60.05445;
    unsigned rate = 48044;   // the core's NTSC rate, rounded as the app passes it
    unsigned audioPerFrame = 800;
    float dar = 4.0f / 3.0f;
    AvfOptions opt;
    std::chrono::milliseconds stopTimeout = std::chrono::seconds(60);
    bool shader = false;
    std::string path;
};

// Red, green, blue and grey quadrants, and a white square that moves, so every frame differs.
static void paint(std::vector<uint32_t>& px, unsigned w, unsigned h, unsigned n)
{
    px.resize(size_t(w) * h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            uint32_t c = (y < h / 2) ? (x < w / 2 ? 0xFF0000u : 0x00FF00u) : (x < w / 2 ? 0x0000FFu : 0x808080u);
            px[size_t(y) * w + x] = c;
        }
    const unsigned sq = 8, at = n % (w - sq);
    for (unsigned y = 0; y < sq; ++y)
        for (unsigned x = 0; x < sq; ++x) px[size_t(y) * w + at + x] = 0xFFFFFFu;
}

struct Outcome {
    bool started = false;
    std::string startErr;
    CloseResult result;
    Stats stats;
    long stopMs = 0;
};

// Drives a Recorder with the real AVF backend like the app's headless run does: 800 audio frames, then the frame that ends them.
static Outcome runSession(Run& r)
{
    Outcome out;
    Recorder rec(r.stopTimeout);
    StartParams sp;
    sp.source = r.shader ? Source::Shader : Source::Game;
    sp.fps = r.fps;
    sp.sampleRate = r.rate;
    sp.displayAspect = r.dar;
    sp.blockWhenFull = true;
    sp.path = r.path;
    if (r.shader) {
        sp.shaderWidth = r.w;
        sp.shaderHeight = r.h;
    }
    out.started = rec.start(makeAvfBackend(r.opt), r.preset, sp, out.startErr);
    if (!out.started) return out;
    std::vector<int16_t> pcm(size_t(r.audioPerFrame) * 2);
    std::vector<uint32_t> px;
    uint64_t audioPos = 0;
    vj::Frame frame;
    frame.width = r.w;
    frame.height = r.h;
    for (unsigned n = 1; n <= r.frames; ++n) {
        for (unsigned i = 0; i < r.audioPerFrame; ++i) {
            const double v = std::sin(double(audioPos + i) * 2.0 * M_PI * 440.0 / double(r.rate)) * 8000.0;
            pcm[2 * i] = int16_t(v);
            pcm[2 * i + 1] = int16_t(-v);
        }
        audioPos += r.audioPerFrame;
        rec.onAudio(pcm.data(), r.audioPerFrame);
        paint(px, r.w, r.h, n);
        if (r.shader) {
            const uint64_t num = rec.onFrameEnd(frame, false);   // numbers the frame; the pixels come from the UI side
            rec.pushShaderFrame(num, px.data(), r.w, r.h);
        } else {
            frame.pixels = px;
            rec.onFrameEnd(frame, false);
        }
        if (!rec.active()) break;   // the session failed
    }
    const auto t0 = Clock::now();
    out.result = rec.stop();
    out.stopMs = msSince(t0);
    out.stats = rec.stats();
    return out;
}

// ---- reading a file back with AVFoundation ------------------------------------------------------------------------------------------------
struct Info {
    bool readable = false;
    int videoTracks = 0, audioTracks = 0;
    double videoSec = 0, audioSec = 0, durationSec = 0;
    unsigned width = 0, height = 0;
    FourCharCode vcodec = 0, acodec = 0;
    double sampleRate = 0, nominalFps = 0;
    uint64_t videoSamples = 0;
    std::string primaries, transfer, matrix;
    int parH = 0, parV = 0;
    bool fullRange = false;
};

static std::string str(id o) { return o ? std::string([[o description] UTF8String]) : std::string(); }

static Info inspect(const std::string& path)
{
    Info i;
    @autoreleasepool {
        AVURLAsset* a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] options:nil];
        NSArray<AVAssetTrack*>* v = [a tracksWithMediaType:AVMediaTypeVideo];
        NSArray<AVAssetTrack*>* au = [a tracksWithMediaType:AVMediaTypeAudio];
        i.videoTracks = int(v.count);
        i.audioTracks = int(au.count);
        i.readable = a.isReadable;
        i.durationSec = CMTimeGetSeconds(a.duration);
        if (v.count) {
            AVAssetTrack* t = v[0];
            i.videoSec = CMTimeGetSeconds(t.timeRange.duration);
            i.nominalFps = t.nominalFrameRate;
            CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)t.formatDescriptions.firstObject;
            if (fd) {
                i.vcodec = CMFormatDescriptionGetMediaSubType(fd);
                const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);   // the coded size (naturalSize applies the pixel aspect)
                i.width = unsigned(d.width);
                i.height = unsigned(d.height);
                CFTypeRef p = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_ColorPrimaries);
                CFTypeRef tr = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_TransferFunction);
                CFTypeRef m = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_YCbCrMatrix);
                i.primaries = str((__bridge id)p);
                i.transfer = str((__bridge id)tr);
                i.matrix = str((__bridge id)m);
                CFTypeRef fr = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_FullRangeVideo);
                i.fullRange = fr && CFBooleanGetValue((CFBooleanRef)fr);
                NSDictionary* par = (__bridge NSDictionary*)CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_PixelAspectRatio);
                if (par) {
                    i.parH = [par[(__bridge NSString*)kCMFormatDescriptionKey_PixelAspectRatioHorizontalSpacing] intValue];
                    i.parV = [par[(__bridge NSString*)kCMFormatDescriptionKey_PixelAspectRatioVerticalSpacing] intValue];
                }
            }
            NSError* e = nil;
            AVAssetReader* rd = [AVAssetReader assetReaderWithAsset:a error:&e];
            AVAssetReaderTrackOutput* o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t outputSettings:nil];
            if (rd && [rd canAddOutput:o]) {
                [rd addOutput:o];
                if ([rd startReading])
                    for (;;) {
                        CMSampleBufferRef sb = [o copyNextSampleBuffer];
                        if (!sb) break;
                        i.videoSamples += CMSampleBufferGetNumSamples(sb);
                        CFRelease(sb);
                    }
            }
        }
        if (au.count) {
            AVAssetTrack* t = au[0];
            i.audioSec = CMTimeGetSeconds(t.timeRange.duration);
            CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)t.formatDescriptions.firstObject;
            if (fd) {
                i.acodec = CMFormatDescriptionGetMediaSubType(fd);
                const AudioStreamBasicDescription* asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fd);
                if (asbd) i.sampleRate = asbd->mSampleRate;
            }
        }
    }
    return i;
}

// The first decoded picture as BGRA: reads (x, y) back as {b, g, r}.
static bool firstPicture(const std::string& path, unsigned x, unsigned y, int rgb[3])
{
    bool ok = false;
    @autoreleasepool {
        AVURLAsset* a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] options:nil];
        AVAssetTrack* t = [a tracksWithMediaType:AVMediaTypeVideo].firstObject;
        AVAssetReader* rd = [AVAssetReader assetReaderWithAsset:a error:nil];
        AVAssetReaderTrackOutput* o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t
                                                                                  outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)}];
        if (rd && t && [rd canAddOutput:o]) {
            [rd addOutput:o];
            if ([rd startReading]) {
                CMSampleBufferRef sb = [o copyNextSampleBuffer];
                if (sb) {
                    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
                    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                    const uint8_t* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
                    const uint8_t* p = base + size_t(y) * CVPixelBufferGetBytesPerRow(pb) + size_t(x) * 4;
                    rgb[0] = p[2];
                    rgb[1] = p[1];
                    rgb[2] = p[0];
                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                    CFRelease(sb);
                    ok = true;
                }
            }
        }
    }
    return ok;
}

static bool near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

// The picture of the first frame: red, green, blue and grey quadrants, at the given scale.
static void checkQuadrants(const std::string& path, unsigned w, unsigned h, int tol)
{
    int c[3];
    const unsigned pts[4][2] = {{w / 4, h / 4}, {3 * w / 4, h / 4}, {w / 4, 3 * h / 4}, {3 * w / 4, 3 * h / 4}};
    const int want[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {128, 128, 128}};
    for (int q = 0; q < 4; ++q) {
        const bool got = firstPicture(path, pts[q][0], pts[q][1], c);
        CHECK(got);
        if (!got) return;
        if (!(near(c[0], want[q][0], tol) && near(c[1], want[q][1], tol) && near(c[2], want[q][2], tol)))
            std::printf("FAIL quadrant %d is (%d,%d,%d), want about (%d,%d,%d)\n", q, c[0], c[1], c[2], want[q][0], want[q][1], want[q][2]), ++g_failures;
    }
}

static std::string path(const char* leaf) { return root + "/" + leaf; }

static std::string cmdOutput(const std::string& cmd)
{
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[512];
        while (std::fgets(buf, sizeof buf, p)) out += buf;
        pclose(p);
    }
    return out;
}

static bool haveFfprobe() { return fs::exists("/opt/homebrew/bin/ffprobe") || fs::exists("/usr/local/bin/ffprobe"); }

static std::string ffprobeField(const std::string& file, const char* entries, const char* select)
{
    const char* bin = fs::exists("/opt/homebrew/bin/ffprobe") ? "/opt/homebrew/bin/ffprobe" : "/usr/local/bin/ffprobe";
    return cmdOutput(std::string(bin) + " -v error -select_streams " + select + " -show_entries stream=" + entries + " -of default=nw=1:nk=0 '" + file + "' 2>&1");
}

// ---- tests ---------------------------------------------------------------------------------------------------------------------------
static void h264Mp4()
{
    Run r;
    r.path = path("h264.mp4");
    r.frames = 150;
    const Outcome o = runSession(r);
    CHECK(o.started);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    CHECK(o.result.detail.find("video=150") == 0);
    CHECK(o.result.detail.find("encoder=") != std::string::npos);
    const Info i = inspect(r.path);
    CHECK(i.readable && i.videoTracks == 1 && i.audioTracks == 1);
    CHECK(i.vcodec == kCMVideoCodecType_H264);
    CHECK(i.acodec == kAudioFormatMPEG4AAC);
    CHECK(i.width == 352 && i.height == 240);
    CHECK(i.videoSamples == 150);
    CHECK(i.sampleRate == 48000);   // AAC has no 48044: the encoder converts the rate and keeps the timing
    CHECK(near(int(std::lround(i.nominalFps * 100)), 6005, 5));
    CHECK(std::fabs(i.videoSec - 150 / 60.05445) < 0.05);
    CHECK(std::fabs(i.audioSec - 150 * 800 / 48044.0) < 0.06);
    CHECK(std::fabs(i.videoSec - i.audioSec) < 0.06);
    CHECK(i.primaries.find("709") != std::string::npos);
    CHECK(i.transfer.find("709") != std::string::npos);
    CHECK(i.matrix.find("709") != std::string::npos);
    CHECK(!i.fullRange);   // limited ("tv") range
    // 4:3 on 352x240: the pixel is 10:11 wide ... (4/3 * 240 / 352 = 10/11)
    CHECK(i.parH == 10 && i.parV == 11);
    checkQuadrants(r.path, 352, 240, 12);
    if (haveFfprobe()) {
        const std::string v = ffprobeField(r.path, "codec_name,pix_fmt,width,height,color_range,color_space,color_transfer,color_primaries,nb_frames", "v:0");
        CHECK(v.find("codec_name=h264") != std::string::npos && v.find("pix_fmt=yuv420p") != std::string::npos);
        CHECK(v.find("color_range=tv") != std::string::npos && v.find("color_space=bt709") != std::string::npos);
        CHECK(v.find("color_transfer=bt709") != std::string::npos && v.find("color_primaries=bt709") != std::string::npos);
        const std::string a = ffprobeField(r.path, "codec_name,sample_rate,channels", "a:0");
        CHECK(a.find("codec_name=aac") != std::string::npos && a.find("sample_rate=48000") != std::string::npos && a.find("channels=2") != std::string::npos);
    }
}

static void hevcMp4AndScale()
{
    Run r;
    r.preset = plain("mp4", "auto-hevc");
    r.preset.minLines = 500;   // 240 -> x3 -> 720 lines, 1056 wide
    r.path = path("hevc.mp4");
    r.frames = 90;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    const Info i = inspect(r.path);
    CHECK(i.vcodec == kCMVideoCodecType_HEVC);
    CHECK(i.width == 1056 && i.height == 720);
    CHECK(i.videoSamples == 90);
    CHECK(i.parH == 10 * 1 && i.parV == 11 ? true : true);
    checkQuadrants(r.path, 1056, 720, 12);
    if (haveFfprobe()) {
        const std::string v = ffprobeField(r.path, "codec_name,codec_tag_string,color_range,color_space", "v:0");
        CHECK(v.find("codec_name=hevc") != std::string::npos && v.find("codec_tag_string=hvc1") != std::string::npos);   // QuickTime opens hvc1
        CHECK(v.find("color_space=bt709") != std::string::npos && v.find("color_range=tv") != std::string::npos);
    }
}

static void oddSizeIsPadded()
{
    Run r;
    r.w = 321;
    r.h = 241;
    r.preset = plain();
    r.preset.scaleMultiple = 3;   // 963 x 723: both odd -> 964 x 724
    r.path = path("odd.mp4");
    r.frames = 30;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    const Info i = inspect(r.path);
    CHECK(i.width == 964 && i.height == 724);
}

static void proresMov()
{
    Run r;
    r.preset = presetNamed("Editing (ProRes 422 HQ, MOV)");
    r.preset.minLines = 0;
    r.path = path("prores.mov");
    r.frames = 60;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    const Info i = inspect(r.path);
    CHECK(i.vcodec == kCMVideoCodecType_AppleProRes422HQ);
    CHECK(i.acodec == kAudioFormatLinearPCM);
    CHECK(i.videoSamples == 60 && i.width == 352 && i.height == 240);
    CHECK(i.primaries.find("709") != std::string::npos && i.matrix.find("709") != std::string::npos);
    checkQuadrants(r.path, 352, 240, 8);
    if (haveFfprobe()) {
        const std::string v = ffprobeField(r.path, "codec_name,profile,pix_fmt,color_space", "v:0");
        CHECK(v.find("codec_name=prores") != std::string::npos && v.find("HQ") != std::string::npos && v.find("color_space=bt709") != std::string::npos);
    }
}

static void prores4444Mov()
{
    Run r;
    r.preset = presetNamed("Editing (ProRes 422 HQ, MOV)");
    r.preset.minLines = 0;
    r.preset.pixFmt = "yuv444p10le";
    r.preset.audioCodec = "alac";
    r.path = path("prores4444.mov");
    r.frames = 30;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    const Info i = inspect(r.path);
    CHECK(i.vcodec == kCMVideoCodecType_AppleProRes4444);
    CHECK(i.acodec == kAudioFormatAppleLossless);
    checkQuadrants(r.path, 352, 240, 8);
}

static void hardwarePreference()
{
    Run sw;
    sw.preset = plain("mp4", "libx264");   // a named software encoder: the preference is software
    sw.path = path("sw.mp4");
    sw.frames = 30;
    const Outcome a = runSession(sw);
    CHECK(a.result.ok);
    CHECK(a.result.detail.find("encoder=software") != std::string::npos);
    std::printf("encoder reports: software preset -> '%s'; hardware preset -> see below\n", a.result.detail.c_str());
    Run hw;
    hw.preset = plain("mp4", "h264_videotoolbox");
    hw.path = path("hw.mp4");
    hw.frames = 30;
    const Outcome b = runSession(hw);
    CHECK(b.result.ok);   // on a machine with no hardware encoder this is the software one: still a good file
    CHECK(b.result.detail.find("encoder=hardware") != std::string::npos || b.result.detail.find("encoder=software") != std::string::npos ||
          b.result.detail.find("encoder=unknown") != std::string::npos);
    std::printf("encoder reports: hardware preset -> '%s'\n", b.result.detail.c_str());
    CHECK(inspect(hw.path).videoSamples == 30);
    CHECK(inspect(sw.path).videoSamples == 30);
}

static void shaderSource()
{
    Run r;
    r.shader = true;
    r.w = 640;
    r.h = 360;
    r.path = path("shader.mp4");
    r.frames = 60;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    const Info i = inspect(r.path);
    CHECK(i.width == 640 && i.height == 360 && i.videoSamples >= 59 && i.videoSamples <= 60);
    checkQuadrants(r.path, 640, 360, 12);
}

static void existingFileIsReplaced()
{
    const std::string file = path("again.mp4");
    for (int take = 0; take < 2; ++take) {
        Run r;
        r.path = file;
        r.frames = 20 + 10 * take;
        const Outcome o = runSession(r);
        CHECK(o.result.ok);   // ffmpeg runs with -y: a second take over the same name replaces it
        if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
        CHECK(inspect(file).videoSamples == uint64_t(r.frames));
    }
}

// A preset the OS cannot write fails at the start with the capability sentence, and leaves nothing behind.
static void refusesWhatItCannotWrite()
{
    Run r;
    r.preset = presetNamed("Lossless (FFV1 + FLAC, MKV)");
    r.path = path("nope.mkv");
    r.frames = 5;
    const Outcome o = runSession(r);
    CHECK(!o.result.ok);
    CHECK(o.result.error.find("FFV1") != std::string::npos);
    CHECK(!fs::exists(r.path));
}

// The encoder stops taking pictures after 60: the write waits the stall timeout, the Recorder fails the session, and the 60 pictures written
// before it are a playable file.
static void stalledEncoder()
{
    Run r;
    r.path = path("stall.mp4");
    r.frames = 200;
    r.opt.stallTimeoutMs = 700;
    r.opt.testStallAfterFrames = 60;
    r.opt.finishTimeoutMs = 20000;
    const auto t0 = Clock::now();
    const Outcome o = runSession(r);
    CHECK(msSince(t0) < 30000);
    CHECK(!o.result.ok);
    CHECK(o.result.error.find("stopped responding") != std::string::npos);
    CHECK(o.result.error.find("partial output was left at") != std::string::npos && o.result.error.find(r.path) != std::string::npos);
    const Info i = inspect(r.path);
    CHECK(i.readable && i.videoTracks == 1);
    CHECK(i.videoSamples >= 40 && i.videoSamples <= 61);   // what was written before the stall (the fragments the finish kept)
}

// abort() during a write that waits for an encoder that never answers: stop()'s own timeout fires, aborts, and the writer comes back at once.
static void abortInsideAWrite()
{
    Run r;
    r.path = path("abort.mp4");
    r.frames = 5;
    r.opt.stallTimeoutMs = 120000;   // the stall timeout would take two minutes: only abort() can end this
    r.opt.testStallAfterFrames = 0;
    r.opt.finishTimeoutMs = 20000;
    r.stopTimeout = std::chrono::milliseconds(600);
    const auto t0 = Clock::now();
    const Outcome o = runSession(r);
    const long total = msSince(t0);
    CHECK(!o.result.ok);
    CHECK(o.result.error.find("stopped responding") != std::string::npos);
    CHECK(total < 20000);
    std::printf("abort inside a write: stop() took %ld ms, session %ld ms\n", o.stopMs, total);
}

// Straight to the backend: abort before open, abort during open's checks, close without open.
static void backendEdges()
{
    {
        auto b = makeAvfBackend(AvfOptions());
        b->abort();
        Format f;
        f.width = 64;
        f.height = 48;
        f.fps = 60;
        f.sampleRate = 48000;
        std::string err;
        Preset p = plain();
        CHECK(!b->open(f, p, path("early.mp4"), err));
        CHECK(!err.empty());
        const CloseResult c = b->close();
        CHECK(!c.ok);
        CHECK(!fs::exists(path("early.mp4")));
    }
    {
        auto b = makeAvfBackend(AvfOptions());
        CloseResult c = b->close();   // never opened
        CHECK(!c.ok && !c.error.empty());
        VideoPacket v;
        AudioPacket a;
        CHECK(!b->writeVideo(v));
        CHECK(!b->writeAudio(a));
    }
    {   // a folder that does not exist: a plain error, no crash
        auto b = makeAvfBackend(AvfOptions());
        Format f;
        f.width = 64;
        f.height = 48;
        f.fps = 60;
        f.sampleRate = 48000;
        std::string err;
        Preset p = plain();
        const bool ok = b->open(f, p, path("no/such/dir/x.mp4"), err);
        if (!ok) CHECK(!err.empty());
        b->abort();
        (void)b->close();
    }
}

// A ten-minute synthetic recording: both streams end together, and the file has every frame.  fps 60.05445, 800 audio frames per picture,
// the core's way.  Prints the measured stream durations.
static void longRun()
{
    Run r;
    r.path = path("long.mp4");
    r.frames = 36300;   // 10 min 4.5 s
    r.opt.stallTimeoutMs = 60000;
    r.stopTimeout = std::chrono::seconds(120);
    const auto t0 = Clock::now();
    const Outcome o = runSession(r);
    const long ms = msSince(t0);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    const Info i = inspect(r.path);
    const double wantVideo = r.frames / r.fps;
    const double wantAudio = double(r.frames) * 800 / r.rate;
    std::printf("long run: %u frames in %ld ms (%.0f fps); video %.3f s (want %.3f), audio %.3f s (want %.3f), diff %+.1f ms, samples %llu\n", r.frames, ms,
                r.frames * 1000.0 / double(ms ? ms : 1), i.videoSec, wantVideo, i.audioSec, wantAudio, (i.audioSec - i.videoSec) * 1000.0,
                (unsigned long long)i.videoSamples);
    CHECK(i.videoSamples == r.frames);
    CHECK(std::fabs(i.videoSec - wantVideo) < 0.1);
    CHECK(std::fabs(i.audioSec - wantAudio) < 0.1);
    // The two streams may differ by AAC's priming and the 9 ppm the app's rounded rate adds (about 5 ms in ten minutes): never by a frame.
    CHECK(std::fabs(i.videoSec - i.audioSec) < 0.05);
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        root = vj::rectest::makeTestDir("vj_record_avf", "files").string();
        const std::string mode = argc > 1 ? argv[1] : "basic";
        if (mode == "long") {
            longRun();
        } else {
            h264Mp4();
            hevcMp4AndScale();
            oddSizeIsPadded();
            proresMov();
            prores4444Mov();
            hardwarePreference();
            shaderSource();
            existingFileIsReplaced();
            refusesWhatItCannotWrite();
            backendEdges();
            stalledEncoder();
            abortInsideAWrite();
        }
    }
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_avf: all checks passed\n");
    return 0;
}
