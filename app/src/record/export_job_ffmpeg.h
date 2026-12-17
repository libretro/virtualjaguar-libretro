// The export job that re-encodes a file with the user's ffmpeg (#1273), and the shared handle on that ffmpeg.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "record/export_queue.h"
#include "record/ffmpeg_probe.h"
#include "record/record_presets.h"

namespace vj::rec {

// The ffmpeg every job of a session uses: found and probed once, then its hardware encoders tested once each (first use).  Thread-safe.
class FfmpegHandle {
public:
    struct Config {
        std::string userPath;           // record.ffmpeg, "" = look for one
        std::string exeDir;             // the app's folder (an ffmpeg shipped beside it)
        std::vector<std::string> dirs;  // searched after PATH (ffmpegSearchDirs())
        std::string vaapiDevice;        // record.vaapi_device: the render node a VAAPI encoder opens ("" = pick one, as a recording does)
    };
    // `seed`: an ffmpeg the app already probed (path empty = none): used as is, nothing is searched for.
    explicit FfmpegHandle(const Config& cfg, const FfmpegInfo& seed = FfmpegInfo());

    // The setting (or the places searched) changed: the next ensureProbed() looks again with it.  True if it differs from the one in use.
    // A job already running keeps the ffmpeg it started with.  Thread-safe.
    bool configure(const Config& cfg);
    // "Check again": forget what was found, whatever the setting.
    void forget();
    // Finds and probes ffmpeg unless that is done.  Blocks (two short child processes).  False + `err` when there is none, or it is too
    // old; a failure is not remembered (the next call looks again, as the user may have installed it meanwhile).  `cancel` (may be null) ends the
    // child processes early, as it does a wait for another probe in progress; the answer is then false with "Cancelled".
    bool ensureProbed(std::string& err, const std::atomic<bool>* cancel = nullptr);
    // The finder and prober (tests inject their own): fills `info` for `cfg`; false + `err` when there is no ffmpeg or it cannot be used
    // (a cancel gives "Cancelled").  The default looks for one (findFfmpeg) and probes it (probeFfmpeg).
    using Prober = std::function<bool(const Config& cfg, FfmpegInfo& info, std::string& err, const std::atomic<bool>* cancel)>;
    void setProber(Prober p);
    // ensureProbed() and then the encoder `wanted` ("auto-h264", "libx265", ...) resolved to a concrete one, testing the hardware
    // candidates on the way (up to 10 s each, once).  `cancel` is checked between tests.
    // `vaapiDevice` is the render node the arguments of a VAAPI encoder name ("" for any other encoder or the default).
    bool resolve(const std::string& wanted, const std::atomic<bool>& cancel, std::string& path, std::string& encoder, std::string& vaapiDevice, std::string& err);
    FfmpegInfo snapshot() const;   // what is known so far; an empty path = not probed

private:
    // ensureProbed() that also hands back the info it vouches for and the generation that info belongs to, taken together: a caller that
    // reads info_ afterwards could meet the empty one a configure() left in between.
    bool probed(std::string& err, const std::atomic<bool>* cancel, FfmpegInfo& info, unsigned long long& gen);
    mutable std::mutex mu_;        // cfg_, info_, generation_, prober_
    Prober prober_;
    std::mutex probeMu_;           // one probe at a time
    Config cfg_;
    FfmpegInfo info_;
    unsigned long long generation_ = 0;   // counts configure()/forget(): a probe that began before one does not store its answer
};

// How a job takes its output (shared with the shader job, export_job_shader.h): makes the folder it goes in, then creates the file (for an
// image sequence the folder itself) exclusively, so a file that appears first is never written over.  False + `err` (one sentence) when it
// cannot.  The job owns what it created until it succeeds; removeExportOutput() takes it away again (the file, or the folder and its pictures).
bool claimExportOutput(const std::string& outputUtf8, bool images, std::string& err);
void removeExportOutput(const std::string& outputUtf8, bool images);

// The output of one job, from claim to result (#1274 review).  The final name is claimed exclusively (an empty file, or an empty folder for
// an image sequence), as claimExportOutput() does, and what ffmpeg writes is a second, unique name beside it (`workPath()`, hidden by a
// leading dot, same extension), made exclusively too.  Nothing writes to the final name: when the work is done, publish() moves the work over the
// placeholder, but only if the placeholder is still the very file (device and file index) this job created; a replacement another
// process put there is left alone and the job fails.  discard() removes the work and, under the same identity check, the placeholder.
// On POSIX the placeholder is held open for as long as the claim owns it: a deleted file's inode number is otherwise reused at once
// (Linux), and the replacement would pass for the placeholder.  It must also still be empty.
// The move itself (#1288): on macOS and Linux the work and the placeholder change places in one atomic step (renamex_np RENAME_SWAP,
// renameat2 RENAME_EXCHANGE), and what then sits under the work name is checked: if it is not the placeholder, something replaced it in the
// instant after the check, so the two are changed back and the job fails with the other file untouched.  Nothing is ever renamed over a
// name whose content has not been seen.  Elsewhere (Windows, a filesystem without the exchange) that instant between the identity check
// and a plain rename remains.
class OutputClaim {
public:
    OutputClaim(std::string finalPathUtf8, bool images) : final_(std::move(finalPathUtf8)), images_(images) {}
    ~OutputClaim();
    OutputClaim(const OutputClaim&) = delete;
    OutputClaim& operator=(const OutputClaim&) = delete;
    bool claim(std::string& err);
    bool owned() const { return owned_; }
    const std::string& workPath() const { return work_; }
    // `beforeMove` (tests only) runs between the identity check and the move, where another process could act.
    bool publish(std::string& err, const std::function<void()>& beforeMove = {});
    bool publishedAtomically() const { return atomic_; }   // the last publish() used the atomic exchange
    void discard();

private:
    std::string final_, work_;
    bool images_;
    bool owned_ = false;
    bool atomic_ = false;
    unsigned long long idA_ = 0, idB_ = 0;   // the placeholder's identity
    int hold_ = -1;   // POSIX: the placeholder held open while it is ours, so its inode number cannot be given to a file that replaces it
};

// A job that makes `output` from `input` with `preset`: inspects the input, resolves the encoder, runs ffmpeg with buildExportArgs
// and follows its -progress report.  Never writes over an existing file: it creates the output itself (exclusively, so a file that
// appears first makes the job fail and is left alone) and ffmpeg then writes onto that placeholder.  A failed or cancelled job removes what it wrote: the input
// still exists, so unlike a live recording nothing is lost, and a half-written file would look like a result.
// `afterClaim` (tests only) runs right after the output is claimed: a test that throws from it checks that an exception leaves nothing behind.
std::unique_ptr<ExportJob> makeFfmpegExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, const Preset& preset, const std::string& input, const std::string& output,
                                               std::function<void()> afterClaim = {});

}  // namespace vj::rec
