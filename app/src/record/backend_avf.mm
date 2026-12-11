// The macOS recording backend (#1271); see backend_avf.h.  Every call comes from the Recorder's writer thread, except abort().
//
// How it maps the RecordBackend contract onto AVAssetWriter:
//   open()     builds the writer, a video input (H.264 / HEVC / ProRes through a pixel-buffer adaptor) and an audio input (AAC / ALAC /
//              16-bit PCM), starts it and starts the session at time 0.  Everything about the preset comes from describePreset() and
//              neutralSize() (preset_neutral.h), the same numbers the ffmpeg arguments are made from.
//   writeVideo the XRGB picture is scaled up in whole steps, nearest neighbour, into a BGRA pixel buffer (odd sides padded black to even,
//              as ffmpeg's pad filter does) and appended with the Recorder's emulated-time stamp.  BT.709 primaries, transfer and
//              matrix go on the buffer and in the stream, so the RGB to YCbCr conversion is BT.709 limited range, as the ffmpeg path's.
//   writeAudio the 16-bit stereo samples are appended at the core's own rate (48044 Hz NTSC), stamped by their sample count / that rate;
//              AVAssetWriter's encoder converts the rate to 48000 Hz (AAC has no 48044), keeping the stamps: a sample's time in the file is
//              its time in the emulation, as it is in the ffmpeg path (which resamples the same way).
//   back-pressure  both inputs are real-time inputs (expectsMediaDataInRealTime = YES): in the other mode AVAssetWriter holds the video back
//              until the audio is far enough ahead and the Recorder, which writes the audio of a frame before the frame, would wait for
//              a sample it can only supply after it.  A write waits for its own input's readyForMoreMediaData, polled every
//              millisecond, for at most AvfOptions::stallTimeoutMs; after that the encoder "stopped responding" and the write fails.
//   abort()    sets a flag and nothing else: no AVFoundation call is made from the aborting thread.  The wait in a write sees the flag
//              within a millisecond; close(), on the writer thread, then finishes the file if the encoder still answers (a short wait) and
//              otherwise leaves it, which is what the ffmpeg backend does with its partial output.  A file is never cancelled (the writer
//              deletes a cancelled file), and a writer that did not finish is kept alive for the rest of the process: its completion
//              handler may still run, and tearing a writer down under it is not safe.
#include "record/backend_avf.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <map>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "record/backend_select.h"
#include "record/path_utf8.h"
#include "record/preset_neutral.h"
#include "record/record_presets.h"

namespace vj::rec {
namespace {

constexpr int kStalledPollMs = 1;
constexpr int kAbortFinishGraceMs = 3000;   // close() after an abort: how long a finishWriting is given when the encoder still answers
constexpr double kFragmentSeconds = 1.0;
constexpr double kHoldSeconds = 1.0;       // sound kept back this long with no picture: the picture stands still (appendHeld)
constexpr int kOutputAudioRate = 48000;

struct FinishState {   // shared with finishWritingWithCompletionHandler's block: it may outlive the backend
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
};

NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

std::string stdString(NSString* s) { return s ? std::string([s UTF8String]) : std::string(); }

// The error AVFoundation gives, as one line.
std::string describeError(NSError* e)
{
    if (!e) return "unknown error";
    std::string d = stdString(e.localizedDescription);
    const std::string r = stdString(e.localizedFailureReason);
    if (!r.empty() && d.find(r) == std::string::npos) {
        while (!d.empty() && (d.back() == '.' || d.back() == ' ')) d.pop_back();
        d += ". " + r;   // "Cannot Save. Not enough disk space."
    }
    return d;
}

// Writers that never finished: kept alive on purpose (see the header comment).
void keepForever(AVAssetWriter* w, AVAssetWriterInput* v, AVAssetWriterInput* a)
{
    static std::mutex mu;
    static NSMutableArray* graveyard = [[NSMutableArray alloc] init];
    std::lock_guard<std::mutex> lk(mu);
    if (w) [graveyard addObject:w];
    if (v) [graveyard addObject:v];
    if (a) [graveyard addObject:a];
}

// What VideoToolbox would use for this codec under the same preference: "hardware", "software" or "unknown".  AVAssetWriter does not say
// which encoder it picked, so this asks a throw-away compression session (small and fixed in size, made once per codec and preference per
// process) for the same encoder specification.  It is a diagnostic for the "encoder=" line of the result, nothing more.
const char* probeEncoder(CMVideoCodecType codec, HwPref pref)
{
    static std::mutex mu;
    static std::map<std::pair<unsigned, int>, const char*> cache;
    const std::pair<unsigned, int> key{unsigned(codec), int(pref)};
    {
        std::lock_guard<std::mutex> lk(mu);
        const auto it = cache.find(key);
        if (it != cache.end()) return it->second;
    }
    NSDictionary* spec = nil;
    if (pref == HwPref::Hardware) spec = @{(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES};
    else if (pref == HwPref::Software) spec = @{(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @NO};
    const char* what = "unknown";
    VTCompressionSessionRef s = nullptr;
    if (VTCompressionSessionCreate(kCFAllocatorDefault, 640, 360, codec, (__bridge CFDictionaryRef)spec, nullptr, kCFAllocatorDefault, nullptr,
                                   nullptr, &s) == noErr &&
        s) {
        // The software encoders do not have the property at all (measured on macOS 27: the copy fails for the H.264 software encoder), so a
        // session that exists and does not claim hardware is the software one.
        what = "software";
        CFTypeRef v = nullptr;
        if (VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, kCFAllocatorDefault, &v) == noErr && v) {
            what = CFBooleanGetValue((CFBooleanRef)v) ? "hardware" : "software";
            CFRelease(v);
        }
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }
    std::lock_guard<std::mutex> lk(mu);
    cache[key] = what;
    return what;
}

// State shared with the block that starts the writer: it may outlive open() when the start never answers.
struct OpenState {
    std::mutex m;
    std::condition_variable cv;
    bool done = false, started = false;
    bool abandoned = false;   // open() gave up waiting: the helper must not start the writer (or must cancel it if it already did)
    std::string error;
    const char* encoder = "unknown";
};

class AvfBackend : public RecordBackend {
public:
    explicit AvfBackend(const AvfOptions& o) : opt_(o) {}

    ~AvfBackend() override
    {
        if (afd_) CFRelease(afd_);
        if (lastPb_) CVPixelBufferRelease(lastPb_);
    }

    const char* id() const override { return "os"; }

    // AVFoundation raises Objective-C exceptions for settings it does not like; on the Recorder's std::thread that would be std::terminate.
    // Every entry point below is a guard around its Impl: an exception becomes the backend's plain failure.
    bool open(const Format& f, const Preset& p, const std::string& path, std::string& err) override
    {
        @try {
            return openImpl(f, p, path, err);
        } @catch (NSException* ex) {
            return fail(err, "The macOS encoder refused the recording settings: " + stdString(ex.reason));
        }
    }

    bool writeVideo(const VideoPacket& v) override
    {
        @try {
            return writeVideoImpl(v);
        } @catch (NSException* ex) {
            return failWith("The macOS encoder raised an error: " + stdString(ex.reason));
        }
    }

    bool writeAudio(const AudioPacket& a) override
    {
        @try {
            return writeAudioImpl(a);
        } @catch (NSException* ex) {
            return failWith("The macOS encoder raised an error: " + stdString(ex.reason));
        }
    }

    CloseResult close() override
    {
        @try {
            return closeImpl();
        } @catch (NSException* ex) {
            CloseResult r;
            r.ok = false;
            r.error = "The macOS encoder raised an error while finishing: " + stdString(ex.reason) + partialNote();
            return r;
        }
    }

    bool openImpl(const Format& f, const Preset& p, const std::string& path, std::string& err)
    {
        path_ = path;
        if (aborted_.load()) return fail(err, "Recording was stopped before it started");
        @autoreleasepool {
            const std::vector<std::string> bad = osPresetErrors(p, avfCaps());
            if (!bad.empty()) return fail(err, "Cannot record with the preset \"" + p.name + "\": " + bad.front());
            const NeutralPreset n = describePreset(p);
            fmt_ = f;
            if (!(fmt_.fps > 0)) fmt_.fps = 60.0;
            if (f.prescaled) {   // an overlay is on (#1272): the Recorder's writer made the picture output size already
                scale_ = 1;
                outW_ = f.width + (f.width & 1u);
                outH_ = f.height + (f.height & 1u);
            } else {
                scale_ = neutralScale(n, f.height);
                neutralSize(n, f.width, f.height, outW_, outH_);
            }
            frameNs_ = std::llround(1e9 / fmt_.fps);

            // ffmpeg is run with -y: a plain file in the way is replaced, and so it is here, but only once the new recording is finished:
            // the writer works on a hidden file of its own beside it (a name no other attempt uses) and the finished file is renamed over
            // the old one.  A failed start, a refused setting or a recording that does not finish leaves the old file as it was.  A folder in
            // the way is not ours to remove, as it is not ffmpeg's: that is an error.  A symbolic link is replaced, not followed.
            {
                std::error_code ec;
                const auto st = std::filesystem::symlink_status(pathFromUtf8(path), ec);
                if (!ec && std::filesystem::exists(st)) {
                    if (std::filesystem::is_directory(st)) return fail(err, "Cannot record to " + path + ": it is a folder, not a file");
                    if (!std::filesystem::is_regular_file(st) && !std::filesystem::is_symlink(st))
                        return fail(err, "Cannot record to " + path + ": it is not a regular file");
                }
                static std::atomic<unsigned> attempt{0};
                const std::filesystem::path final = pathFromUtf8(path);
                const std::string leaf = final.filename().string();
                const std::string ext = final.extension().string();
                workPath_ = pathToUtf8(final.parent_path() / ("." + leaf.substr(0, leaf.size() - ext.size()) + ".vjpart" + std::to_string(::getpid()) + "-" +
                                                              std::to_string(attempt.fetch_add(1)) + ext));
            }

            NSError* e = nil;
            NSURL* url = [NSURL fileURLWithPath:ns(workPath_)];
            writer_ = [AVAssetWriter assetWriterWithURL:url fileType:(n.container == "mov" ? AVFileTypeQuickTimeMovie : AVFileTypeMPEG4) error:&e];
            if (!writer_) return fail(err, "The macOS encoder could not create " + path + ": " + describeError(e));

            // ---- video ----
            CMVideoCodecType vtCodec = kCMVideoCodecType_H264;
            NSString* codec = AVVideoCodecTypeH264;
            if (n.codec == CodecFamily::HEVC) {
                codec = AVVideoCodecTypeHEVC;
                vtCodec = kCMVideoCodecType_HEVC;
            } else if (n.codec == CodecFamily::ProRes) {
                codec = n.lossless4444 ? AVVideoCodecTypeAppleProRes4444 : AVVideoCodecTypeAppleProRes422HQ;
                vtCodec = n.lossless4444 ? kCMVideoCodecType_AppleProRes4444 : kCMVideoCodecType_AppleProRes422HQ;
            }
            NSMutableDictionary* vs = [NSMutableDictionary dictionary];
            vs[AVVideoCodecKey] = codec;
            vs[AVVideoWidthKey] = @(outW_);
            vs[AVVideoHeightKey] = @(outH_);
            vs[AVVideoColorPropertiesKey] = @{
                AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
            };
            NSMutableDictionary* comp = [NSMutableDictionary dictionary];
            unsigned parNum = 1, parDen = 1;
            neutralPixelAspect(f.displayAspect, outW_, outH_, 1000, parNum, parDen);
            comp[AVVideoPixelAspectRatioKey] = @{
                AVVideoPixelAspectRatioHorizontalSpacingKey : @(parNum),
                AVVideoPixelAspectRatioVerticalSpacingKey : @(parDen),
            };
            if (n.codec == CodecFamily::H264) comp[AVVideoProfileLevelKey] = AVVideoProfileLevelH264HighAutoLevel;   // the ffmpeg path's libx264 default
            if (n.codec == CodecFamily::HEVC) comp[@"ComponentRange"] = @"VideoRange";   // limited range, as the ffmpeg path writes: the software HEVC encoder otherwise tags and encodes full range (an undocumented VideoToolbox key, measured; ignored by encoders without it)
            if (n.codec == CodecFamily::HEVC) comp[AVVideoProfileLevelKey] = (__bridge NSString*)kVTProfileLevel_HEVC_Main_AutoLevel;   // 8-bit Main: the software encoder's own default is Main 10
            if (n.codec == CodecFamily::ProRes && n.lossless4444) comp[(__bridge NSString*)kVTCompressionPropertyKey_PreserveAlphaChannel] = @NO;   // the game picture has no alpha
            if (n.codec == CodecFamily::H264 || n.codec == CodecFamily::HEVC) {
                const long long kbps = n.bitrateKbps > 0 ? n.bitrateKbps : neutralBitrateKbps(n, f.width, f.height, fmt_.fps);
                comp[AVVideoAverageBitRateKey] = @(kbps * 1000);
                comp[AVVideoExpectedSourceFrameRateKey] = @(std::lround(n.fps > 0 ? n.fps : fmt_.fps));
                comp[AVVideoMaxKeyFrameIntervalDurationKey] = @(2.0);
            }
            vs[AVVideoCompressionPropertiesKey] = comp;
            // A preference, never a requirement: a machine without the hardware encoder (a virtual machine) falls back to software.
            if (n.hw != HwPref::Auto) {
                vs[AVVideoEncoderSpecificationKey] =
                    @{(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @(n.hw == HwPref::Hardware)};
            }
            if (opt_.testInvalidVideoSettings) vs[AVVideoWidthKey] = @(-16);
            if (!opt_.testSkipValidation && ![writer_ canApplyOutputSettings:vs forMediaType:AVMediaTypeVideo])
                return fail(err, "The macOS encoder cannot write " + std::string(codecName(n.codec)) + " video with these settings (" + std::to_string(outW_) + "x" + std::to_string(outH_) + ")");
            video_ = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:vs];
            video_.expectsMediaDataInRealTime = YES;
            video_.mediaTimeScale = 60000;   // the writer's own default (600) rounds 60.05 fps stamps onto the same tick twice
            NSDictionary* pba = @{
                (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                (__bridge NSString*)kCVPixelBufferWidthKey : @(outW_),
                (__bridge NSString*)kCVPixelBufferHeightKey : @(outH_),
                (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
            };
            adaptor_ = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:video_ sourcePixelBufferAttributes:pba];
            if (![writer_ canAddInput:video_])
                return fail(err, "The macOS encoder cannot write " + std::string(codecName(n.codec)) + " at " + std::to_string(outW_) + "x" + std::to_string(outH_));
            [writer_ addInput:video_];

            // ---- audio ----
            AudioStreamBasicDescription asbd = {};
            asbd.mSampleRate = double(fmt_.sampleRate ? fmt_.sampleRate : kOutputAudioRate);
            asbd.mFormatID = kAudioFormatLinearPCM;
            asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
            asbd.mBytesPerPacket = 4;
            asbd.mFramesPerPacket = 1;
            asbd.mBytesPerFrame = 4;
            asbd.mChannelsPerFrame = 2;
            asbd.mBitsPerChannel = 16;
            if (CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, nullptr, 0, nullptr, nullptr, &afd_) != noErr)
                return fail(err, "The macOS encoder could not describe the audio");
            rate_ = int32_t(asbd.mSampleRate);
            AudioChannelLayout layout = {};
            layout.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
            NSData* layoutData = [NSData dataWithBytes:&layout length:sizeof layout];
            NSMutableDictionary* as = [NSMutableDictionary dictionary];
            // Lossless audio is the core's own samples at the core's own rate (as the ffmpeg path writes it); only AAC has no 48044 Hz and is
            // converted to 48000, the sample times kept.
            as[AVSampleRateKey] = @(n.audio == AudioFamily::AAC ? kOutputAudioRate : rate_);
            as[AVNumberOfChannelsKey] = @2;
            as[AVChannelLayoutKey] = layoutData;
            if (n.audio == AudioFamily::PCM) {
                as[AVFormatIDKey] = @(kAudioFormatLinearPCM);
                as[AVLinearPCMBitDepthKey] = @16;
                as[AVLinearPCMIsFloatKey] = @NO;
                as[AVLinearPCMIsBigEndianKey] = @NO;
                as[AVLinearPCMIsNonInterleaved] = @NO;
            } else if (n.audio == AudioFamily::ALAC) {
                as[AVFormatIDKey] = @(kAudioFormatAppleLossless);
                as[AVEncoderBitDepthHintKey] = @16;
            } else {
                as[AVFormatIDKey] = @(kAudioFormatMPEG4AAC);
                const int kbps = n.audioKbps > 0 ? std::clamp(n.audioKbps, 64, 320) : 192;
                as[AVEncoderBitRateKey] = @(kbps * 1000);
            }
            if (!opt_.testSkipValidation && ![writer_ canApplyOutputSettings:as forMediaType:AVMediaTypeAudio])
                return fail(err, "The macOS encoder cannot write " + std::string(audioName(n.audio)) + " audio at " + std::to_string(rate_) + " Hz");
            audio_ = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:as sourceFormatHint:afd_];
            audio_.expectsMediaDataInRealTime = YES;
            if (![writer_ canAddInput:audio_]) return fail(err, "The macOS encoder cannot write " + std::string(audioName(n.audio)) + " audio");
            [writer_ addInput:audio_];

            writer_.movieFragmentInterval = CMTimeMakeWithSeconds(kFragmentSeconds, 1000);   // a crash leaves a file that plays up to the last fragment
            if (aborted_.load()) return fail(err, "Recording was stopped before it started");

            // startWriting (and the encoder probe) run on a helper thread that open() waits for in 1 ms steps: a start that never answers
            // cannot hold the Recorder's writer thread past abort() (which Recorder::stop() calls after its timeout) or openTimeoutMs.
            auto st = std::make_shared<OpenState>();
            AVAssetWriter* w = writer_;
            const int hang = opt_.testOpenHangMs;
            const CMVideoCodecType c = vtCodec;
            const HwPref hw = n.hw;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                @autoreleasepool {
                    std::string error;
                    const char* enc = "unknown";
                    BOOL ok = NO;
                    @try {
                        enc = probeEncoder(c, hw);
                        if (hang > 0) std::this_thread::sleep_for(std::chrono::milliseconds(hang));
                        {
                            std::lock_guard<std::mutex> lk(st->m);
                            if (st->abandoned) return;   // open() has given up: no file is made
                        }
                        ok = [w startWriting];
                        if (!ok) error = describeError(w.error);
                    } @catch (NSException* ex) {
                        error = stdString(ex.reason);
                    }
                    bool late = false;
                    {
                        std::lock_guard<std::mutex> lk(st->m);
                        late = st->abandoned;
                    }
                    if (late && ok) {   // started after open() gave up: nobody will finish it, and its file is a hidden one of this attempt's: cancel deletes it
                        @try { [w cancelWriting]; } @catch (NSException*) {}
                        return;
                    }
                    std::lock_guard<std::mutex> lk(st->m);
                    st->encoder = enc;
                    st->started = ok;
                    st->error = error;
                    st->done = true;
                    st->cv.notify_all();
                }
            });
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt_.openTimeoutMs);
                std::unique_lock<std::mutex> lk(st->m);
                while (!st->done) {
                    if (aborted_.load() || std::chrono::steady_clock::now() >= deadline) {
                        const bool wasAborted = aborted_.load();
                        st->abandoned = true;
                        lk.unlock();
                        keepForever(writer_, video_, audio_);   // the helper may still be inside startWriting: nothing may free the writer under it
                        return fail(err, wasAborted ? "Recording was stopped before it started" : "The macOS encoder did not start");
                    }
                    st->cv.wait_for(lk, std::chrono::milliseconds(1));
                }
                if (!st->started) {
                    std::error_code ec;
                    std::filesystem::remove(pathFromUtf8(workPath_), ec);   // (our own hidden file, if the writer made one)
                    return fail(err, "The macOS encoder could not start: " + (st->error.empty() ? std::string("unknown error") : st->error));
                }
                encoder_ = st->encoder;
            }
            [writer_ startSessionAtSourceTime:kCMTimeZero];
            started_ = true;
            rowBuf_.assign(size_t(outW_), 0u);
        }
        return true;
    }

    bool writeVideoImpl(const VideoPacket& v)
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        @autoreleasepool {
            if (opt_.testCancelWriterAfterFrames >= 0 && video_n_ == uint64_t(opt_.testCancelWriterAfterFrames) && writer_.status == AVAssetWriterStatusWriting)
                [writer_ cancelWriting];
            // A picture no later than one already in the file (a repeat put in by holdAudio(), or the same frame twice) is not written:
            // the writer fails the whole recording on a time that does not rise.
            if (lastPb_ && v.ptsNs < lastVideoNs_ + frameNs_ / 2) {
                ++late_;
                return true;
            }
            if (!repeatTo(v.ptsNs)) return false;
            if (!waitReady(video_, opt_.testStallAfterFrames >= 0 && video_n_ >= uint64_t(opt_.testStallAfterFrames))) return false;
            CVPixelBufferRef pb = nullptr;
            CVPixelBufferPoolRef pool = adaptor_.pixelBufferPool;
            CVReturn rc = pool ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb) : kCVReturnError;
            if (rc != kCVReturnSuccess || !pb) {
                rc = CVPixelBufferCreate(kCFAllocatorDefault, outW_, outH_, kCVPixelFormatType_32BGRA, nullptr, &pb);
                if (rc != kCVReturnSuccess || !pb) return failWith("The macOS encoder could not get memory for a picture");
            }
            CVPixelBufferLockBaseAddress(pb, 0);
            fillPicture(pb, v.pixels);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
            // The first picture goes in at time 0, where the sound starts, and is repeated up to its own time: a shader recording's first
            // picture is for its second or third frame, and the file's video would otherwise start after its sound.
            const bool first = !lastPb_;
            const int64_t pts = first ? 0 : v.ptsNs;
            const BOOL ok = [adaptor_ appendPixelBuffer:pb withPresentationTime:CMTimeMake(pts, 1000000000)];
            if (lastPb_) CVPixelBufferRelease(lastPb_);
            lastPb_ = pb;   // kept (and so out of the pool) for repeatTo()
            if (!ok) return failWith(writerWhy());
            ++video_n_;
            lastVideoNs_ = pts;
            if (first && !releaseAudio(false)) return false;
            if (first && !repeatTo(v.ptsNs + frameNs_)) return false;
            return appendHeld(false);
        }
    }

    bool writeAudioImpl(const AudioPacket& a)
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        if (a.frames == 0) return true;
        try {
            // The Recorder's packets follow one another.  A packet stamped later than that leaves a gap, which is kept as silence, so the
            // sound after it stays at its own time (the samples kept here are stamped by their count).
            const int64_t next = int64_t(audioFrames_ + held_.size() / 2);
            if (a.ptsSamples > next) held_.insert(held_.end(), size_t(a.ptsSamples - next) * 2, int16_t(0));
            held_.insert(held_.end(), a.stereo, a.stereo + a.frames * 2);
        } catch (const std::bad_alloc&) {
            return failWith("The macOS encoder could not get memory for audio");
        }
        return appendHeld(false);
    }

    // A steady stream for the writer (#1278).  The file is written in fragments, and AVAssetWriter fails the recording (-16341, at a
    // fragment or at the end) when a shader recording's pictures reach it as they are made: from the window, a few frames after their
    // sound, with no picture at all for some frames.  A game recording never fails so: every frame has a picture, written right after
    // its sound.  So this backend gives the writer that shape whatever it gets:
    //   - sound is kept here until the picture of its time is in: only samples before the next picture's earliest time (the last
    //     picture's + a frame) go to the writer;
    //   - a frame without a picture gets the last picture again (repeatTo), so pictures are always one frame apart;
    //   - sound kept longer than kHoldSeconds means the picture stands still: the last picture is repeated up to half that behind the
    //     kept sound, and a picture that turns up later still, for a time already written, is not written (writeVideoImpl counts it).
    // Before the first picture there is nothing to repeat and the sound waits (a recording starts with its first picture); close()
    // writes whatever sound is left.  The result's detail says "repeated=N late=N" when either happened.
    bool appendHeld(bool all)
    {
        if (!all && lastPb_ && held_.size() / 2 > uint64_t(double(rate_) * kHoldSeconds)) {
            const int64_t heldEndNs = std::llround(double(audioFrames_ + held_.size() / 2) * 1e9 / double(rate_));
            // Only up to half the limit behind the kept sound: the picture of a frame comes after its sound (right after it from the
            // Recorder for a game, some frames later from the window for a shader), and a repeat in its place would make it late.
            if (!repeatTo(heldEndNs - int64_t(kHoldSeconds * 0.5e9))) return false;
        }
        return releaseAudio(all);
    }

    // The last picture again, a frame apart, until the next one would be at `ns` (within half a frame).
    bool repeatTo(int64_t ns)
    {
        while (lastPb_ && ns - lastVideoNs_ > frameNs_ + frameNs_ / 2) {
            @autoreleasepool {
                // A repeat waits for the encoder as a picture does.  Leaving it out when the encoder is busy was tried (so that a
                // recording which sheds pictures under load is not handed them back as work): the gaps bring -16341 back.
                if (!waitReady(video_, false)) return false;
                const int64_t pts = lastVideoNs_ + frameNs_;
                if (![adaptor_ appendPixelBuffer:lastPb_ withPresentationTime:CMTimeMake(pts, 1000000000)]) return failWith(writerWhy());
                lastVideoNs_ = pts;
                ++repeated_;
            }
            if (!releaseAudio(false)) return false;
        }
        return true;
    }

    bool releaseAudio(bool all)
    {
        const uint64_t heldFrames = held_.size() / 2;
        if (heldFrames == 0) return true;
        uint64_t n = heldFrames;
        if (!all) {
            if (!lastPb_) return true;
            const int64_t limit = std::llround(double(lastVideoNs_ + frameNs_) * double(rate_) / 1e9);   // in samples
            const int64_t sliver = int64_t(rate_) / 200;   // a frame is not a whole number of samples: no packets of one or two
            if (limit <= int64_t(audioFrames_) + sliver) return true;
            n = std::min<uint64_t>(heldFrames, uint64_t(limit) - audioFrames_);
            if (heldFrames - n < uint64_t(sliver)) n = heldFrames;
        }
        if (!appendAudio(held_.data(), size_t(n))) return false;
        held_.erase(held_.begin(), held_.begin() + std::ptrdiff_t(n * 2));
        return true;
    }

    bool appendAudio(const int16_t* stereo, size_t frames)
    {
        struct { const int16_t* stereo; size_t frames; int64_t ptsSamples; } a{stereo, frames, int64_t(audioFrames_)};
        @autoreleasepool {
            if (!waitReady(audio_, false)) return false;
            const size_t bytes = a.frames * 4;
            CMBlockBufferRef bb = nullptr;
            if (CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes, kCFAllocatorDefault, nullptr, 0, bytes, kCMBlockBufferAssureMemoryNowFlag, &bb) != noErr || !bb)
                return failWith("The macOS encoder could not get memory for audio");
            CMSampleBufferRef sb = nullptr;
            OSStatus st = CMBlockBufferReplaceDataBytes(a.stereo, bb, 0, bytes);   // the samples are only valid during this call
            if (st == noErr)
                st = CMAudioSampleBufferCreateReadyWithPacketDescriptions(kCFAllocatorDefault, bb, afd_, (CMItemCount)a.frames, CMTimeMake(a.ptsSamples, rate_), nullptr, &sb);
            CFRelease(bb);
            if (st != noErr || !sb) return failWith("The macOS encoder could not make an audio buffer");
            const BOOL ok = [audio_ appendSampleBuffer:sb];
            CFRelease(sb);
            if (!ok) return failWith(writerWhy());
            audioFrames_ += a.frames;
        }
        return true;
    }

    CloseResult closeImpl()
    {
        CloseResult r;
        if (!started_) {
            r.ok = false;
            r.error = openError_.empty() ? "The macOS encoder was never started" : openError_;
            return r;
        }
        @autoreleasepool {
            bool finished = false;   // finishWriting ran and answered
            if (writer_.status == AVAssetWriterStatusWriting && !failed_ && !aborted_.load()) {
                // The sound still kept: its pictures first (the last one again), so the two streams end together.
                const int64_t heldEndNs = std::llround(double(audioFrames_ + held_.size() / 2) * 1e9 / double(rate_));
                if (repeatTo(heldEndNs + frameNs_ / 2)) appendHeld(true);
            }
            if (lastPb_) {
                CVPixelBufferRelease(lastPb_);
                lastPb_ = nullptr;
            }
            if (writer_.status == AVAssetWriterStatusWriting) {
                const int64_t videoEnd = video_n_ ? lastVideoNs_ + frameNs_ : 0;
                const int64_t audioEnd = audioFrames_ ? int64_t(std::llround(double(audioFrames_) * 1e9 / double(rate_))) : 0;
                const int64_t endNs = std::max(videoEnd, audioEnd);
                if (endNs > 0) [writer_ endSessionAtSourceTime:CMTimeMake(endNs, 1000000000)];
                [video_ markAsFinished];
                [audio_ markAsFinished];
                auto st = std::make_shared<FinishState>();
                [writer_ finishWritingWithCompletionHandler:^{
                    std::lock_guard<std::mutex> lk(st->m);
                    st->done = true;
                    st->cv.notify_all();
                }];
                auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt_.finishTimeoutMs);
                bool graced = false;
                std::unique_lock<std::mutex> lk(st->m);
                while (!st->done) {
                    if (aborted_.load() && !graced) {   // abort() came: a healthy encoder still gets a moment, a stuck one does not hold the stop
                        deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(kAbortFinishGraceMs));
                        graced = true;
                    }
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    st->cv.wait_for(lk, std::chrono::milliseconds(20));
                }
                finished = st->done;
            }
            const AVAssetWriterStatus status = writer_.status;
            if (!finished && status == AVAssetWriterStatusWriting) keepForever(writer_, video_, audio_);   // never finished: see the header comment

            if (aborted_.load()) {
                r.ok = false;
                r.error = "Recording was stopped because the encoder stopped responding" + partialNote();
                return r;
            }
            if (stalled_) {
                r.ok = false;
                r.error = "The macOS encoder stopped responding" + partialNote();
                return r;
            }
            if (failed_ || status == AVAssetWriterStatusFailed || status == AVAssetWriterStatusCancelled) {
                r.ok = false;
                r.error = "The macOS encoder failed: " + (failMsg_.empty() ? describeError(writer_.error) : failMsg_) + partialNote();
                return r;
            }
            if (!finished || status != AVAssetWriterStatusCompleted) {
                r.ok = false;
                r.error = "The macOS encoder did not finish; the file may be incomplete" + partialNote();
                return r;
            }
        }
        {   // finished: the new recording takes the old one's place in one step
            std::error_code ec;
            std::filesystem::rename(pathFromUtf8(workPath_), pathFromUtf8(path_), ec);
            if (ec) {
                r.ok = false;
                r.error = "The recording is finished but could not be put at " + path_ + ": " + ec.message() + "; it is at " + workPath_;
                return r;
            }
        }
        r.detail = "video=" + std::to_string(video_n_) + " audio=" + std::to_string(audioFrames_) + " encoder=" + encoder_;
        if (repeated_ || late_) r.detail += " repeated=" + std::to_string(repeated_) + " late=" + std::to_string(late_);
        return r;
    }

    void abort() override
    {
        aborted_.store(true);
        std::lock_guard<std::mutex> lk(waitMu_);   // the lock orders the flag before a wait that has just checked it
        waitCv_.notify_all();
    }

private:
    bool fail(std::string& err, const std::string& text)
    {
        err = text;
        openError_ = text;
        return false;
    }

    bool failWith(const std::string& why)
    {
        failed_ = true;
        failMsg_ = why;
        return false;
    }

    // Why the writer stopped taking samples, when it says.
    std::string writerWhy() const
    {
        if (writer_.error) return describeError(writer_.error);
        if (writer_.status == AVAssetWriterStatusCancelled) return "the file writer was cancelled";
        return "the file writer stopped taking data";
    }

    // After a recording that did not finish: whatever the writer made is the recording's partial output.  It takes the final name when nothing
    // else has it (as ffmpeg's does); when an older file is there, that file stays and the partial one keeps its hidden name.
    std::string partialNote()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!workPath_.empty() && fs::exists(pathFromUtf8(workPath_), ec)) {
            if (!fs::exists(fs::symlink_status(pathFromUtf8(path_), ec))) {
                fs::rename(pathFromUtf8(workPath_), pathFromUtf8(path_), ec);
                if (!ec) return "; any partial output was left at " + path_;
            }
            return "; any partial output was left at " + workPath_;
        }
        return fs::exists(pathFromUtf8(path_), ec) ? "; an earlier file at " + path_ + " was not touched" : std::string();
    }

    // Waits for `in` to take another sample: at most the stall timeout.  False: aborted, the writer failed, or the encoder stalled.
    bool waitReady(AVAssetWriterInput* in, bool neverReady)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt_.stallTimeoutMs);
        for (;;) {
            if (aborted_.load()) return false;
            if (!neverReady && in.readyForMoreMediaData) return true;
            if (writer_.status == AVAssetWriterStatusFailed || writer_.status == AVAssetWriterStatusCancelled) return failWith(writerWhy());
            if (std::chrono::steady_clock::now() >= deadline) {
                stalled_ = true;
                failed_ = true;
                return false;
            }
            std::unique_lock<std::mutex> lk(waitMu_);
            if (aborted_.load()) return false;
            waitCv_.wait_for(lk, std::chrono::milliseconds(kStalledPollMs));
        }
    }

    // The game's XRGB picture, scaled up by scale_ in whole steps with no smoothing, into the (padded) BGRA buffer.
    void fillPicture(CVPixelBufferRef pb, const uint32_t* px)
    {
        uint8_t* base = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(pb));
        const size_t pitch = CVPixelBufferGetBytesPerRow(pb);
        const unsigned s = scale_, w = fmt_.width, h = fmt_.height;
        const uint32_t black = 0xFF000000u;
        unsigned y = 0;
        for (unsigned sy = 0; sy < h; ++sy) {
            uint32_t* row = rowBuf_.data();
            unsigned x = 0;
            const uint32_t* src = px + size_t(sy) * w;
            for (unsigned sx = 0; sx < w; ++sx) {
                const uint32_t c = src[sx] | black;   // the X byte becomes an opaque alpha: ProRes 4444 would keep a clear one
                for (unsigned k = 0; k < s; ++k) row[x++] = c;
            }
            for (; x < outW_; ++x) row[x] = black;
            for (unsigned k = 0; k < s; ++k, ++y) std::memcpy(base + size_t(y) * pitch, row, size_t(outW_) * 4);
        }
        for (; y < outH_; ++y) {
            uint32_t* row = reinterpret_cast<uint32_t*>(base + size_t(y) * pitch);
            for (unsigned x = 0; x < outW_; ++x) row[x] = black;
        }
    }

    const AvfOptions opt_;
    std::string path_, workPath_, openError_, failMsg_, encoder_ = "unknown";
    Format fmt_;
    unsigned scale_ = 1, outW_ = 0, outH_ = 0;
    int64_t frameNs_ = 0, lastVideoNs_ = 0;
    int32_t rate_ = kOutputAudioRate;
    CMAudioFormatDescriptionRef afd_ = nullptr;
    AVAssetWriter* writer_ = nil;
    AVAssetWriterInput* video_ = nil;
    AVAssetWriterInput* audio_ = nil;
    AVAssetWriterInputPixelBufferAdaptor* adaptor_ = nil;
    std::vector<uint32_t> rowBuf_;

    std::atomic<bool> aborted_{false};
    std::mutex waitMu_;
    std::condition_variable waitCv_;
    bool started_ = false, failed_ = false, stalled_ = false;   // writer thread only
    uint64_t video_n_ = 0, audioFrames_ = 0;
    std::vector<int16_t> held_;         // sound not yet given to the writer (appendHeld); audioFrames_ counts what was given
    CVPixelBufferRef lastPb_ = nullptr; // the last picture written, for a repeat
    uint64_t late_ = 0, repeated_ = 0;
};

}  // namespace

std::unique_ptr<RecordBackend> makeAvfBackend(const AvfOptions& options) { return std::unique_ptr<RecordBackend>(new AvfBackend(options)); }

std::unique_ptr<RecordBackend> makeOsBackend() { return makeAvfBackend(AvfOptions()); }

bool osBackendAvailable() { return true; }

}  // namespace vj::rec
