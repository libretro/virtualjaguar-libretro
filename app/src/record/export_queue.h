// The batch-export job queue (#1273).  Separate from the live Recorder: it has its own worker thread, never touches the emulator or
// its hooks, and runs while a game plays or records.
//
// A job is an abstract unit of work (ExportJob): it runs on the queue's one worker thread, reports progress, watches for a cancel, and
// returns a result.  The ffmpeg re-encode (export_job_ffmpeg.h) is the first kind; applying a shader chain to a recording (#1274) is
// another, which only has to implement ExportJob.
//
// Threads: add(), snapshot(), cancel(), cancelAll(), clearFinished() and busy() may be called from any thread.  Jobs run one at a time,
// in the order added.  ~ExportQueue cancels every job and joins the worker: it returns as soon as the running job has seen its cancel
// flag, so a quit never waits for an encode to finish.  A job must therefore poll the flag often (the ffmpeg job every 50 ms, and its helper
// processes -- the input inspection, the probe, a hardware-encoder test -- end when it is set).
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "record/record_types.h"

namespace vj::rec {

enum class JobState { Queued, Running, Done, Failed, Cancelled };

// What a job sees of the queue while it runs.
class JobControl {
public:
    virtual ~JobControl() = default;
    virtual bool cancelled() const = 0;
    virtual const std::atomic<bool>& cancelFlag() const = 0;   // for APIs that poll a flag (runCapture)
    virtual void setProgress(double fraction) = 0;             // 0..1; a negative value = not known
};

class ExportJob {
public:
    virtual ~ExportJob() = default;
    // Runs to the end on the worker thread.  Returns ok, or ok = false with a one-sentence `error` and, optionally, `detail` (the
    // encoder's last words).  Once ctl.cancelled() the job stops promptly, removes what it wrote, and returns ok = false.
    // A job that throws is a Failed job with the exception's text.
    virtual CloseResult run(JobControl& ctl) = 0;
};

// What the screen says about a job; fixed when it is added.
struct JobInfo {
    std::string input;    // the file it reads
    std::string preset;   // what it makes of it (the preset's name)
    std::string output;   // the file or folder it writes
};

struct JobView {
    int id = 0;
    JobInfo info;
    JobState state = JobState::Queued;
    double progress = 0;       // 0..1 while Running; 1 when Done; negative = running with no known end
    std::string error, detail; // Failed (and Cancelled: "Cancelled"): why, and the encoder's last words
};

class ExportQueue {
public:
    ExportQueue();
    ~ExportQueue();
    ExportQueue(const ExportQueue&) = delete;
    ExportQueue& operator=(const ExportQueue&) = delete;

    // Appends a job; returns its id (ids are never reused).  The worker thread starts with the first job; if it cannot, the job is
    // Failed at once ("could not start the worker thread").
    int add(std::unique_ptr<ExportJob> job, const JobInfo& info);
    std::vector<JobView> snapshot() const;   // in the order added
    bool cancel(int id);                     // false: no such job, or already finished.  A queued job is Cancelled at once; the running one when it stops
    void cancelAll();
    size_t clearFinished();                  // forgets Done / Failed / Cancelled jobs; returns how many
    bool busy() const;                       // a job is Queued or Running
    // Waits until nothing is Queued or Running; true then.  A negative timeout waits forever.
    bool waitIdle(int timeoutMs);

private:
    struct Rec;
    void workerMain();
    void cancelAllLocked();
    bool busyLocked() const;

    mutable std::mutex mu_;
    std::condition_variable wake_;   // the worker: a job was added, or stop
    std::condition_variable idle_;   // waitIdle: a job finished
    std::deque<std::unique_ptr<Rec>> jobs_;
    int nextId_ = 1;
    bool stop_ = false;
    std::thread worker_;
};

}  // namespace vj::rec
