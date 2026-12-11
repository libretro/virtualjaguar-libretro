// BusyStatus (busy_status.h): what a slow open / close / save is doing, its step times and its cancel request.
// No SDL, no core.
//
//   vj_busy_status_test
#include "busy_status.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

using vj::BusyStatus;

namespace {

int g_fail = 0;
#define CHECK(c, ...)                                        \
    do {                                                     \
        if (!(c)) {                                          \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
            g_fail++;                                        \
        }                                                    \
    } while (0)

bool about(double a, double b) { return a > b - 1e-9 && a < b + 1e-9; }

void testIdle() {
    BusyStatus s;
    CHECK(!s.active(), "idle at first");
    CHECK(!s.view().active, "no view while idle");
    CHECK(!s.requestCancel(), "nothing to cancel");
    CHECK(!s.cancelRequested(), "no cancel while idle");
    s.stage("ignored");
    CHECK(!s.active(), "a step outside an operation does nothing");
    CHECK(!s.end(), "an end without a begin does nothing");
}

void testStepsAndReport() {
    double t = 100.0;
    BusyStatus s([&t] { return t; });
    CHECK(s.begin("Opening Tempest 2000", true), "opened");
    BusyStatus::View v = s.view();
    CHECK(v.active && v.what == "Opening Tempest 2000", "the view names the operation");
    CHECK(v.stage == "waiting for the emulation thread" && v.stageCancellable, "it starts by waiting, cancellable");
    t += 0.02;
    s.stage("reading the game file", true);
    t += 3.5;
    v = s.view();
    CHECK(v.stage == "reading the game file" && about(v.stageSeconds, 3.5) && about(v.seconds, 3.52), "step and total times");
    s.stage("starting the game");
    CHECK(!s.view().stageCancellable, "a step is not cancellable unless it says so");
    t += 0.5;
    BusyStatus::Report r;
    CHECK(s.end(&r), "closed");
    CHECK(!s.active(), "idle again");
    CHECK(r.what == "Opening Tempest 2000" && about(r.seconds, 4.02) && !r.cancelled, "the report's totals");
    CHECK(r.steps.size() == 3, "three steps, got %zu", r.steps.size());
    CHECK(r.slowest() && r.slowest()->name == "reading the game file", "the slowest step");
    const std::string line = r.line();
    CHECK(line == "Opening Tempest 2000 took 4.0 s: reading the game file 3.5 s, starting the game 0.5 s",
          "the line leaves out steps under 50 ms: '%s'", line.c_str());
}

void testNestingAndCancel() {
    double t = 0;
    BusyStatus s([&t] { return t; });
    s.begin("Switching to Doom", true);
    CHECK(!s.begin("Saving the state", false), "a begin inside an operation does not open another");
    CHECK(s.view().what == "Switching to Doom" && s.view().canCancel, "the outer operation stays");
    s.stage("saving where the game was");
    BusyStatus::Report inner;
    CHECK(!s.end(&inner) && inner.what.empty(), "the inner end closes nothing");
    CHECK(s.active(), "still running");
    t += 1.0;
    CHECK(s.requestCancel(), "cancel taken");
    t += 2.0;
    CHECK(s.cancelRequested(), "seen by the worker");
    CHECK(about(s.view().cancelSeconds, 2.0), "how long ago");
    CHECK(s.requestCancel() && about(s.view().cancelSeconds, 2.0), "a second request does not restart the clock");
    BusyStatus::Report r;
    CHECK(s.end(&r) && r.cancelled, "the report says cancelled");
    CHECK(r.line().find("(cancelled)") != std::string::npos, "and so does its line");
    s.begin("Opening Doom", true);
    CHECK(!s.cancelRequested(), "a cancel does not leak into the next operation");
    s.end();
    s.begin("Saving the state", false);
    CHECK(!s.requestCancel() && !s.cancelRequested(), "an operation that takes no cancel refuses one");
    s.end();
    // A cancel that came too late: the operation did all of its work, so the report does not call it cancelled.
    s.begin("Opening Doom", true);
    s.requestCancel();
    s.completed();
    BusyStatus::Report done;
    CHECK(s.end(&done) && !done.cancelled, "completed despite a cancel: not reported as cancelled");
    s.begin("Opening Doom", true);
    s.requestCancel();
    CHECK(s.end(&done) && done.cancelled, "completed() does not carry over to the next operation");
}

void testScope() {
    BusyStatus s;
    int reports = 0;
    {
        BusyStatus::Scope outer(s, "Closing Doom", true, [&](const BusyStatus::Report& r) {
            reports++;
            CHECK(r.what == "Closing Doom", "the outer scope reports");
        });
        {
            BusyStatus::Scope inner(s, "Saving the state", false, [&](const BusyStatus::Report&) { reports += 100; });
        }
        CHECK(s.active(), "the inner scope leaves the operation open");
    }
    CHECK(reports == 1 && !s.active(), "one report, from the scope that opened it (%d)", reports);
}

void testTwoThreads() {
    BusyStatus s;
    s.begin("Opening", true);
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        for (int i = 0; !stop.load(); i++) {
            s.stage(i & 1 ? "reading the game file" : "starting the game", (i & 1) != 0);
            if (s.cancelRequested()) break;
        }
    });
    for (int i = 0; i < 2000; i++) {
        const BusyStatus::View v = s.view();
        CHECK(v.active && !v.stage.empty(), "a whole view at every read");
    }
    s.requestCancel();
    worker.join();
    stop.store(true);
    BusyStatus::Report r;
    CHECK(s.end(&r) && r.cancelled && !r.steps.empty(), "ended, cancelled, with steps");
}

}  // namespace

int main() {
    testIdle();
    testStepsAndReport();
    testNestingAndCancel();
    testScope();
    testTwoThreads();
    if (g_fail) {
        std::printf("FAIL %d check(s)\n", g_fail);
        return 1;
    }
    std::printf("PASS busy_status\n");
    return 0;
}
