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
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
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

void FfmpegHandle::setProber(Prober p)
{
    std::lock_guard<std::mutex> lk(mu_);
    prober_ = std::move(p);
}

bool FfmpegHandle::ensureProbed(std::string& err, const std::atomic<bool>* cancel)
{
    FfmpegInfo info;
    unsigned long long gen = 0;
    return probed(err, cancel, info, gen);
}

bool FfmpegHandle::probed(std::string& err, const std::atomic<bool>* cancel, FfmpegInfo& out, unsigned long long& outGen)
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
        Prober prober;
        unsigned long long gen = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            have = info_;
            cfg = cfg_;
            prober = prober_;
            gen = generation_;
        }
        // A failure is the answer only for the setting it was found with: when that changed while we looked, look again with the new one.
        auto stale = [&] {
            std::lock_guard<std::mutex> lk(mu_);
            return gen != generation_;
        };
        if (have.path.empty()) {
            std::string why;
            bool ok;
            if (prober) {
                ok = prober(cfg, have, why, cancel);
            } else {
                const std::string found = findFfmpeg(cfg.userPath, cfg.exeDir, cfg.dirs);
                if (found.empty()) {
                    why = "ffmpeg was not found. Install it, or choose it in Settings > Recording.";
                    ok = false;
                } else if (!probeFfmpeg(found, have, cancel)) {
                    why = cancel && cancel->load() ? "Cancelled" : "Could not use " + found + " as ffmpeg";
                    ok = false;
                } else {
                    ok = true;
                }
                if (ok) chooseVaapiDevice(have, cfg.vaapiDevice);   // the setting, or the nodes to try when a VAAPI encoder is tested
            }
            if (!ok) {
                if (cancel && cancel->load()) {
                    err = "Cancelled";
                    return false;
                }
                if (stale()) continue;
                err = why;
                return false;
            }
            std::lock_guard<std::mutex> lk(mu_);
            if (gen != generation_) continue;   // the setting changed while we looked: what was found is not the answer; look again
            info_ = have;
        }
        if (have.tooOld) {
            if (stale()) continue;
            err = "ffmpeg " + have.version.text + " is too old (5.1 or newer is needed)";
            return false;
        }
        out = have;
        outGen = gen;
        return true;
    }
}

bool FfmpegHandle::resolve(const std::string& wanted, const std::atomic<bool>& cancel, std::string& path, std::string& encoder,
                           std::string& vaapiDevice, std::string& err)
{
    unsigned long long gen = 0;
    FfmpegInfo local;
    if (!probed(err, &cancel, local, gen)) return false;   // (the info that was vouched for, not a second look at info_)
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
        : ff_(std::move(ff)), preset_(p), input_(in), output_(out), claim_(out, p.container == "images"), afterClaim_(std::move(afterClaim)) {}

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
        const bool images = preset_.container == "images";
        if (!claim_.claim(err)) return fail(err);
        if (afterClaim_) afterClaim_();

        std::vector<std::string> argv;
        argv.push_back(ffmpeg);
        for (std::string& a : buildExportArgs(preset_, in, encoder, absoluteOperand(input_), absoluteOperand(claim_.workPath()), vaapi)) argv.push_back(std::move(a));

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
        if (images && !wroteFrame(pathFromUtf8(claim_.workPath()))) return fail("ffmpeg finished but wrote no pictures");
        if (!images && (fs::file_size(pathFromUtf8(claim_.workPath()), ec) == 0 || ec)) return fail("ffmpeg finished but wrote no data");
        if (!claim_.publish(err)) return fail(err);   // the work becomes the output (only over the placeholder this job made)
        CloseResult ok;
        ok.detail = tail;   // warnings, if any
        ctl.setProgress(1.0);
        return ok;
    }

    // Whether an image sequence's folder holds at least one picture (frame_NNNNNN.*, buildExportArgs): the sound alone is not an export.
    static bool wroteFrame(const fs::path& folder)
    {
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code sizeEc;
            if (pathToUtf8(it->path().filename()).rfind("frame_", 0) == 0 && fs::file_size(it->path(), sizeEc) > 0 && !sizeEc) return true;
        }
        return false;
    }

    // The failure; what this job made is removed first (and only that: made_ is set once this job created the output itself).
    CloseResult fail(const std::string& text)
    {
        claim_.discard();
        CloseResult r;
        r.ok = false;
        r.error = text;
        return r;
    }

    std::shared_ptr<FfmpegHandle> ff_;
    Preset preset_;
    std::string input_, output_;
    OutputClaim claim_;   // worker thread only: the output this job created and has not yet published
    std::function<void()> afterClaim_;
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

namespace {

// A file's or folder's identity: the pair no other file on the machine has at the same time (device and inode; volume and file index).
bool fileIdentity(const fs::path& p, unsigned long long& a, unsigned long long& b)
{
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION fi;
    const bool ok = GetFileInformationByHandle(h, &fi) != 0;
    CloseHandle(h);
    if (!ok) return false;
    a = fi.dwVolumeSerialNumber;
    b = (static_cast<unsigned long long>(fi.nFileIndexHigh) << 32) | fi.nFileIndexLow;
    return true;
#else
    struct stat st;
    if (::stat(p.c_str(), &st) != 0) return false;
    a = static_cast<unsigned long long>(st.st_dev);
    b = static_cast<unsigned long long>(st.st_ino);
    return true;
#endif
}

}  // namespace

namespace {
void closeHold(int& fd)
{
#ifndef _WIN32
    if (fd >= 0) ::close(fd);
#endif
    fd = -1;
}
}  // namespace

namespace {
// Makes `a` and `b` (both existing, same folder) change places in one atomic step.
enum class Exchange { Done, Unsupported, Failed };
Exchange exchangePaths(const fs::path& a, const fs::path& b, std::string& why)
{
#if defined(__APPLE__)
    if (::renamex_np(a.c_str(), b.c_str(), RENAME_SWAP) == 0) return Exchange::Done;
#elif defined(__linux__) && defined(SYS_renameat2)
    if (::syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(), 2u /* RENAME_EXCHANGE */) == 0) return Exchange::Done;
#else
    (void)a;
    (void)b;
    (void)why;
    return Exchange::Unsupported;
#endif
#if defined(__APPLE__) || (defined(__linux__) && defined(SYS_renameat2))
    const int e = errno;
    if (e == ENOTSUP || e == EOPNOTSUPP || e == EINVAL || e == ENOSYS) return Exchange::Unsupported;   // this filesystem (or kernel) has no exchange
    why = std::error_code(e, std::generic_category()).message();
    return Exchange::Failed;
#endif
}
}  // namespace

OutputClaim::~OutputClaim() { closeHold(hold_); }

bool OutputClaim::claim(std::string& err)
{
    if (!claimExportOutput(final_, images_, err)) return false;
    owned_ = true;
    const fs::path fin = pathFromUtf8(final_);
    bool looked = fileIdentity(fin, idA_, idB_);
#ifndef _WIN32
    // Hold it open and take the identity from the descriptor: while this is open the inode number belongs to this file alone.
    if (looked) {
        hold_ = ::open(fin.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        struct stat st;
        looked = hold_ >= 0 && ::fstat(hold_, &st) == 0 && static_cast<unsigned long long>(st.st_dev) == idA_ && static_cast<unsigned long long>(st.st_ino) == idB_;
    }
#endif
    if (!looked) {
        err = "Could not look at the output " + labelOf(final_);
        discard();
        return false;
    }
    // The work beside it: hidden, unique, short whatever the final name's length (a name near the filesystem's limit still has a work name that
    // fits), the final name's extension last (ffmpeg picks the container from it).
    std::error_code ec;
    const fs::path dir = fin.has_parent_path() ? fin.parent_path() : fs::path(".");
    for (int attempt = 0; attempt < 20; ++attempt) {
        const unsigned long long t = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
        const fs::path w = dir / pathFromUtf8(".vjexport-" + std::to_string((t + static_cast<unsigned long long>(attempt) * 7919ULL) % 100000000ULL) + pathToUtf8(fin.extension()));
        if (images_ ? fs::create_directory(w, ec) : createNewFile(w)) {
            work_ = pathToUtf8(w);
            return true;
        }
    }
    err = "Could not make a working file beside " + labelOf(final_);
    discard();
    return false;
}

bool OutputClaim::publish(std::string& err, const std::function<void()>& beforeMove)
{
    atomic_ = false;
    if (!owned_) {
        err = "The output was not claimed";
        return false;
    }
    std::error_code ec;
    const fs::path fin = pathFromUtf8(final_), work = pathFromUtf8(work_);
    unsigned long long a = 0, b = 0;
    const bool same = fileIdentity(fin, a, b) && a == idA_ && b == idB_ && (images_ ? fs::is_empty(fin, ec) : fs::file_size(fin, ec) == 0);
    if (!same) {
        err = "The output " + labelOf(final_) + " was replaced by something else while it was being made, and is left alone";
        owned_ = false;   // the placeholder is no longer ours: only the work goes
        closeHold(hold_);
        discard();
        return false;
    }
    if (beforeMove) beforeMove();
    {
        std::string why;
        unsigned long long wA = 0, wB = 0;   // the result's own identity: after the exchange it is how the two names are told apart
        const bool knowWork = fileIdentity(work, wA, wB);
        const Exchange x = exchangePaths(work, fin, why);
        if (x == Exchange::Failed) {
            err = "Could not move the result to " + labelOf(final_) + ": " + why;
            discard();
            return false;
        }
        if (x == Exchange::Done) {
            // The result is under the final name; what was there is under the work name.  It must be the placeholder, still empty.
            std::error_code ec2;
            const bool ours = fileIdentity(work, a, b) && a == idA_ && b == idB_ && (images_ ? fs::is_empty(work, ec2) : fs::file_size(work, ec2) == 0) && !ec2;
            if (!ours) {   // replaced in the instant after the check: give the other file its name back
                owned_ = false;
                closeHold(hold_);
                const bool back = exchangePaths(work, fin, why) == Exchange::Done;
                // Only what is seen to be this job's result is removed: after the exchange back, the work name must hold it again.
                unsigned long long nA = 0, nB = 0;
                if (back && knowWork && fileIdentity(work, nA, nB) && nA == wA && nB == wB) {
                    err = "The output " + labelOf(final_) + " was replaced by something else while it was being made, and is left alone";
                    discard();   // (the work again: the result, which goes)
                } else {
                    // The names could not be put back as they were, or something else moved meanwhile: nothing is removed, and the message
                    // says where to look.
                    err = "The output " + labelOf(final_) + " was replaced by something else while it was being made; nothing was removed: look at " +
                          labelOf(final_) + " and " + labelOf(work_) + " beside it";
                    work_.clear();
                }
                return false;
            }
            // The placeholder (an empty file or folder), under a name only this job uses.  Never recursive: a folder that is no longer
            // empty stays.
            fs::remove(work, ec2);
            owned_ = false;
            atomic_ = true;
            closeHold(hold_);
            work_.clear();
            return true;
        }
    }
    if (images_) {
        fs::remove(fin, ec);   // the empty folder this job made; a rename onto an existing folder is not portable
        if (ec) {
            err = "Could not finish the folder " + labelOf(final_) + ": " + ec.message();
            discard();
            return false;
        }
    }
    fs::rename(work, fin, ec);
    if (ec) {
        err = "Could not move the result to " + labelOf(final_) + ": " + ec.message();
        discard();
        return false;
    }
    owned_ = false;
    closeHold(hold_);
    work_.clear();
    return true;
}

void OutputClaim::discard()
{
    std::error_code ec;
    if (!work_.empty()) {   // ours alone (a unique name this job made): always
        if (images_) fs::remove_all(pathFromUtf8(work_), ec);
        else fs::remove(pathFromUtf8(work_), ec);
        work_.clear();
    }
    if (!owned_) {
        closeHold(hold_);
        return;
    }
    owned_ = false;
    unsigned long long a = 0, b = 0;
    const fs::path fin = pathFromUtf8(final_);
    // Still the one this job made, and still empty (nothing ever writes to the final name).
    const bool same = fileIdentity(fin, a, b) && a == idA_ && b == idB_ && (images_ ? fs::is_empty(fin, ec) : fs::file_size(fin, ec) == 0) && !ec;
    closeHold(hold_);
    if (same) removeExportOutput(final_, images_);
}

std::unique_ptr<ExportJob> makeFfmpegExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, const Preset& preset, const std::string& input, const std::string& output,
                                               std::function<void()> afterClaim)
{
    return std::unique_ptr<ExportJob>(new FfmpegExportJob(std::move(ffmpeg), preset, input, output, std::move(afterClaim)));
}

}  // namespace vj::rec
