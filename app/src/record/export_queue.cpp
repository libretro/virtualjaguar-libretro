#include "record/export_queue.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <system_error>
#include <utility>

namespace vj::rec {

struct ExportQueue::Rec : JobControl {
    int id = 0;
    JobInfo info;
    std::unique_ptr<ExportJob> job;
    JobState state = JobState::Queued;   // under the queue's mutex
    std::string error, detail;           // ditto
    std::atomic<double> progress{0};
    std::atomic<bool> cancelFlag_{false};

    bool cancelled() const override { return cancelFlag_.load(); }
    const std::atomic<bool>& cancelFlag() const override { return cancelFlag_; }
    void setProgress(double f) override { progress.store(f < 0 ? -1.0 : f > 1 ? 1.0 : f); }
};

ExportQueue::ExportQueue() {}

ExportQueue::~ExportQueue()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        cancelAllLocked();
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

int ExportQueue::add(std::unique_ptr<ExportJob> job, const JobInfo& info)
{
    std::unique_ptr<Rec> r(new Rec);
    r->info = info;
    r->job = std::move(job);
    std::lock_guard<std::mutex> lk(mu_);
    r->id = nextId_++;
    const int id = r->id;
    bool ok = true;
    if (!worker_.joinable()) {
        try {
            worker_ = std::thread([this] { workerMain(); });
        } catch (const std::system_error&) {
            ok = false;
        }
    }
    if (!ok) {
        r->state = JobState::Failed;
        r->error = "Could not start the worker thread";
    }
    jobs_.push_back(std::move(r));
    wake_.notify_one();
    return id;
}

std::vector<JobView> ExportQueue::snapshot() const
{
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<JobView> out;
    out.reserve(jobs_.size());
    for (const auto& r : jobs_) {
        JobView v;
        v.id = r->id;
        v.info = r->info;
        v.state = r->state;
        v.progress = r->state == JobState::Done ? 1.0 : r->state == JobState::Running ? r->progress.load() : 0.0;
        v.error = r->error;
        v.detail = r->detail;
        out.push_back(std::move(v));
    }
    return out;
}

bool ExportQueue::cancel(int id)
{
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& r : jobs_) {
        if (r->id != id) continue;
        if (r->state == JobState::Queued) {
            r->state = JobState::Cancelled;
            r->error = "Cancelled";
            idle_.notify_all();
            return true;
        }
        if (r->state == JobState::Running) {
            r->cancelFlag_.store(true);
            return true;
        }
        return false;
    }
    return false;
}

void ExportQueue::cancelAllLocked()
{
    for (auto& r : jobs_) {
        if (r->state == JobState::Queued) {
            r->state = JobState::Cancelled;
            r->error = "Cancelled";
        } else if (r->state == JobState::Running) {
            r->cancelFlag_.store(true);
        }
    }
    idle_.notify_all();
}

void ExportQueue::cancelAll()
{
    std::lock_guard<std::mutex> lk(mu_);
    cancelAllLocked();
}

size_t ExportQueue::clearFinished()
{
    std::lock_guard<std::mutex> lk(mu_);
    const size_t before = jobs_.size();
    jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(),
                               [](const std::unique_ptr<Rec>& r) { return r->state != JobState::Queued && r->state != JobState::Running; }),
                jobs_.end());
    return before - jobs_.size();
}

bool ExportQueue::busyLocked() const
{
    for (const auto& r : jobs_)
        if (r->state == JobState::Queued || r->state == JobState::Running) return true;
    return false;
}

bool ExportQueue::busy() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return busyLocked();
}

bool ExportQueue::waitIdle(int timeoutMs)
{
    std::unique_lock<std::mutex> lk(mu_);
    if (timeoutMs < 0) {
        idle_.wait(lk, [this] { return !busyLocked(); });
        return true;
    }
    return idle_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return !busyLocked(); });
}

void ExportQueue::workerMain()
{
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        Rec* next = nullptr;
        wake_.wait(lk, [&] {
            if (stop_) return true;
            for (auto& r : jobs_)
                if (r->state == JobState::Queued) {
                    next = r.get();
                    return true;
                }
            return false;
        });
        if (stop_) return;   // (every queued job was cancelled with it)
        // `next` stays valid while it runs: clearFinished() leaves Queued and Running jobs alone.
        next->state = JobState::Running;
        next->progress.store(0);
        lk.unlock();
        CloseResult res;
        try {
            res = next->job->run(*next);
        } catch (const std::exception& e) {
            res.ok = false;
            res.error = std::string("The export stopped unexpectedly: ") + e.what();
        } catch (...) {
            res.ok = false;
            res.error = "The export stopped unexpectedly";
        }
        lk.lock();
        if (res.ok) {
            next->state = JobState::Done;
        } else if (next->cancelFlag_.load()) {
            next->state = JobState::Cancelled;
            res.error = "Cancelled";
        } else {
            next->state = JobState::Failed;
        }
        next->error = res.ok ? std::string() : res.error;
        next->detail = res.detail;
        next->job.reset();   // the job's resources (its ffmpeg handle) go when it is over
        idle_.notify_all();
    }
}

}  // namespace vj::rec
