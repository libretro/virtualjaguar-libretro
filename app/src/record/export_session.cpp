#include "record/export_session.h"

#include <system_error>
#include <utility>

#include "record/export_job_shader.h"

namespace vj::rec {

ExportSession::ExportSession(const FfmpegHandle::Config& cfg, const FfmpegInfo& seed) : ff_(std::make_shared<FfmpegHandle>(cfg, seed)) {}

ExportSession::~ExportSession()
{
    stop_.store(true);    // the probe thread's child processes end at once
    queue_.cancelAll();   // (the queue's own destructor would too: this lets the worker stop while the probe thread is joined)
    if (probe_.joinable()) probe_.join();
}

std::vector<PlannedJob> ExportSession::start(const ExportRequest& request)
{
    ExportRequest req = request;
    for (const JobView& v : queue_.snapshot())   // a second batch started while the first still waits must not plan the first's names
        if (v.state == JobState::Queued || v.state == JobState::Running) req.taken.push_back(v.info.output);
    std::vector<PlannedJob> plan = planExport(req);
    for (const PlannedJob& j : plan) {
        JobInfo info;
        info.input = j.input;
        info.output = j.output;
        if (j.shaderPath.empty()) {
            info.preset = j.preset.name;
            queue_.add(makeFfmpegExportJob(ff_, j.preset, j.input, j.output), info);
        } else {
            ShaderJobSpec spec;
            spec.preset = j.preset;
            spec.input = j.input;
            spec.output = j.output;
            spec.shaderPath = j.shaderPath;
            spec.shaderName = j.shaderName;
            spec.size = j.shaderSize;
            info.preset = j.shaderName + " + " + j.preset.name;
            queue_.add(makeShaderExportJob(ff_, shaderHost_, spec), info);
        }
    }
    return plan;
}

bool ExportSession::configure(const FfmpegHandle::Config& cfg)
{
    if (!ff_->configure(cfg)) return false;
    probeAsync();
    return true;
}

void ExportSession::recheck()
{
    ff_->forget();
    probeAsync();
}

void ExportSession::probeAsync()
{
    {
        std::lock_guard<std::mutex> lk(probeStateMu_);
        if (probing_.load()) {   // one is running: it looks once more when it ends (the setting or the demand may have changed since it began)
            again_ = true;
            return;
        }
        probing_.store(true);
        again_ = false;
    }
    if (probe_.joinable()) probe_.join();   // an earlier probe that has finished
    try {
        probe_ = std::thread([this] {
            for (;;) {
                std::string err;
                ff_->ensureProbed(err, &stop_);   // the answer is in snapshot(); a failure shows as the job's own error
                std::lock_guard<std::mutex> lk(probeStateMu_);
                if (!again_ || stop_.load()) {
                    probing_.store(false);
                    return;
                }
                again_ = false;
            }
        });
    } catch (const std::system_error&) {
        std::lock_guard<std::mutex> lk(probeStateMu_);
        probing_.store(false);
    }
}

}  // namespace vj::rec
