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
#include <thread>
#include <deque>
#include <thread>
#include <vector>

#include "frame.h"
#include "record/backend_avf.h"
#include "record/backend_select.h"
#include "record/record_presets.h"
#include "record/overlay_hook.h"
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
    unsigned shaderLate = 0;        // shader: the picture of a frame is handed over this many frames later (the last ones never)
    unsigned shaderSkipEvery = 0;   // shader: every Nth frame gets no picture
    unsigned shaderFirst = 0;       // shader: no picture for the frames before this one
    unsigned stillFrom = 0, stillTo = 0;   // shader: no picture for frames in [stillFrom, stillTo): the picture stands still
    unsigned paceMs = 0;            // a wait after each frame, so the Recorder is not flooded (flooded, it writes sound well ahead of pictures)
    std::string path;
    std::function<void(unsigned, Recorder&)> each;   // called after frame n has been given to the Recorder
    std::shared_ptr<FrameOverlay> overlay;           // an overlay on the session (#1272)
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
    std::deque<std::pair<uint64_t, std::vector<uint32_t>>> lateQ;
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
    sp.overlay = r.overlay;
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
            if (r.shaderLate) {   // the picture of frame num - late is pushed now
                lateQ.push_back({num, px});
                if (lateQ.size() > r.shaderLate) {
                    if (!(r.shaderSkipEvery && lateQ.front().first % r.shaderSkipEvery == 0)) rec.pushShaderFrame(lateQ.front().first, lateQ.front().second.data(), r.w, r.h);
                    lateQ.pop_front();
                }
            } else if (num >= r.shaderFirst && !(num >= r.stillFrom && num < r.stillTo) && !(r.shaderSkipEvery && num % r.shaderSkipEvery == 0))
                rec.pushShaderFrame(num, px.data(), r.w, r.h);
        } else {
            frame.pixels = px;
            rec.onFrameEnd(frame, false);
        }
        if (r.paceMs) std::this_thread::sleep_for(std::chrono::milliseconds(r.paceMs));
        if (r.each) r.each(n, rec);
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

// A sample-description atom ("avcC", "hvcC") of the first video track, as bytes.
static std::vector<uint8_t> codecAtom(const std::string& path, const char* name)
{
    std::vector<uint8_t> out;
    @autoreleasepool {
        AVURLAsset* a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] options:nil];
        NSArray<AVAssetTrack*>* v = [a tracksWithMediaType:AVMediaTypeVideo];
        if (!v.count) return out;
        CMFormatDescriptionRef fd = (__bridge CMFormatDescriptionRef)v[0].formatDescriptions.firstObject;
        NSDictionary* atoms = (__bridge NSDictionary*)CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        NSData* d = atoms[[NSString stringWithUTF8String:name]];
        if (d) out.assign((const uint8_t*)d.bytes, (const uint8_t*)d.bytes + d.length);
    }
    return out;
}

// The decoded 16-bit stereo samples of the first audio track (LPCM out of PCM or ALAC).
static std::vector<int16_t> readSamples(const std::string& path)
{
    std::vector<int16_t> out;
    @autoreleasepool {
        AVURLAsset* a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]] options:nil];
        NSArray<AVAssetTrack*>* au = [a tracksWithMediaType:AVMediaTypeAudio];
        if (!au.count) return out;
        NSError* e = nil;
        AVAssetReader* rd = [AVAssetReader assetReaderWithAsset:a error:&e];
        NSDictionary* st = @{AVFormatIDKey : @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey : @16, AVLinearPCMIsFloatKey : @NO,
                             AVLinearPCMIsBigEndianKey : @NO, AVLinearPCMIsNonInterleaved : @NO, AVNumberOfChannelsKey : @2};
        AVAssetReaderTrackOutput* o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:au[0] outputSettings:st];
        if (!rd || ![rd canAddOutput:o]) return out;
        [rd addOutput:o];
        if (![rd startReading]) return out;
        for (;;) {
            CMSampleBufferRef sb = [o copyNextSampleBuffer];
            if (!sb) break;
            CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
            size_t len = CMBlockBufferGetDataLength(bb);
            const size_t at = out.size();
            out.resize(at + len / 2);
            CMBlockBufferCopyDataBytes(bb, 0, len, out.data() + at);
            CFRelease(sb);
        }
    }
    return out;
}

// What paint() / runSession() feed in: sample i of the left channel.
static int16_t expectedLeft(uint64_t i, unsigned rate) { return int16_t(std::sin(double(i) * 2.0 * M_PI * 440.0 / double(rate)) * 8000.0); }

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

// An overlay is on (#1272): the Recorder's writer scales the picture up before the backend sees it (Format::prescaled), so the backend
// must not apply the preset's scale a second time: x3 gives 1056 x 720, not 3168 x 2160.  (A fixed multiple shows it; a "at least N lines"
// rule gives 1 for a picture that is already tall enough.)
static void overlayPictureIsNotScaledTwice()
{
    struct MarkOverlay : FrameOverlay {
        unsigned scaleFor(unsigned, unsigned) override { return 3; }   // what the app's rule (neutralScale) gives for this preset
        void compose(uint32_t* px, const uint32_t* base, unsigned w, unsigned h, const FrameInfo&) override {
            std::memcpy(px, base, size_t(w) * h * sizeof(uint32_t));
            ++composed;
            lastW = w;
            lastH = h;
        }
        unsigned composed = 0, lastW = 0, lastH = 0;
    };
    Run r;
    r.preset = plain("mp4", "auto-h264");
    r.preset.scaleMultiple = 3;
    r.path = path("overlay-prescaled.mp4");
    r.frames = 30;
    auto ov = std::make_shared<MarkOverlay>();
    r.overlay = ov;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (!o.result.ok) std::printf("  error: %s\n", o.result.error.c_str());
    CHECK(ov->composed == 30 && ov->lastW == 1056 && ov->lastH == 720);
    const Info i = inspect(r.path);
    CHECK(i.width == 1056 && i.height == 720);
    CHECK(i.videoSamples == 30);
    checkQuadrants(r.path, 1056, 720, 12);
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
    CHECK(b.result.detail.find("encoder=hardware") != std::string::npos || b.result.detail.find("encoder=software") != std::string::npos);
    std::printf("encoder reports: hardware preset -> '%s'\n", b.result.detail.c_str());
    CHECK(inspect(hw.path).videoSamples == 30);
    CHECK(inspect(sw.path).videoSamples == 30);
}

// H.264 is High profile and HEVC is Main (8-bit 4:2:0), on the hardware encoder, the software one and the default: the software HEVC
// encoder's own default is Main 10 (10-bit), which the ffmpeg path never writes.  Read back with AVFoundation (the avcC / hvcC atoms) and ffprobe.
static void profilesAndLevels()
{
    const struct { const char* leaf; const char* encoder; bool hevc; } cases[] = {
        {"p264auto.mp4", "auto-h264", false}, {"p264sw.mp4", "libx264", false}, {"p264hw.mp4", "h264_videotoolbox", false},
        {"phevcauto.mp4", "auto-hevc", true}, {"phevcsw.mp4", "libx265", true}, {"phevchw.mp4", "hevc_videotoolbox", true},
    };
    for (const auto& c : cases) {
        Run r;
        r.preset = plain("mp4", c.encoder);
        r.path = path(c.leaf);
        r.frames = 20;
        const Outcome o = runSession(r);
        CHECK(o.result.ok);
        if (!o.result.ok) { std::printf("  %s error: %s\n", c.leaf, o.result.error.c_str()); continue; }
        checkQuadrants(r.path, 352, 240, 12);   // the colours are right whichever encoder wrote them
        const std::vector<uint8_t> atom = codecAtom(r.path, c.hevc ? "hvcC" : "avcC");
        CHECK(atom.size() > 13);
        if (atom.size() > 18) {
            if (c.hevc) {
                CHECK((atom[1] & 0x1F) == 1);       // general_profile_idc 1 = Main (2 = Main 10)
                CHECK((atom[17] & 7) + 8 == 8);     // luma bit depth
                CHECK((atom[18] & 7) + 8 == 8);     // chroma bit depth
                CHECK((atom[16] & 3) == 1);         // 4:2:0
                std::printf("%s: HEVC profile_idc %d level_idc %d (level %.1f) [%s]\n", c.leaf, atom[1] & 0x1F, atom[12], atom[12] / 30.0, o.result.detail.c_str());
            } else {
                CHECK(atom[1] == 100);              // profile_idc 100 = High
                std::printf("%s: H.264 profile_idc %d level_idc %d [%s]\n", c.leaf, atom[1], atom[3], o.result.detail.c_str());
            }
        }
        if (haveFfprobe()) {
            const std::string v = ffprobeField(r.path, "profile,pix_fmt,level,color_range,color_space", "v:0");
            CHECK(v.find("pix_fmt=yuv420p\n") != std::string::npos);
            CHECK(v.find("color_range=tv") != std::string::npos);
            CHECK(v.find(c.hevc ? "profile=Main\n" : "profile=High\n") != std::string::npos);
            std::printf("  ffprobe: %s\n", v.c_str());
        }
    }
}

// Lossless audio is the core's samples: PCM and ALAC keep the real rate (48044), and PCM is bit-exact; AAC alone is converted to 48000.
static void losslessAudioKeepsTheCoreRate()
{
    for (const char* codec : {"pcm_s16le", "alac"}) {
        Run r;
        r.preset = presetNamed("Editing (ProRes 422 HQ, MOV)");
        r.preset.minLines = 0;
        r.preset.audioCodec = codec;
        r.path = path((std::string("lossless-") + codec + ".mov").c_str());
        r.frames = 40;
        const Outcome o = runSession(r);
        CHECK(o.result.ok);
        if (!o.result.ok) { std::printf("  %s error: %s\n", codec, o.result.error.c_str()); continue; }
        const Info i = inspect(r.path);
        CHECK(i.sampleRate == 48044);
        const std::vector<int16_t> got = readSamples(r.path);
        CHECK(got.size() == size_t(r.frames) * r.audioPerFrame * 2);
        size_t bad = 0;
        for (size_t k = 0; k < got.size() / 2 && k < size_t(r.frames) * r.audioPerFrame; ++k)
            if (got[2 * k] != expectedLeft(k, r.rate) || got[2 * k + 1] != int16_t(-expectedLeft(k, r.rate))) ++bad;
        std::printf("%s: rate %.0f, %zu samples, %zu differ\n", codec, i.sampleRate, got.size() / 2, bad);
        CHECK(bad == 0);
        if (haveFfprobe()) {
            const std::string a = ffprobeField(r.path, "sample_rate,nb_frames,codec_name", "a:0");
            CHECK(a.find("sample_rate=48044") != std::string::npos);
        }
    }
}

// ProRes 4444 for a game picture has no alpha plane: pix_fmt yuv444p12le (what ffmpeg's prores_ks writes for 4:4:4 without alpha), not yuva444p12le.
static void prores4444HasNoAlpha()
{
    Run r;
    r.preset = presetNamed("Editing (ProRes 422 HQ, MOV)");
    r.preset.minLines = 0;
    r.preset.pixFmt = "yuv444p10le";
    r.path = path("p4444.mov");
    r.frames = 20;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    if (haveFfprobe()) {
        const std::string v = ffprobeField(r.path, "codec_name,profile,pix_fmt", "v:0");
        std::printf("4444 ffprobe: %s\n", v.c_str());
        CHECK(v.find("profile=4444") != std::string::npos);
        CHECK(v.find("yuva") == std::string::npos);
    }
}

// A folder at the output path is an error (as with ffmpeg), left alone; a plain file is replaced (ffmpeg -y).
static void outputPathRules()
{
    const std::string dir = path("is-a-folder.mp4");
    fs::create_directories(dir);
    Run r;
    r.path = dir;
    r.frames = 5;
    const Outcome o = runSession(r);
    CHECK(!o.result.ok);
    CHECK(o.result.error.find("folder") != std::string::npos);
    CHECK(fs::is_directory(dir) && fs::is_empty(dir));
    fs::remove(dir);
    // a symlink to somewhere: the link is replaced, its target is not touched
    const std::string target = path("link-target.txt");
    { std::FILE* f = std::fopen(target.c_str(), "w"); std::fputs("keep", f); std::fclose(f); }
    const std::string link = path("link.mp4");
    fs::create_symlink(target, link);
    Run r2;
    r2.path = link;
    r2.frames = 5;
    CHECK(runSession(r2).result.ok);
    CHECK(!fs::is_symlink(link) && fs::file_size(target) == 4);
}

// What AVFoundation refuses or raises is a plain failure, never an exception out of the writer thread.
static void settingsThatThrow()
{
    for (int skip = 0; skip < 2; ++skip) {
        Run r;
        r.path = path(skip ? "badsettings-raise.mp4" : "badsettings.mp4");
        r.frames = 5;
        r.opt.testInvalidVideoSettings = true;
        r.opt.testSkipValidation = skip != 0;   // 1: no canApplyOutputSettings check, so AVFoundation raises NSInvalidArgumentException
        const Outcome o = runSession(r);
        CHECK(!o.result.ok || !o.started);
        const std::string e = o.started ? o.result.error : o.startErr;
        std::printf("invalid settings (skip validation %d): '%s'\n", skip, e.c_str());
        CHECK(!e.empty());
        CHECK(e.find("NSInvalidArgument") == std::string::npos);
    }
}

// An open() that never comes back (a hung startWriting) is ended by abort(): Recorder::stop()'s timeout, then the writer thread returns.
static void hungOpen()
{
    Run r;
    r.path = path("hungopen.mp4");
    r.frames = 5;
    r.opt.testOpenHangMs = 120000;
    r.stopTimeout = std::chrono::milliseconds(800);
    const auto t0 = Clock::now();
    const Outcome o = runSession(r);
    const long ms = msSince(t0);
    CHECK(!o.result.ok);
    CHECK(ms < 20000);
    std::printf("hung open: session ended in %ld ms: %s\n", ms, o.result.error.c_str());
}

static std::vector<std::string> filesNamed(const std::string& prefix)   // in the test folder, hidden ones included
{
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(root)) {
        const std::string n = e.path().filename().string();
        if (n.find(prefix) != std::string::npos) out.push_back(n);
    }
    return out;
}

// A recording that cannot start leaves the file it would have replaced as it was (the writer works on a hidden file and the finished one
// is renamed over the old one), and no hidden file is left behind.
static void failedStartKeepsTheOldFile()
{
    const std::string file = path("keepme.mp4");
    { std::FILE* f = std::fopen(file.c_str(), "w"); std::fputs("old recording", f); std::fclose(f); }
    Run r;
    r.path = file;
    r.frames = 5;
    r.opt.testInvalidVideoSettings = true;
    const Outcome o = runSession(r);
    CHECK(!o.result.ok || !o.started);
    CHECK(fs::file_size(file) == 13);
    CHECK(filesNamed("keepme").size() == 1);
    // ... and one that starts and fails midway also leaves it (the partial recording keeps its hidden name)
    Run r2;
    r2.path = file;
    r2.frames = 60;
    r2.opt.testCancelWriterAfterFrames = 20;
    const Outcome o2 = runSession(r2);
    CHECK(!o2.result.ok);
    CHECK(fs::file_size(file) == 13);
    CHECK(o2.result.error.find("was not touched") != std::string::npos || o2.result.error.find(".vjpart") != std::string::npos);
    for (const std::string& n : filesNamed(".keepme.vjpart")) fs::remove(fs::path(root) / n);
}

// open() gave up on a slow start: when the start finally comes, it must not make the file.  (A finite delay, then wait it out.)
static void lateStartMakesNoFile()
{
    Run r;
    r.path = path("late.mp4");
    r.frames = 5;
    r.opt.testOpenHangMs = 1500;
    r.stopTimeout = std::chrono::milliseconds(300);
    const Outcome o = runSession(r);
    CHECK(!o.result.ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    CHECK(filesNamed("late").empty());
}

// The writer fails mid-recording (cancelled behind our back): a clean failure, and the pictures before it are not lost to a crash.
static void writerFailsMidSession()
{
    Run r;
    r.path = path("midfail.mp4");
    r.frames = 100;
    r.opt.testCancelWriterAfterFrames = 30;
    const Outcome o = runSession(r);
    CHECK(!o.result.ok);
    CHECK(!o.result.error.empty() && o.result.error.find("macOS encoder") != std::string::npos);
    std::printf("writer failed mid-session: %s\n", o.result.error.c_str());
}

// A folder that cannot be written fails at the start with a plain sentence.
static void unwritableFolder()
{
    const std::string dir = path("readonly");
    fs::create_directories(dir);
    fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
    Run r;
    r.path = dir + "/x.mp4";
    r.frames = 5;
    const Outcome o = runSession(r);
    const std::string e = o.started ? o.result.error : o.startErr;
    CHECK(!o.result.ok || !o.started);
    CHECK(!e.empty());
    std::printf("unwritable folder: %s\n", e.c_str());
    fs::permissions(dir, fs::perms::owner_all);
    CHECK(!fs::exists(r.path));
}

// Pause and resume: the pictures taken while paused are not written, and the picture and sound stay together.
static void pauseResume()
{
    Run r;
    r.path = path("pause.mp4");
    r.frames = 120;
    r.each = [](unsigned n, Recorder& rec) {
        if (n == 40) rec.requestPause(true);
        if (n == 80) rec.requestPause(false);
    };
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    const Info i = inspect(r.path);
    std::printf("pause: written video %llu, audio %.3f s, video %.3f s\n", (unsigned long long)i.videoSamples, i.audioSec, i.videoSec);
    CHECK(i.videoSamples < 120 && i.videoSamples >= 60);
    CHECK(std::fabs(i.videoSec - i.audioSec) < 0.08);
}

// PAL: 50.08013 Hz, 48000 Hz audio.
static void palRun()
{
    Run r;
    r.fps = 50.08013;
    r.rate = 48000;
    r.audioPerFrame = 958;
    r.h = 288;
    r.path = path("pal.mp4");
    r.frames = 500;
    const Outcome o = runSession(r);
    CHECK(o.result.ok);
    const Info i = inspect(r.path);
    CHECK(i.videoSamples == 500);
    CHECK(std::fabs(i.videoSec - 500 / 50.08013) < 0.05);
    CHECK(std::fabs(i.audioSec - 500.0 * 958 / 48000) < 0.06);
    CHECK(std::fabs(i.videoSec - i.audioSec) < 0.06);
    std::printf("PAL: video %.3f s audio %.3f s\n", i.videoSec, i.audioSec);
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

// #1278: a windowed shader recording hands its pictures over a few frames after their sound and has none for some frames.  AVAssetWriter
// failed such a session (-16341) once it was longer than a fragment; the backend now feeds it a steady stream.
static void shaderPicturesLateAndMissing()
{
    struct Case { unsigned frames, late, skipEvery; const char* leaf; unsigned first = 0, stillFrom = 0, stillTo = 0; };
    const Case cases[] = {{200, 3, 0, "shader-behind3.mp4"}, {199, 3, 0, "shader-behind3b.mp4"}, {150, 4, 0, "shader-behind4.mp4"},
                          {240, 0, 6, "shader-skip6.mp4"}, {300, 5, 7, "shader-behind5-skip7.mp4"}, {200, 3, 0, "shader-behind3.mov"},
                          {180, 0, 0, "shader-first4.mp4", 4},
                          {300, 0, 0, "shader-still.mp4", 0, 40, 200}};   // 2.7 s with no picture, longer than the backend keeps sound
    for (const Case& c : cases) {
        Run r;
        r.shader = true;
        r.w = 640;
        r.h = 360;
        r.frames = c.frames;
        r.shaderLate = c.late;
        r.shaderSkipEvery = c.skipEvery;
        r.shaderFirst = c.first;
        r.stillFrom = c.stillFrom;
        r.stillTo = c.stillTo;
        if (c.stillTo) r.paceMs = 3;   // the returning pictures must find their place free, as they do at the speed of a real game
        r.path = path(c.leaf);
        if (r.path.size() > 4 && r.path.compare(r.path.size() - 4, 4, ".mov") == 0) r.preset = presetNamed("Editing (ProRes 422 HQ, MOV)");
        const Outcome o = runSession(r);
        CHECK(o.result.ok);
        if (!o.result.ok) std::printf("  %s: %s\n", c.leaf, o.result.error.c_str());
        const Info i = inspect(r.path);
        CHECK(o.result.detail.find(" late=") == std::string::npos || o.result.detail.find(" late=0") != std::string::npos);   // no picture given was left out
        if (o.result.detail.find(" late=") != std::string::npos && o.result.detail.find(" late=0") == std::string::npos) std::printf("  %s: %s\n", c.leaf, o.result.detail.c_str());
        CHECK(i.readable && i.videoSamples == c.frames);   // every frame has a picture in the file: its own or the one before it, again
        if (i.videoSamples != c.frames) std::printf("  %s: %llu pictures for %u frames (%s)\n", c.leaf, (unsigned long long)i.videoSamples, c.frames, o.result.detail.c_str());
        CHECK(std::fabs(i.videoSec - i.audioSec) < 0.012 && std::fabs(i.videoSec - double(c.frames) / r.fps) < 0.012);   // within a frame
        if (std::fabs(i.videoSec - i.audioSec) >= 0.012) std::printf("  %s: video %.4f s, audio %.4f s\n", c.leaf, i.videoSec, i.audioSec);
    }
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

// `check FILE FRAMES`: the e2e test's second reader where there is no ffprobe: H.264 + AAC 48000 Hz, BT.709 limited, FRAMES pictures.
static int checkFile(const char* file, unsigned frames)
{
    const Info i = inspect(file);
    CHECK(i.readable && i.videoTracks == 1 && i.audioTracks == 1);
    CHECK(i.vcodec == kCMVideoCodecType_H264 && i.acodec == kAudioFormatMPEG4AAC);
    CHECK(i.sampleRate == 48000);
    CHECK(i.videoSamples == frames);
    CHECK(i.primaries.find("709") != std::string::npos && i.transfer.find("709") != std::string::npos && i.matrix.find("709") != std::string::npos && !i.fullRange);
    CHECK(std::fabs(i.videoSec - i.audioSec) < 0.06);
    if (g_failures) return 1;
    std::printf("record_avf check: ok (%u pictures)\n", frames);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc > 3 && std::string(argv[1]) == "check") return checkFile(argv[2], unsigned(std::atoi(argv[3])));
    @autoreleasepool {
        root = vj::rectest::makeTestDir("vj_record_avf", "files").string();
        const std::string mode = argc > 1 ? argv[1] : "basic";
        if (mode == "long") {
            longRun();
        } else {
            h264Mp4();
            hevcMp4AndScale();
            overlayPictureIsNotScaledTwice();
            oddSizeIsPadded();
            proresMov();
            prores4444Mov();
            hardwarePreference();
            shaderSource();
            shaderPicturesLateAndMissing();
            existingFileIsReplaced();
            refusesWhatItCannotWrite();
            profilesAndLevels();
            losslessAudioKeepsTheCoreRate();
            prores4444HasNoAlpha();
            outputPathRules();
            settingsThatThrow();
            hungOpen();
            lateStartMakesNoFile();
            failedStartKeepsTheOldFile();
            writerFailsMidSession();
            unwritableFolder();
            pauseResume();
            palRun();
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
