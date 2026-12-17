// One batch-export session (#1273): the queue, the ffmpeg it uses, and turning a request into jobs.  No window, no ImGui: the export
// window (export_ui.cpp) and the --export command line both drive this, and the tests do.
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "record/export_job_ffmpeg.h"
#include "record/export_plan.h"
#include "record/export_queue.h"
#include "record/shader_lane.h"

namespace vj::rec {

class ExportSession {
public:
    ExportSession(const FfmpegHandle::Config& cfg, const FfmpegInfo& seed = FfmpegInfo());
    ~ExportSession();   // cancels every job, joins the probe thread and the worker
    ExportSession(const ExportSession&) = delete;
    ExportSession& operator=(const ExportSession&) = delete;

    // Plans the request (planExport; the outputs of jobs still queued or running count as taken) and queues one ffmpeg job per planned output.  Returns the plan, which is also what the table
    // will show.  Never blocks.
    std::vector<PlannedJob> start(const ExportRequest& req);

    // Where shader jobs (#1274) get their GL (the app's ExportShaderHost; nullptr = none: a shader job then fails at once, as in a headless run).
    // Set it before start(); it must outlive the session.
    void setShaderHost(ShaderLaneHost* host) { shaderHost_ = host; }

    ExportQueue& queue() { return queue_; }
    const ExportQueue& queue() const { return queue_; }
    std::shared_ptr<FfmpegHandle> ffmpeg() const { return ff_; }

    // Finds and probes ffmpeg on a helper thread, so the window can tell which presets will work.  probing() is true meanwhile; a call while one runs makes it look once more when it ends (the setting may have changed meanwhile), and a call after one ended looks again (Check again).
    void probeAsync();
    bool probing() const { return probing_.load(); }
    // Follow the setting: when `cfg` differs from the one in use, forget the ffmpeg that was found and look again (on the probe thread).
    // Call it with the current setting whenever it may have changed (every frame is fine: it compares).  A job already running keeps its
    // ffmpeg; the next one uses the new.  True if it changed.
    bool configure(const FfmpegHandle::Config& cfg);
    // "Check again": forget what was found and look again with the setting in use.
    void recheck();

private:
    std::shared_ptr<FfmpegHandle> ff_;
    ShaderLaneHost* shaderHost_ = nullptr;
    std::atomic<bool> probing_{false}, stop_{false};   // stop_: the probe thread gives up (the destructor)
    std::thread probe_;
    std::mutex probeStateMu_;   // probing_ / again_ change together
    bool again_ = false;        // a probeAsync() came while one ran
    ExportQueue queue_;   // last: destroyed first, so no job outlives the handle's users
};

}  // namespace vj::rec
