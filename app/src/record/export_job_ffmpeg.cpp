#include "record/export_job_ffmpeg.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <system_error>
#include <utility>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/ffmpeg_inspect.h"
#include "record/path_utf8.h"
#include "record/proc.h"
#include "record/record_flow.h"
#include "record/vaapi_device.h"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace vj::rec {

namespace fs = std::filesystem;

FfmpegHandle::FfmpegHandle(const Config& cfg, const FfmpegInfo& seed) : cfg_(cfg), info_(seed) {}

FfmpegInfo FfmpegHandle::snapshot() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return info_;
}

bool FfmpegHandle::configure(const Config& cfg)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (cfg.userPath == cfg_.userPath && cfg.exeDir == cfg_.exeDir && cfg.dirs == cfg_.dirs && cfg.vaapiDevice == cfg_.vaapiDevice) return false;
    cfg_ = cfg;
    info_ = FfmpegInfo();   // looked for again, with the new setting, by the next ensureProbed()
    ++generation_;
    return true;
}

void FfmpegHandle::forget()
{
    std::lock_guard<std::mutex> lk(mu_);
    info_ = FfmpegInfo();
    ++generation_;
}

bool FfmpegHandle::ensureProbed(std::string& err, const std::atomic<bool>* cancel)
{
    // One probe at a time.  A job waiting here for the window's probe to end must still hear its own cancel, so the wait polls.
    std::unique_lock<std::mutex> pl(probeMu_, std::defer_lock);
    while (!pl.try_lock()) {
        if (cancel && cancel->load()) {
            err = "Cancelled";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (;;) {
        FfmpegInfo have;
        Config cfg;
        unsigned long long gen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            have = info_;
            cfg = cfg_;
            gen = generation_;
        }
        if (have.path.empty()) {
            const std::string found = findFfmpeg(cfg.userPath, cfg.exeDir, cfg.dirs);
            if (found.empty()) {
                err = "ffmpeg was not found. Install it, or choose it in Settings > Recording.";
                return false;
            }
            if (!probeFfmpeg(found, have, cancel)) {
                err = cancel && cancel->load() ? "Cancelled" : "Could not use " + found + " as ffmpeg";
                return false;
            }
            chooseVaapiDevice(have, cfg.vaapiDevice);   // the setting, or the nodes to try when a VAAPI encoder is tested
            std::lock_guard<std::mutex> lk(mu_);
            if (gen != generation_) continue;   // the setting changed while we looked: what was found is not the answer; look again
            info_ = have;
        }
        if (have.tooOld) {
            err = "ffmpeg " + have.version.text + " is too old (5.1 or newer is needed)";
            return false;
        }
        return true;
    }
}

bool FfmpegHandle::resolve(const std::string& wanted, const std::atomic<bool>& cancel, std::string& path, std::string& encoder,
                           std::string& vaapiDevice, std::string& err)
{
    if (!ensureProbed(err, &cancel)) return false;
    unsigned long long gen = 0;
    FfmpegInfo local;
    {
        std::lock_guard<std::mutex> lk(mu_);
        local = info_;
        gen = generation_;
    }
    for (;;) {
        const std::string e = resolveEncoder(wanted, local);
        if (e.empty()) {
            err = "This ffmpeg has no usable " + (wanted == "auto-h264" ? std::string("H.264") : wanted == "auto-hevc" ? std::string("HEVC") : wanted) + " encoder";
            return false;
        }
        if (!isHardwareEncoder(e) || local.hw.count(e)) {
            encoder = e;
            break;
        }
        if (cancel.load()) {
            err = "Cancelled";
            return false;
        }
        testHardwareEncoder(local, e, &cancel);   // Usable or Unusable: the next resolveEncoder keeps e or moves on
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (gen == generation_) {   // (not into the info of a different ffmpeg)
            for (const auto& kv : local.hw) info_.hw[kv.first] = kv.second;   // what was learned is kept for the next job
            for (const auto& kv : local.vaapiNodes) info_.vaapiNodes[kv.first] = kv.second;   // each VAAPI encoder's own node, with its verdict
        }
    }
    path = local.path;
    vaapiDevice = local.vaapiNodeFor(encoder);   // this encoder's own node (the setting's or the first found for any other)
    return true;
}

namespace {

constexpr size_t kStderrLines = 8;
constexpr size_t kStderrBytes = 1200;
constexpr int kPollMs = 50;

std::string lastLineOf(const std::string& s)
{
    const size_t e = s.find_last_not_of("\r\n ");
    if (e == std::string::npos) return {};
    const size_t b = s.find_last_of('\n', e);
    return s.substr(b == std::string::npos ? 0 : b + 1, e - (b == std::string::npos ? 0 : b + 1) + 1);
}

// Creates `path` empty, only if nothing is there (O_EXCL / CREATE_NEW: an existing file is never opened).  The job then owns it.
bool createNewFile(const fs::path& path)
{
#ifdef _WIN32
    const int fd = _wopen(path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return false;
    return _close(fd) == 0;
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return false;
    return ::close(fd) == 0;
#endif
}

std::string labelOf(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

class FfmpegExportJob : public ExportJob {
public:
    FfmpegExportJob(std::shared_ptr<FfmpegHandle> ff, const Preset& p, const std::string& in, const std::string& out, std::function<void()> afterClaim)
        : ff_(std::move(ff)), preset_(p), input_(in), output_(out), afterClaim_(std::move(afterClaim)) {}

    // A throw after the output was claimed comes out as a failed job with nothing left behind (the Child has been killed and reaped as the
    // stack unwound, so the file can go).
    CloseResult run(JobControl& ctl) override
    {
        try {
            return work(ctl);
        } catch (const std::exception& e) {
            return fail(std::string("The export stopped unexpectedly: ") + e.what());
        } catch (...) {
            return fail("The export stopped unexpectedly");
        }
    }

private:
    CloseResult work(JobControl& ctl)
    {
        if (ctl.cancelled()) return fail("Cancelled");
        {   // a preset read from the data folder may be wrong (a speed its encoder refuses, an argument list on two lines): said, not run
            const std::vector<std::string> bad = presetErrors(preset_);
            if (!bad.empty()) return fail("The preset \"" + preset_.name + "\" cannot be used: " + bad.front());
        }
        std::string ffmpeg, encoder, vaapi, err;
        std::error_code ec;
        if (!fs::is_regular_file(pathFromUtf8(input_), ec)) return fail("The file " + labelOf(input_) + " does not exist");
        if (!ff_->resolve(videoEncoderFor(preset_), ctl.cancelFlag(), ffmpeg, encoder, vaapi, err)) return fail(err);
        if (ctl.cancelled()) return fail("Cancelled");

        InputInfo in;
        if (!inspectInput(ffmpeg, input_, &ctl.cancelFlag(), in, err)) return fail(err);
        if (ctl.cancelled()) return fail("Cancelled");

        // The output must be new, and the job removes only what it made.  So it makes the output itself, exclusively (claimExportOutput):
        // an empty file (or the one folder of an image sequence), and only after that owns it.  ffmpeg then writes onto that file (-y).
        // Something that appears at the name before this point makes the job fail and is left alone.
        const fs::path out = pathFromUtf8(output_);
        const bool images = preset_.container == "images";
        if (!claimExportOutput(output_, images, err)) return fail(err);
        made_ = true;
        if (afterClaim_) afterClaim_();

        std::vector<std::string> argv;
        argv.push_back(ffmpeg);
        for (std::string& a : buildExportArgs(preset_, in, encoder, absoluteOperand(input_), absoluteOperand(output_), vaapi)) argv.push_back(std::move(a));

        Child child;
        if (!child.spawnReading(argv, err)) return fail("Could not start ffmpeg: " + err);
        ProgressParser prog;
        ctl.setProgress(in.durationSec > 0 ? 0.0 : -1.0);
        int code = -1;
        for (;;) {
            if (ctl.cancelled()) {
                child.kill();   // (on this thread: nobody else touches the Child)
                return fail("Cancelled");
            }
            const bool exited = child.wait(kPollMs, code);
            prog.feed(child.takeStdout());
            const double f = prog.fraction(in.durationSec);
            if (f >= 0) ctl.setProgress(f);
            if (exited) break;
        }
        const std::string tail = sanitizedStderrTail(child, kStderrLines, kStderrBytes);
        if (code != 0) {
            const std::string why = lastLineOf(tail);
            CloseResult r = fail(why.empty() ? "ffmpeg failed (exit status " + std::to_string(code) + ")" : "ffmpeg failed: " + why);
            r.detail = tail;
            return r;
        }
        if (!images && (fs::file_size(out, ec) == 0 || ec)) return fail("ffmpeg finished but wrote no data");
        CloseResult ok;
        ok.detail = tail;   // warnings, if any
        made_ = false;      // it is a result now
        ctl.setProgress(1.0);
        return ok;
    }

    // The failure; what this job made is removed first (and only that: made_ is set once this job created the output itself).
    CloseResult fail(const std::string& text)
    {
        removePartial();
        CloseResult r;
        r.ok = false;
        r.error = text;
        return r;
    }

    void removePartial()
    {
        if (!made_) return;
        made_ = false;
        removeExportOutput(output_, preset_.container == "images");
    }

    std::shared_ptr<FfmpegHandle> ff_;
    Preset preset_;
    std::string input_, output_;
    std::function<void()> afterClaim_;
    bool made_ = false;   // worker thread only: the output (or its folder) was created by this job and is not yet a result
};

}  // namespace

bool claimExportOutput(const std::string& outputUtf8, bool images, std::string& err)
{
    std::error_code ec;
    const fs::path out = pathFromUtf8(outputUtf8);
    if (out.has_parent_path()) {
        fs::create_directories(out.parent_path(), ec);   // (a folder the person typed that is not there yet)
        if (ec) {
            err = "Could not create the folder " + pathToUtf8(out.parent_path()) + ": " + ec.message();
            return false;
        }
    }
    if (images) {
        if (!fs::create_directory(out, ec)) {
            err = ec ? "Could not create the folder " + outputUtf8 + ": " + ec.message() : "The output " + labelOf(outputUtf8) + " already exists";
            return false;
        }
    } else if (!createNewFile(out)) {
        err = "The output " + labelOf(outputUtf8) + (fs::exists(out, ec) ? " already exists" : " could not be created");
        return false;
    }
    return true;
}

void removeExportOutput(const std::string& outputUtf8, bool images)
{
    std::error_code ec;
    const fs::path out = pathFromUtf8(outputUtf8);
    if (images) fs::remove_all(out, ec);   // the folder this job created
    else fs::remove(out, ec);
}

std::unique_ptr<ExportJob> makeFfmpegExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, const Preset& preset, const std::string& input, const std::string& output,
                                               std::function<void()> afterClaim)
{
    return std::unique_ptr<ExportJob>(new FfmpegExportJob(std::move(ffmpeg), preset, input, output, std::move(afterClaim)));
}

}  // namespace vj::rec
