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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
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
    if (!r.empty() && d.find(r) == std::string::npos) d += " " + r;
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

// What VideoToolbox would use for this codec and size under the same preference: "hardware", "software" or "unknown".  AVAssetWriter
// does not say which encoder it picked, so this asks a throw-away compression session for the same encoder specification.
const char* probeEncoder(CMVideoCodecType codec, unsigned w, unsigned h, HwPref pref)
{
    NSDictionary* spec = nil;
    if (pref == HwPref::Hardware) spec = @{(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES};
    else if (pref == HwPref::Software) spec = @{(__bridge NSString*)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @NO};
    VTCompressionSessionRef s = nullptr;
    if (VTCompressionSessionCreate(kCFAllocatorDefault, (int32_t)w, (int32_t)h, codec, (__bridge CFDictionaryRef)spec, nullptr, kCFAllocatorDefault,
                                   nullptr, nullptr, &s) != noErr ||
        !s)
        return "unknown";
    // The software encoders do not have the property at all (measured on macOS 27: the copy fails for the H.264 software encoder), so a
    // session that exists and does not claim hardware is the software one.
    const char* what = "software";
    CFTypeRef v = nullptr;
    if (VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, kCFAllocatorDefault, &v) == noErr && v) {
        what = CFBooleanGetValue((CFBooleanRef)v) ? "hardware" : "software";
        CFRelease(v);
    }
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    return what;
}

class AvfBackend : public RecordBackend {
public:
    explicit AvfBackend(const AvfOptions& o) : opt_(o) {}

    ~AvfBackend() override
    {
        if (afd_) CFRelease(afd_);
    }

    const char* id() const override { return "os"; }

    bool open(const Format& f, const Preset& p, const std::string& path, std::string& err) override
    {
        path_ = path;
        if (aborted_.load()) return fail(err, "Recording was stopped before it started");
        @autoreleasepool {
            const std::vector<std::string> bad = osPresetErrors(p, avfCaps());
            if (!bad.empty()) return fail(err, "Cannot record with the preset \"" + p.name + "\": " + bad.front());
            const NeutralPreset n = describePreset(p);
            fmt_ = f;
            if (!(fmt_.fps > 0)) fmt_.fps = 60.0;
            scale_ = neutralScale(n, f.height);
            neutralSize(n, f.width, f.height, outW_, outH_);
            frameNs_ = std::llround(1e9 / fmt_.fps);

            // ffmpeg is run with -y: a file in the way is written over.  AVAssetWriter refuses it.
            std::error_code ec;
            std::filesystem::remove(pathFromUtf8(path), ec);

            NSError* e = nil;
            NSURL* url = [NSURL fileURLWithPath:ns(path)];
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
            as[AVSampleRateKey] = @(kOutputAudioRate);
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
            audio_ = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:as sourceFormatHint:afd_];
            audio_.expectsMediaDataInRealTime = YES;
            if (![writer_ canAddInput:audio_]) return fail(err, "The macOS encoder cannot write " + std::string(audioName(n.audio)) + " audio");
            [writer_ addInput:audio_];

            writer_.movieFragmentInterval = CMTimeMakeWithSeconds(kFragmentSeconds, 1000);   // a crash leaves a file that plays up to the last fragment
            encoder_ = probeEncoder(vtCodec, outW_, outH_, n.hw);
            if (aborted_.load()) return fail(err, "Recording was stopped before it started");
            if (![writer_ startWriting]) return fail(err, "The macOS encoder could not start: " + describeError(writer_.error));
            [writer_ startSessionAtSourceTime:kCMTimeZero];
            started_ = true;
            rowBuf_.assign(size_t(outW_), 0u);
        }
        return true;
    }

    bool writeVideo(const VideoPacket& v) override
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        @autoreleasepool {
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
            const BOOL ok = [adaptor_ appendPixelBuffer:pb withPresentationTime:CMTimeMake(v.ptsNs, 1000000000)];
            CVPixelBufferRelease(pb);
            if (!ok) return failWith(describeError(writer_.error));
            ++video_n_;
            lastVideoNs_ = v.ptsNs;
        }
        return true;
    }

    bool writeAudio(const AudioPacket& a) override
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        if (a.frames == 0) return true;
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
            if (!ok) return failWith(describeError(writer_.error));
            audioFrames_ += a.frames;
        }
        return true;
    }

    CloseResult close() override
    {
        CloseResult r;
        if (!started_) {
            r.ok = false;
            r.error = openError_.empty() ? "The macOS encoder was never started" : openError_;
            return r;
        }
        @autoreleasepool {
            bool finished = false;   // finishWriting ran and answered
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
                r.error = "Recording was stopped because the encoder stopped responding" + (partialLeft() ? "; any partial output was left at " + path_ : std::string());
                return r;
            }
            if (stalled_) {
                r.ok = false;
                r.error = "The macOS encoder stopped responding" + (partialLeft() ? "; any partial output was left at " + path_ : std::string());
                return r;
            }
            if (failed_ || status == AVAssetWriterStatusFailed) {
                r.ok = false;
                r.error = "The macOS encoder failed: " + (failMsg_.empty() ? describeError(writer_.error) : failMsg_) + (partialLeft() ? "; any partial output was left at " + path_ : std::string());
                return r;
            }
            if (!finished || status != AVAssetWriterStatusCompleted) {
                r.ok = false;
                r.error = "The macOS encoder did not finish; the file may be incomplete" + (partialLeft() ? "; any partial output was left at " + path_ : std::string());
                return r;
            }
        }
        r.detail = "video=" + std::to_string(video_n_) + " audio=" + std::to_string(audioFrames_) + " encoder=" + encoder_;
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

    bool partialLeft() const
    {
        std::error_code ec;
        return std::filesystem::exists(pathFromUtf8(path_), ec);
    }

    // Waits for `in` to take another sample: at most the stall timeout.  False: aborted, the writer failed, or the encoder stalled.
    bool waitReady(AVAssetWriterInput* in, bool neverReady)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opt_.stallTimeoutMs);
        for (;;) {
            if (aborted_.load()) return false;
            if (!neverReady && in.readyForMoreMediaData) return true;
            if (writer_.status == AVAssetWriterStatusFailed) return failWith(describeError(writer_.error));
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
    std::string path_, openError_, failMsg_, encoder_ = "unknown";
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
};

}  // namespace

std::unique_ptr<RecordBackend> makeAvfBackend(const AvfOptions& options) { return std::unique_ptr<RecordBackend>(new AvfBackend(options)); }

std::unique_ptr<RecordBackend> makeOsBackend() { return makeAvfBackend(AvfOptions()); }

}  // namespace vj::rec
