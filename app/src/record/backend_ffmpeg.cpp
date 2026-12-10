// The ffmpeg recording backend (#1261): a user-installed ffmpeg runs as a child process, the Matroska stream goes to its
// stdin, and its exit is the result.  Every call comes from the Recorder's writer thread, except abort().
//
// State of the Child, by call (the Child lives from construction to ~FfmpegBackend and is never replaced, so abort()
// can always reach it):
//   not spawned    construction until open() has resolved the encoder and spawned
//   running        spawned; write()s feed it
//   input closed   close() ended stdin and waits for ffmpeg to finish
//   reaped         exited (wait), or killed (timeout / abort / failed header)
#include "record/backend_ffmpeg.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/mkv_stream.h"
#include "record/path_utf8.h"
#include "record/proc.h"
#include "record/record_presets.h"

namespace vj::rec {
namespace {

constexpr size_t kStderrLines = 8;
constexpr size_t kStderrBytes = 1200;   // what of ffmpeg's stderr may travel in an error message

// ffmpeg's last words, safe to show: control characters (an ANSI escape from a codec library) become '?', each line is
// cut, and the whole is capped from the front so the end (the actual error) survives.
std::string sanitizedTail(const Child& c)
{
    std::string t = c.stderrTail(kStderrLines);
    for (char& ch : t) {
        const unsigned char u = (unsigned char)ch;
        if (u < 0x20 && ch != '\n') ch = '?';
        else if (u == 0x7f) ch = '?';
    }
    if (t.size() > kStderrBytes) {
        t.erase(0, t.size() - kStderrBytes);
        size_t nl = t.find('\n');
        if (nl != std::string::npos && nl < 80) t.erase(0, nl + 1);
        t.insert(0, "...");
    }
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    return t;
}

// The name of a file in `dir` that an image-sequence recording would write over, or "".
std::string earlierTake(const std::string& dir, const std::string& imageFormat)
{
    std::error_code ec;
    std::filesystem::directory_iterator it(pathFromUtf8(dir), ec), end;
    const std::string ext = "." + imageFormat;
    for (; !ec && it != end; it.increment(ec)) {
        const std::string name = pathToUtf8(it->path().filename());
        if (name == "audio.flac") return name;
        if (name.compare(0, 6, "frame_") == 0 && name.size() >= ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0)
            return name;
    }
    return std::string();
}

class FfmpegBackend : public RecordBackend {
public:
    FfmpegBackend(const FfmpegInfo& info, int finishTimeoutMs) : info_(info), finishMs_(finishTimeoutMs) {}

    const char* id() const override { return "ffmpeg"; }

    bool open(const Format& f, const Preset& p, const std::string& path, std::string& err) override
    {
        path_ = path;
        if (aborted_.load()) return fail(err, "Recording was stopped before it started");

        const std::string encoder = resolveEncoder(videoEncoderFor(p), info_);
        if (encoder.empty()) return fail(err, "No usable encoder for " + videoEncoderFor(p));

        std::error_code ec;
        if (p.container == "images") {
            std::filesystem::create_directories(pathFromUtf8(path), ec);
            if (ec) return fail(err, "Could not create the folder " + path + ": " + ec.message());
            // A folder that holds an earlier take's frames or audio would be overwritten from the start and keep that take's
            // tail, which no one could tell from this take's frames.  Nothing is deleted: the person picks another folder.
            const std::string old = earlierTake(path, p.imageFormat);
            if (!old.empty()) return fail(err, "The folder " + path + " already holds " + old + " from an earlier recording; pick another folder");
        }

        std::vector<std::string> argv;
        argv.push_back(info_.path);
        for (std::string& a : buildFfmpegArgs(p, f, encoder, absoluteOperand(path), info_.vaapiNodeFor(encoder))) argv.push_back(std::move(a));

        std::string why;
        if (!child_.spawn(argv, why)) return fail(err, "Could not start ffmpeg: " + why);
        spawned_ = true;
        if (aborted_.load()) {   // abort() came while the child was being created: it may have found nothing to kill
            child_.kill();
            return fail(err, "Recording was stopped before it started");
        }

        stream_.reset(new MkvStream([this](const void* d, size_t n) { return child_.write(d, n); }, f));
        if (!stream_->writeHeader()) {
            // ffmpeg is gone (or about to be): its stderr says why.  Give it a moment to exit so the text is complete.
            int code = 0;
            if (!child_.wait(2000, code)) child_.kill();
            std::string text = aborted_.load() ? "Recording was stopped" : "ffmpeg stopped at once";
            const std::string tail = sanitizedTail(child_);
            if (!tail.empty()) text += ": " + tail;
            return fail(err, text);
        }
        return true;
    }

    bool writeVideo(const VideoPacket& v) override
    {
        if (failed_ || aborted_.load() || !stream_) return false;
        if (!stream_->writeVideo(v.ptsNs, v.pixels)) {
            failed_ = true;
            return false;
        }
        ++video_;
        return true;
    }

    bool writeAudio(const AudioPacket& a) override
    {
        if (failed_ || aborted_.load() || !stream_) return false;
        if (!stream_->writeAudio(a.ptsSamples, a.stereo, a.frames)) {
            failed_ = true;
            return false;
        }
        audio_ += a.frames;
        return true;
    }

    CloseResult close() override
    {
        CloseResult r;
        if (!spawned_) {
            r.ok = false;
            r.error = openError_.empty() ? "ffmpeg was never started" : openError_;
            return r;
        }
        child_.closeInput();
        const std::string kept = "; any partial output was left at " + path_;   // never deleted

        if (aborted_.load()) {
            child_.kill();   // abort() already killed it; this reaps and stops the stderr reader
            r.ok = false;
            r.error = "Recording was stopped because the encoder stopped responding" + kept;
            r.detail = sanitizedTail(child_);
            return r;
        }

        int code = -1;
        const bool exited = child_.wait(finishMs_, code);
        if (aborted_.load()) {   // abort() arrived while waiting: it killed the child, so the exit status is its signal
            child_.kill();
            r.ok = false;
            r.error = "Recording was stopped because the encoder stopped responding" + kept;
            r.detail = sanitizedTail(child_);
            return r;
        }
        if (!exited) {
            child_.kill();
            r.ok = false;
            r.error = "ffmpeg did not finish; the file may be incomplete" + kept;
            r.detail = sanitizedTail(child_);
            return r;
        }

        const std::string tail = sanitizedTail(child_);
        if (code != 0) {
            r.ok = false;
            r.error = "ffmpeg failed";
            if (!tail.empty()) r.error += ": " + tail;
            else r.error += " (exit status " + std::to_string(code) + ")";
            r.error += kept;
            r.detail = tail;
            return r;
        }
        if (failed_) {   // ffmpeg stopped reading its input but called it success: not a complete recording
            r.ok = false;
            r.error = "ffmpeg stopped reading its input";
            if (!tail.empty()) r.error += ": " + tail;
            r.error += kept;
            r.detail = tail;
            return r;
        }
        r.detail = "video=" + std::to_string(video_) + " audio=" + std::to_string(audio_);
        return r;
    }

    void abort() override
    {
        aborted_.store(true);
        child_.abort();   // safe before spawn, during open(), a write or close(); the Child outlives every abort()
    }

private:
    bool fail(std::string& err, const std::string& text)
    {
        err = text;
        openError_ = text;
        return false;
    }

    FfmpegInfo info_;
    const int finishMs_;
    std::string path_, openError_;
    Child child_;                     // never destroyed or replaced before ~FfmpegBackend: abort() may reach it any time
    std::unique_ptr<MkvStream> stream_;
    std::atomic<bool> aborted_{false};
    bool spawned_ = false, failed_ = false;   // writer thread only
    uint64_t video_ = 0, audio_ = 0;
};

}  // namespace

std::unique_ptr<RecordBackend> makeFfmpegBackendWithTimeout(const FfmpegInfo& info, int finishTimeoutMs)
{
    return std::unique_ptr<RecordBackend>(new FfmpegBackend(info, finishTimeoutMs));
}

std::unique_ptr<RecordBackend> makeFfmpegBackend(const FfmpegInfo& info)
{
    return makeFfmpegBackendWithTimeout(info, kFfmpegFinishTimeoutMs);
}

}  // namespace vj::rec
