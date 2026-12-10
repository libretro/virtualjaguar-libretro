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
    // ensureProbed() and then the encoder `wanted` ("auto-h264", "libx265", ...) resolved to a concrete one, testing the hardware
    // candidates on the way (up to 10 s each, once).  `cancel` is checked between tests.
    // `vaapiDevice` is the render node the arguments of a VAAPI encoder name ("" for any other encoder or the default).
    bool resolve(const std::string& wanted, const std::atomic<bool>& cancel, std::string& path, std::string& encoder, std::string& vaapiDevice, std::string& err);
    FfmpegInfo snapshot() const;   // what is known so far; an empty path = not probed

private:
    mutable std::mutex mu_;        // cfg_, info_, generation_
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

// A job that makes `output` from `input` with `preset`: inspects the input, resolves the encoder, runs ffmpeg with buildExportArgs
// and follows its -progress report.  Never writes over an existing file: it creates the output itself (exclusively, so a file that
// appears first makes the job fail and is left alone) and ffmpeg then writes onto that placeholder.  A failed or cancelled job removes what it wrote: the input
// still exists, so unlike a live recording nothing is lost, and a half-written file would look like a result.
// `afterClaim` (tests only) runs right after the output is claimed: a test that throws from it checks that an exception leaves nothing behind.
std::unique_ptr<ExportJob> makeFfmpegExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, const Preset& preset, const std::string& input, const std::string& output,
                                               std::function<void()> afterClaim = {});

}  // namespace vj::rec
