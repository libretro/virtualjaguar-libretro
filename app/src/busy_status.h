// What the app is waiting for while the UI thread sits in a slow operation (opening, closing or switching a game, saving
// a state): the operation, the step it is on, how long each step took, and a cancel request.
//
// The UI thread begins and ends an operation (Scope) and reads view() for the overlay; whichever thread does the work
// names its steps with stage() and asks cancelRequested() at the points where stopping is safe.  Everything is behind
// one mutex: steps change a few times per operation, never per frame.
//
// No SDL, ImGui or core types: tests/busy_status_test.cpp drives it against a fake clock.
#pragma once

#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace vj {

class BusyStatus {
public:
    struct Step {
        std::string name;
        double seconds = 0;
    };
    // What an operation was, once it has ended.
    struct Report {
        std::string what;
        double seconds = 0;
        bool cancelled = false;        // a cancel was requested and the operation did not complete anyway
        std::vector<Step> steps;       // in order; a step named twice is listed twice
        const Step* slowest() const {
            const Step* s = nullptr;
            for (const Step& st : steps)
                if (!s || st.seconds > s->seconds) s = &st;
            return s;
        }
        // "Opening Tempest 2000 took 4.2 s: reading the file 3.9 s, starting the core 0.2 s" (steps under 50 ms left out).
        std::string line() const {
            char num[48];
            std::snprintf(num, sizeof num, " took %.1f s", seconds);
            std::string out = what + num;
            bool first = true;
            for (const Step& st : steps) {
                if (st.seconds < 0.05) continue;
                std::snprintf(num, sizeof num, " %.1f s", st.seconds);
                out += (first ? ": " : ", ") + st.name + num;
                first = false;
            }
            if (cancelled) out += " (cancelled)";
            return out;
        }
    };
    // The overlay's copy.
    struct View {
        bool active = false;
        std::string what;              // "Opening Tempest 2000"
        std::string stage;             // "reading the file"
        double seconds = 0;            // since the operation began
        double stageSeconds = 0;       // since this step began
        bool canCancel = false;        // the operation takes a cancel at all
        bool stageCancellable = false; // this step notices one soon (false: it is noticed when the step ends)
        bool cancelRequested = false;
        double cancelSeconds = 0;      // since the cancel was requested
    };

    using Clock = std::function<double()>;   // seconds, monotonic
    explicit BusyStatus(Clock clock = {}) : clock_(std::move(clock)) {}

    // Begins an operation; a begin() inside one (an auto-save inside a game switch) only deepens it.  True when this
    // call opened the operation.
    bool begin(const std::string& what, bool canCancel) {
        std::lock_guard<std::mutex> l(mu_);
        if (depth_++ > 0) return false;
        what_ = what;
        canCancel_ = canCancel;
        cancel_ = completed_ = false;
        steps_.clear();
        began_ = stageAt_ = now();
        stage_ = "waiting for the emulation thread";
        stageCancellable_ = true;   // nothing has started: a cancel takes effect at once
        return true;
    }
    // Ends the matching begin().  The report is filled only by the end() that closes the operation.
    bool end(Report* report = nullptr) {
        std::lock_guard<std::mutex> l(mu_);
        if (depth_ == 0 || --depth_ > 0) return false;
        closeStage();
        if (report) {
            report->what = what_;
            report->seconds = now() - began_;
            report->cancelled = cancel_ && !completed_;
            report->steps = steps_;
        }
        cancel_ = false;
        return true;
    }
    // The operation did all of its work (a cancel that came too late to stop it is then not reported as one).
    void completed() {
        std::lock_guard<std::mutex> l(mu_);
        if (depth_ > 0) completed_ = true;
    }
    // Any thread: the step that starts now.  Outside an operation it does nothing.
    void stage(const std::string& name, bool cancellable = false) {
        std::lock_guard<std::mutex> l(mu_);
        if (depth_ == 0) return;
        closeStage();
        stage_ = name;
        stageCancellable_ = cancellable;
        stageAt_ = now();
    }
    // UI thread.  False when nothing cancellable is running.
    bool requestCancel() {
        std::lock_guard<std::mutex> l(mu_);
        if (depth_ == 0 || !canCancel_) return false;
        if (!cancel_) {
            cancel_ = true;
            cancelAt_ = now();
        }
        return true;
    }
    bool cancelRequested() const {
        std::lock_guard<std::mutex> l(mu_);
        return depth_ > 0 && cancel_;
    }
    bool active() const {
        std::lock_guard<std::mutex> l(mu_);
        return depth_ > 0;
    }
    View view() const {
        std::lock_guard<std::mutex> l(mu_);
        View v;
        if (depth_ == 0) return v;
        const double t = now();
        v.active = true;
        v.what = what_;
        v.stage = stage_;
        v.seconds = t - began_;
        v.stageSeconds = t - stageAt_;
        v.canCancel = canCancel_;
        v.stageCancellable = stageCancellable_;
        v.cancelRequested = cancel_;
        v.cancelSeconds = cancel_ ? t - cancelAt_ : 0;
        return v;
    }

    // RAII for the UI thread: begin now, end (and hand the report to `done`) when the scope closes.
    class Scope {
    public:
        Scope(BusyStatus& s, const std::string& what, bool canCancel, std::function<void(const Report&)> done = {})
            : s_(s), done_(std::move(done)) {
            s_.begin(what, canCancel);
        }
        ~Scope() {
            Report r;
            if (s_.end(&r) && done_) done_(r);
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        BusyStatus& s_;
        std::function<void(const Report&)> done_;
    };

private:
    double now() const {
        if (clock_) return clock_();
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void closeStage() {   // under mu_
        if (stage_.empty()) return;
        steps_.push_back({stage_, now() - stageAt_});
        stage_.clear();
    }

    Clock clock_;
    mutable std::mutex mu_;
    unsigned depth_ = 0;
    std::string what_, stage_;
    bool canCancel_ = false, stageCancellable_ = false, cancel_ = false, completed_ = false;
    double began_ = 0, stageAt_ = 0, cancelAt_ = 0;
    std::vector<Step> steps_;
};

}  // namespace vj
