// Batch export (#1273): the input parser, the progress parser, job planning and output names, which presets a ffmpeg can run, the
// job table's text, the queue (order, progress, cancel, a quit while a job runs), the child's stdout pipe, the ffmpeg job against
// fake ffmpeg scripts, and the --export runner.  The fakes are #!/bin/sh scripts, so those parts are POSIX only (Windows skips them
// and runs the rest).  The real ffmpeg is in record_export_e2e.py.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "record/export_cli.h"
#include "record/export_job_ffmpeg.h"
#include "record/export_plan.h"
#include "record/export_queue.h"
#include "record/export_session.h"
#include "record/ffmpeg_inspect.h"
#include "record/path_utf8.h"
#include "record/proc.h"
#include "record/record_presets.h"
#include "record_test_dir.h"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/stat.h>
#endif

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

using namespace vj::rec;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

// How long a cancel, a kill or a destructor may take before a test calls it a hang.  The fake children would run 30 s on their own,
// so finishing inside this bound proves the cancel ended them; it is far above any scheduling delay of a loaded CI runner.
static const long kPromptMs = 15000;
static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::string fx(const char* name) { return slurp(std::string(VJ_TEST_FIXTURES) + "/record/" + name); }

static void touch(const fs::path& p, const std::string& body = "x")
{
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << body;
}

static const Preset& builtin(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no built-in named %s\n", name);
    std::exit(1);
}

static bool waitFor(const std::function<bool()>& pred, int ms)
{
    const auto t0 = Clock::now();
    while (!pred()) {
        if (msSince(t0) > ms) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// ---- the input parser ------------------------------------------------------------------------------------------------------------------
static void inputParser()
{
    InputInfo in;
    std::string err;
    CHECK(parseInputInfo(fx("inspect_ffv1_flac.txt"), in, err));
    CHECK(in.width == 320 && in.height == 240);
    CHECK(in.fps > 60.049 && in.fps < 60.051);
    CHECK(in.displayAspect > 1.3333 && in.displayAspect < 1.3334);   // DAR 4:3
    CHECK(in.durationSec > 1.99 && in.durationSec < 2.01);           // the container's, not the stream metadata's DURATION
    CHECK(in.hasAudio);
    CHECK(in.videoCodec == "ffv1");

    CHECK(parseInputInfo(fx("inspect_h264_aac_mp4.txt"), in, err));
    CHECK(in.width == 1920 && in.height == 1080);   // not the 0x31637661 of the codec tag
    CHECK(in.fps > 59.93 && in.fps < 59.95);
    CHECK(in.displayAspect > 1.777 && in.displayAspect < 1.778);   // "[SAR 1:1 DAR 16:9]"
    CHECK(in.durationSec > 3723.4 && in.durationSec < 3723.6);
    CHECK(in.hasAudio && in.videoCodec == "h264");

    CHECK(parseInputInfo(fx("inspect_video_only.txt"), in, err));
    CHECK(in.width == 200 && in.height == 100 && !in.hasAudio);
    CHECK(in.durationSec == 0);          // "N/A": progress has no end
    CHECK(in.displayAspect == 0);        // none stated

    // A quarter turn in the display matrix (or the older rotate tag): ffmpeg turns the picture upright, so size and shape are the turned ones.
    for (const char* f : {"inspect_rotated_90.txt", "inspect_rotated_neg90.txt", "inspect_rotate_tag.txt"}) {
        CHECK(parseInputInfo(fx(f), in, err));
        CHECK(in.rotated && in.width == 360 && in.height == 640);
        CHECK(in.displayAspect > 0.5624 && in.displayAspect < 0.5626);   // 9:16, not the stored 16:9
        CHECK(in.fps > 24.9 && in.fps < 25.1 && in.hasAudio);
    }
    CHECK(parseInputInfo(fx("inspect_rotated_180.txt"), in, err));   // upside down: the same size
    CHECK(!in.rotated && in.width == 640 && in.height == 360 && in.displayAspect > 1.77 && in.displayAspect < 1.78);
    CHECK(parseInputInfo(fx("inspect_h264_aac_mp4.txt"), in, err) && !in.rotated);
    {   // the audio stream's own metadata is not the picture's
        const std::string t = "Input #0, mov, from 'a.mp4':\n  Duration: 00:00:01.00, start: 0.000000, bitrate: 1 kb/s\n"
                              "  Stream #0:0: Video: h264, yuv420p, 640x360, 25 fps\n  Stream #0:1: Audio: aac, 44100 Hz\n    Metadata:\n      rotate          : 90\n";
        CHECK(parseInputInfo(t, in, err) && !in.rotated && in.width == 640);
    }

    CHECK(!parseInputInfo(fx("inspect_audio_only.txt"), in, err));
    CHECK(err == "The file has no video stream");
    CHECK(!parseInputInfo(fx("inspect_cover_art.txt"), in, err));   // an attached picture is not a video
    CHECK(err == "The file has no video stream");
    CHECK(!parseInputInfo(fx("inspect_missing.txt"), in, err));
    CHECK(err.find("nofile.mkv: No such file or directory") != std::string::npos);
    CHECK(!parseInputInfo("", in, err));
    CHECK(!err.empty());
}

static void progressParser()
{
    ProgressParser p;
    CHECK(p.outTimeUs() < 0 && !p.ended() && p.fraction(2.0) < 0);
    p.feed("frame=1\nout_time_us=N/A\nprogress=continue\n");
    CHECK(p.outTimeUs() < 0);   // before the first frame ffmpeg says N/A
    p.feed("out_time_");   // a line split across two reads
    p.feed("us=500000\nprogress=cont");
    CHECK(p.outTimeUs() == 500000);
    CHECK(p.fraction(2.0) > 0.249 && p.fraction(2.0) < 0.251);
    CHECK(p.fraction(0) < 0 && p.fraction(-1) < 0);   // an unknown duration: no fraction
    p.feed("inue\nout_time_us=3000000\nprogress=continue\n");
    CHECK(p.fraction(2.0) > 0.98 && p.fraction(2.0) < 1.0);   // past the end by rounding: held below 1 until the end is reported
    CHECK(!p.ended());
    p.feed("out_time_us=2000000\nprogress=end\n");
    CHECK(p.ended() && p.fraction(2.0) == 1.0);
    ProgressParser q;   // CRLF, as a Windows ffmpeg writes
    q.feed("out_time_ms=1000000\r\nprogress=continue\r\n");
    CHECK(q.outTimeUs() == 1000000);
}

// ---- planning --------------------------------------------------------------------------------------------------------------------------
static std::string leaf(const std::string& p) { return fileNameOf(p); }

static void planning()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "plan");
    const Preset& share = builtin("Share (H.264 MP4)");
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    const Preset& images = builtin("Image sequence (PNG + FLAC)");
    const std::string in1 = pathToUtf8(d / "in" / "Clip One.mkv"), in2 = pathToUtf8(d / "in" / "Two.mkv");
    touch(d / "in" / "Clip One.mkv");
    touch(d / "in" / "Two.mkv");
    const std::string out = pathToUtf8(d / "out");

    ExportRequest r;
    r.inputs = {in1, in2, in1};   // a repeat counts once
    r.presets = {share, lossless, share};
    r.folder = out;
    std::vector<PlannedJob> plan = planExport(r);
    CHECK(plan.size() == 4);
    if (plan.size() == 4) {   // input by input, presets in the order given
        CHECK(plan[0].input == in1 && plan[0].preset.name == share.name);
        CHECK(plan[1].input == in1 && plan[1].preset.name == lossless.name);
        CHECK(plan[2].input == in2 && plan[2].preset.name == share.name);
        CHECK(leaf(plan[0].output) == "Clip One Share (H.264 MP4).mp4");
        CHECK(leaf(plan[1].output) == "Clip One Lossless (FFV1 + FLAC, MKV).mkv");
        CHECK(leaf(plan[3].output) == "Two Lossless (FFV1 + FLAC, MKV).mkv");
        CHECK(fs::path(pathFromUtf8(plan[0].output)).parent_path() == fs::path(pathFromUtf8(out)));
    }

    // Never over an existing file: " (2)", then " (3)".
    touch(d / "out" / "Clip One Share (H.264 MP4).mp4");
    plan = planExport(r);
    CHECK(plan.size() == 4 && leaf(plan[0].output) == "Clip One Share (H.264 MP4) (2).mp4");
    touch(d / "out" / "Clip One Share (H.264 MP4) (2).mp4");
    plan = planExport(r);
    CHECK(plan.size() == 4 && leaf(plan[0].output) == "Clip One Share (H.264 MP4) (3).mp4");

    // The same stem from two folders into one: the second is numbered, even though nothing was written yet.  Case does not tell
    // two outputs apart (a case-folding disk would make them one file).
    touch(d / "in2" / "Two.mkv");
    touch(d / "in3" / "two.mkv");
    ExportRequest s;
    s.inputs = {pathToUtf8(d / "in2" / "Two.mkv"), pathToUtf8(d / "in3" / "two.mkv")};
    s.presets = {lossless};
    s.folder = pathToUtf8(d / "fresh");
    plan = planExport(s);
    CHECK(plan.size() == 2 && leaf(plan[0].output) == "Two Lossless (FFV1 + FLAC, MKV).mkv" && leaf(plan[1].output) == "two Lossless (FFV1 + FLAC, MKV) (2).mkv");

    // An output is never an input: this input is called what the first output would be.
    touch(d / "same" / "Take.mkv");
    touch(d / "same" / "Take Lossless (FFV1 + FLAC, MKV).mkv");
    ExportRequest t;
    t.inputs = {pathToUtf8(d / "same" / "Take.mkv"), pathToUtf8(d / "same" / "Take Lossless (FFV1 + FLAC, MKV).mkv")};
    t.presets = {lossless};   // folder "" = beside each input
    plan = planExport(t);
    CHECK(plan.size() == 2);
    if (plan.size() == 2) {
        CHECK(leaf(plan[0].output) == "Take Lossless (FFV1 + FLAC, MKV) (2).mkv");
        CHECK(fs::path(pathFromUtf8(plan[0].output)).parent_path() == d / "same");
        CHECK(plan[1].output != t.inputs[0] && plan[1].output != t.inputs[1] && plan[0].output != plan[1].output);
    }
    // The input and the preset write the same file when the preset's name is empty of anything: a lone input is still never its own output.
    Preset odd = lossless;
    odd.name = "";   // safeFileStem gives "Virtual Jaguar"
    ExportRequest u;
    u.inputs = {pathToUtf8(d / "same" / "Take.mkv")};
    u.presets = {odd};
    plan = planExport(u);
    CHECK(plan.size() == 1 && plan[0].output != u.inputs[0]);

    // Outputs of jobs queued earlier that are not on disk yet are taken too.
    ExportRequest again = r;
    again.taken = {pathToUtf8(d / "out" / "Two Share (H.264 MP4).mp4")};
    std::vector<PlannedJob> second = planExport(again);
    bool sawTwo = false;
    for (const PlannedJob& j : second)
        if (j.input == in2 && j.preset.name == share.name) {
            sawTwo = true;
            CHECK(leaf(j.output) == "Two Share (H.264 MP4) (2).mp4");
        }
    CHECK(sawTwo);

    // An image sequence is a folder with no extension; the number goes at the end.
    ExportRequest v;
    v.inputs = {in2};
    v.presets = {images};
    v.folder = out;
    plan = planExport(v);
    CHECK(plan.size() == 1 && leaf(plan[0].output) == "Two Image sequence (PNG + FLAC)");
    fs::create_directories(d / "out" / "Two Image sequence (PNG + FLAC)");
    plan = planExport(v);
    CHECK(plan.size() == 1 && leaf(plan[0].output) == "Two Image sequence (PNG + FLAC) (2)");

    // Names with characters a file system refuses are cleaned.
    Preset bad = lossless;
    bad.name = "a/b:c*d";
    ExportRequest w;
    w.inputs = {in2};
    w.presets = {bad};
    w.folder = out;
    plan = planExport(w);
    CHECK(plan.size() == 1 && leaf(plan[0].output) == "Two abcd.mkv");
    CHECK(planExport(ExportRequest()).empty());
}

static void selection()
{
    ExportSelection sel;
    sel.files = {"/a/one.mkv", "/a/two.mkv"};
    sel.presets = builtinPresets();
    sel.presets.back().name = "Image sequence (PNG + FLAC)";
    sel.ticked = {"Lossless (FFV1 + FLAC, MKV)", "Share (H.264 MP4)", "A preset that was deleted"};
    sel.defaultFolder = "/videos/Virtual Jaguar/";
    ExportRequest r = requestFromSelection(sel);
    CHECK(r.inputs == sel.files);
    CHECK(r.presets.size() == 2 && r.presets[0].name == "Share (H.264 MP4)" && r.presets[1].name == "Lossless (FFV1 + FLAC, MKV)");   // the store's order
    CHECK(r.folder == "/videos/Virtual Jaguar/");                                  // a blank box: the default
    sel.folderText = "  ";
    CHECK(requestFromSelection(sel).folder == "/videos/Virtual Jaguar/");
    sel.folderText = "  /my/exports \t";
    CHECK(requestFromSelection(sel).folder == "/my/exports");
    // A preset this ffmpeg cannot run is still in the request: its job fails with the reason, it is not dropped.
    sel.ticked = {"Small (AV1 + Opus, MKV)"};
    CHECK(requestFromSelection(sel).presets.size() == 1);
    sel.ticked.clear();
    CHECK(requestFromSelection(sel).presets.empty());
}

// The VAAPI node an export names is the resolved encoder's own (a machine with two GPUs may pass on different ones).
static void vaapiNodePerEncoder()
{
    FfmpegInfo seed;
    seed.path = "/x/ffmpeg";
    seed.version.known = true;
    seed.version.major = 7;
    seed.encoders = {"h264_vaapi", "hevc_vaapi", "libx264"};
    seed.hw["h264_vaapi"] = {HwState::Usable, std::string()};
    seed.hw["hevc_vaapi"] = {HwState::Usable, std::string()};
    seed.vaapiDevice = "/dev/dri/renderD128";
    seed.vaapiNodes["h264_vaapi"] = "/dev/dri/renderD129";
    FfmpegHandle h{FfmpegHandle::Config(), seed};
    const std::atomic<bool> cancel{false};
    std::string path, enc, node, err;
    CHECK(h.resolve("h264_vaapi", cancel, path, enc, node, err) && enc == "h264_vaapi" && node == "/dev/dri/renderD129");
    CHECK(h.resolve("hevc_vaapi", cancel, path, enc, node, err) && enc == "hevc_vaapi" && node == "/dev/dri/renderD128");   // no node of its own: the first
    CHECK(h.snapshot().vaapiNodes.at("h264_vaapi") == "/dev/dri/renderD129");   // kept in the shared info
}

static void presetChoices()
{
    std::vector<Preset> all = builtinPresets();
    Preset broken = all[0];
    broken.name = "Broken";
    broken.quality = 99;
    all.push_back(broken);

    FfmpegInfo none;   // not probed: only the preset's own rules count
    std::vector<PresetChoice> c = exportPresetChoices(all, none);
    CHECK(c.size() == all.size());
    for (size_t i = 0; i + 1 < c.size(); ++i) CHECK(c[i].usable);
    CHECK(!c.back().usable && !c.back().why.empty() && c.back().name == "Broken");
    // The rules a preset read from the data folder is held to (record_flow's presetErrors) make it unusable here as well, with the reason.
    {
        std::vector<Preset> two = {all[0], all[0]};
        two[0].name = "Warp";
        two[0].speed = "warp";   // not a word x264 takes
        two[1].name = "Two lines";
        two[1].extraArgs = "-a\n-b";
        const std::vector<PresetChoice> bad = exportPresetChoices(two, none);
        CHECK(!bad[0].usable && bad[0].why.find("Encoder speed \"warp\"") != std::string::npos);
        CHECK(!bad[1].usable && bad[1].why == "Extra arguments go on one line.");
    }

    FfmpegInfo info;
    info.path = "/x/ffmpeg";
    info.encoders = {"libx264", "ffv1", "png", "flac"};   // no HEVC, ProRes or AV1
    c = exportPresetChoices(all, info);
    CHECK(c[0].usable);                                   // Share: libx264
    CHECK(!c[1].usable && c[1].why == "This ffmpeg has no HEVC encoder");
    CHECK(c[2].usable);                                   // Lossless
    CHECK(!c[3].usable && c[3].why == "This ffmpeg has no prores_ks encoder");
    CHECK(!c[4].usable && c[4].why == "This ffmpeg has no libsvtav1 encoder");
    CHECK(c[5].usable);                                   // images: png
    // A hardware encoder that failed its test is not usable either.
    info.encoders.insert("h264_nvenc");
    info.hw["h264_nvenc"] = {HwState::Unusable, "no device"};
    CHECK(exportPresetChoices(all, info)[0].usable);      // still libx264
    info.hw["libx264"] = {HwState::Unusable, "?"};        // (not a thing in practice: the rule is resolveEncoder's)
}

static void rowText()
{
    JobView v;
    v.info.input = "/a/b/Clip.mkv";
    v.info.preset = "Share (H.264 MP4)";
    v.info.output = "/o/Clip Share (H.264 MP4).mp4";
    CHECK(jobDescription(v) == "Clip.mkv  ->  Share (H.264 MP4)");
    CHECK(fileNameOf("C:\\x\\y.mp4") == "y.mp4" && fileNameOf("plain") == "plain");
    v.state = JobState::Queued;
    CHECK(jobStateText(v) == "Waiting" && !canReveal(v));
    v.state = JobState::Running;
    v.progress = 0.426;
    CHECK(jobStateText(v) == "Encoding 43%");
    v.progress = -1;
    CHECK(jobStateText(v) == "Encoding");
    v.state = JobState::Done;
    CHECK(jobStateText(v) == "Done" && canReveal(v) && revealTarget(v) == absoluteOperand(v.info.output));
    v.state = JobState::Failed;
    CHECK(jobStateText(v) == "Failed" && !canReveal(v));
    v.state = JobState::Cancelled;
    CHECK(jobStateText(v) == "Cancelled" && !canReveal(v));

    std::vector<JobView> jobs(5);
    CHECK(exportSummary({}).empty());
    jobs[0].state = JobState::Done;
    jobs[1].state = JobState::Done;
    jobs[2].state = JobState::Failed;
    jobs[3].state = JobState::Cancelled;
    jobs[4].state = JobState::Queued;
    CHECK(exportSummary(jobs) == "2 of 5 done, 1 failed, 1 cancelled");
}

// ---- the queue -------------------------------------------------------------------------------------------------------------------------
struct FakeJob : ExportJob {
    std::vector<int>* order = nullptr;
    std::mutex* orderMu = nullptr;
    int tag = 0;
    bool spin = false, boom = false, fail = false, progress = false;
    std::atomic<bool>* started = nullptr;
    CloseResult run(JobControl& ctl) override
    {
        if (order) {
            std::lock_guard<std::mutex> lk(*orderMu);
            order->push_back(tag);
        }
        if (started) started->store(true);
        if (boom) throw std::runtime_error("boom");
        if (progress) ctl.setProgress(0.5);
        while (spin && !ctl.cancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        CloseResult r;
        if (ctl.cancelled()) {
            r.ok = false;
            r.error = "stopped";
        } else if (fail) {
            r.ok = false;
            r.error = "no good";
            r.detail = "the last words";
        }
        return r;
    }
};

static JobInfo infoFor(int n)
{
    JobInfo i;
    i.input = "in" + std::to_string(n);
    i.preset = "p";
    i.output = "out" + std::to_string(n);
    return i;
}

static JobView byId(ExportQueue& q, int id)
{
    for (const JobView& v : q.snapshot())
        if (v.id == id) return v;
    return JobView();
}

static void queueBasics()
{
    std::vector<int> order;
    std::mutex om;
    ExportQueue q;
    auto mk = [&](int tag) {
        FakeJob* j = new FakeJob;
        j->order = &order;
        j->orderMu = &om;
        j->tag = tag;
        return j;
    };
    FakeJob* second = mk(2);
    second->fail = true;
    FakeJob* third = mk(3);
    third->boom = true;
    FakeJob* first = mk(1);
    first->progress = true;
    const int a = q.add(std::unique_ptr<ExportJob>(first), infoFor(1));
    const int b = q.add(std::unique_ptr<ExportJob>(second), infoFor(2));
    const int c = q.add(std::unique_ptr<ExportJob>(third), infoFor(3));
    CHECK(a != b && b != c && a != c);
    CHECK(q.waitIdle(10000));
    CHECK(!q.busy());
    CHECK((order == std::vector<int>{1, 2, 3}));   // one at a time, in the order added
    JobView va = byId(q, a), vb = byId(q, b), vc = byId(q, c);
    CHECK(va.state == JobState::Done && va.progress == 1.0 && va.error.empty());
    CHECK(va.info.input == "in1" && va.info.output == "out1");
    CHECK(vb.state == JobState::Failed && vb.error == "no good" && vb.detail == "the last words");
    CHECK(vc.state == JobState::Failed && vc.error.find("boom") != std::string::npos);   // a throwing job does not end the worker
    // The worker is still there for the next job; ids are not reused.
    const int d = q.add(std::unique_ptr<ExportJob>(mk(4)), infoFor(4));
    CHECK(d > c && q.waitIdle(10000) && byId(q, d).state == JobState::Done);
    CHECK(q.clearFinished() == 4);
    CHECK(q.snapshot().empty());
    CHECK(q.waitIdle(0));   // nothing to wait for
}

static void queueCancel()
{
    ExportQueue q;
    std::atomic<bool> started{false};
    FakeJob* running = new FakeJob;
    running->spin = true;
    running->started = &started;
    running->progress = true;
    FakeJob* waiting = new FakeJob;
    waiting->spin = true;
    FakeJob* last = new FakeJob;
    const int a = q.add(std::unique_ptr<ExportJob>(running), infoFor(1));
    const int b = q.add(std::unique_ptr<ExportJob>(waiting), infoFor(2));
    const int c = q.add(std::unique_ptr<ExportJob>(last), infoFor(3));
    CHECK(waitFor([&] { return started.load(); }, 5000));
    CHECK(waitFor([&] { return byId(q, a).progress == 0.5; }, 5000));
    CHECK(byId(q, a).state == JobState::Running && byId(q, b).state == JobState::Queued);
    CHECK(q.busy());
    CHECK(!q.waitIdle(50));   // still busy
    CHECK(q.cancel(b));       // a queued job: cancelled at once, never run
    CHECK(byId(q, b).state == JobState::Cancelled);
    CHECK(!q.cancel(b) && !q.cancel(9999));
    CHECK(q.cancel(a));       // the running one: when it sees the flag
    CHECK(waitFor([&] { return byId(q, a).state == JobState::Cancelled; }, 5000));
    CHECK(byId(q, a).error == "Cancelled");
    CHECK(q.waitIdle(10000));
    CHECK(byId(q, c).state == JobState::Done);   // the next job ran after the cancel

    // cancelAll: the running one and everything queued.
    started = false;
    FakeJob* r2 = new FakeJob;
    r2->spin = true;
    r2->started = &started;
    const int x = q.add(std::unique_ptr<ExportJob>(r2), infoFor(5));
    FakeJob* w2 = new FakeJob;
    const int y = q.add(std::unique_ptr<ExportJob>(w2), infoFor(6));
    CHECK(waitFor([&] { return started.load(); }, 5000));
    q.cancelAll();
    CHECK(q.waitIdle(10000));
    CHECK(byId(q, x).state == JobState::Cancelled && byId(q, y).state == JobState::Cancelled);
    CHECK(!q.cancel(x));   // finished jobs cannot be cancelled
}

static void queueDestructorIsPrompt()
{
    std::atomic<bool> started{false};
    const auto t0 = Clock::now();
    {
        ExportQueue q;
        FakeJob* j = new FakeJob;
        j->spin = true;   // would run forever
        j->started = &started;
        q.add(std::unique_ptr<ExportJob>(j), infoFor(1));
        q.add(std::unique_ptr<ExportJob>(new FakeJob), infoFor(2));
        CHECK(waitFor([&] { return started.load(); }, 5000));
    }   // a quit with an export running
    CHECK(msSince(t0) < kPromptMs);
}

// ---- the child's stdout, and a cancelled capture (POSIX shell) ------------------------------------------------------------------------------
#if !defined(_WIN32)
static void childStdout()
{
    Child c;
    std::string err;
    CHECK(c.spawnReading({"/bin/sh", "-c", "printf 'a=1\\nb=2\\n'; echo oops >&2; sleep 0.2; printf 'c=3\\n'"}, err));
    int code = -1;
    CHECK(c.wait(10000, code) && code == 0);
    const std::string out = c.takeStdout();
    CHECK(out == "a=1\nb=2\nc=3\n");
    CHECK(c.takeStdout().empty());   // taken once
    CHECK(c.stderrTail() == "oops");
    CHECK(!c.write("x", 1));   // no stdin
    CHECK(sanitizedStderrTail(c, 4, 100) == "oops");
    Child d;
    CHECK(d.spawnReading({"/bin/sh", "-c", "echo \"\x1b[31mred\x1b[0m\" >&2"}, err));
    CHECK(d.wait(10000, code));
    CHECK(sanitizedStderrTail(d, 4, 100) == "?[31mred?[0m");   // control characters never travel
    Child e;
    CHECK(!e.spawnReading({"/nonexistent/vj-no-such-program"}, err) && !err.empty());
}

static void captureCancel()
{
    std::atomic<bool> cancel{false};
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        cancel = true;
    });
    const auto t0 = Clock::now();
    const ProcResult r = runCapture({"/bin/sh", "-c", "exec sleep 30"}, 60000, &cancel);
    t.join();
    CHECK(r.started && r.cancelled && !r.timedOut);
    CHECK(msSince(t0) < kPromptMs);
    // A flag that is already set ends a child that would run for 30 s: cancelled, well before its natural end.
    const auto t1 = Clock::now();
    const ProcResult again = runCapture({"/bin/sh", "-c", "exec sleep 30"}, 60000, &cancel);
    CHECK(again.started && again.cancelled && !again.timedOut && msSince(t1) < kPromptMs);
}

// ---- the ffmpeg job against fake ffmpeg scripts ------------------------------------------------------------------------------------------------
static std::string fakeDir;

static void fakeFfmpeg(const std::string& mode, const std::string& inspect)
{
    touch(fs::path(fakeDir) / "mode", mode);
    touch(fs::path(fakeDir) / "inspect.txt", inspect);
    std::remove((fakeDir + "/pid").c_str());
}

static void makeFakeScript()
{
    const std::string path = fakeDir + "/ffmpeg";
    std::ofstream f(path, std::ios::binary);
    f << "#!/bin/sh\n"
         "D=\"$(dirname \"$0\")\"\n"
         "for a in \"$@\"; do case \"$a\" in\n"
         "  -version) if [ -f \"$D/probehang\" ]; then N=$(cat \"$D/probehang\"); [ \"$N\" -ge 10 ] && exec sleep \"$N\"; sleep \"$N\"; fi; echo 'ffmpeg version 7.0 Copyright (c) the FFmpeg developers'; exit 0;;\n"
         "  -encoders) printf 'Encoders:\\n ------\\n V....D libx264 x\\n V.S..D ffv1 x\\n V....D png x\\n A....D flac x\\n A....D aac x\\n'; exit 0;;\n"
         "  -progress) EXPORT=1;;\n"
         "esac; done\n"
         "if [ -z \"$EXPORT\" ]; then cat \"$D/inspect.txt\" >&2; exit 1; fi\n"
         "OUT=\"\"; for a in \"$@\"; do OUT=\"$a\"; done\n"
         "echo $$ > \"$D/pid\"\n"
         "printf '%s\\n' \"$@\" > \"$D/args\"\n"
         "MODE=\"$(cat \"$D/mode\")\"\n"
         "case \"$MODE:$OUT\" in ok:*/audio.flac) printf x > \"${OUT%/*}/frame_000001.png\";; esac\n"   // an image sequence: a picture beside the sound
         "case \"$MODE\" in\n"
         "  ok) echo out_time_us=1000000; echo progress=continue; printf x > \"$OUT\"; echo out_time_us=2000000; echo progress=end; exit 0;;\n"
         "  soundonly) printf x > \"$OUT\"; echo progress=end; exit 0;;\n"
         "  warn) printf x > \"$OUT\"; echo 'a warning' >&2; echo progress=end; exit 0;;\n"
         "  fail) printf partial > \"$OUT\"; echo \"first\" >&2; echo \"Unknown encoder 'nope'\" >&2; exit 1;;\n"
         "  hang) printf partial > \"$OUT\"; echo out_time_us=1000000; echo progress=continue; exec sleep 30;;\n"
         "esac\n";
    f.close();
    chmod(path.c_str(), 0755);
}

static std::shared_ptr<FfmpegHandle> fakeHandle(const std::set<std::string>& encoders = {"libx264", "aac", "ffv1", "flac", "png"})
{
    FfmpegInfo info;
    info.path = fakeDir + "/ffmpeg";
    info.version.known = true;
    info.version.major = 7;
    info.version.text = "7.0";
    info.encoders = encoders;
    return std::make_shared<FfmpegHandle>(FfmpegHandle::Config(), info);
}

static JobView runOne(const std::shared_ptr<FfmpegHandle>& h, const Preset& p, const std::string& in, const std::string& out, int ms = 20000)
{
    ExportQueue q;
    const int id = q.add(makeFfmpegExportJob(h, p, in, out), JobInfo{in, p.name, out});
    q.waitIdle(ms);
    return byId(q, id);
}

static void ffmpegJob()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "job");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    makeFakeScript();
    const std::string in = pathToUtf8(d / "in" / "master.mkv");
    touch(d / "in" / "master.mkv");
    const std::string out = pathToUtf8(d / "out" / "master Lossless.mkv");
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    const Preset& share = builtin("Share (H.264 MP4)");
    auto h = fakeHandle();

    // Success: the output exists, the arguments are the export ones, progress ended at 1.
    fakeFfmpeg("ok", fx("inspect_ffv1_flac.txt"));
    JobView v = runOne(h, lossless, in, out);
    CHECK(v.state == JobState::Done && v.progress == 1.0 && v.error.empty());
    CHECK(fs::exists(pathFromUtf8(out)));
    const std::string args = slurp(fakeDir + "/args");
    CHECK(args.find("\n-progress\npipe:1\n") != std::string::npos && args.find("\n-y\n") != std::string::npos);
    CHECK(args.find("\n-i\n" + absoluteOperand(in) + "\n") != std::string::npos);   // an absolute operand
    CHECK(args.find("-f\nmatroska\n-i\npipe:0") == std::string::npos);   // no pipe
    {   // the output is written under a hidden work name beside the final one, and moved over it at the end
        const std::string last = args.substr(args.rfind('\n', args.size() - 2) + 1);
        const std::string leafName = pathToUtf8(pathFromUtf8(out).filename());
        CHECK(last.find("/.vjexport-") != std::string::npos && last == absoluteOperand(pathToUtf8(pathFromUtf8(out).parent_path())) + "/" + last.substr(last.rfind('/') + 1));
        const std::string ext = pathToUtf8(pathFromUtf8(out).extension());   // the work name is short and keeps only the extension (ffmpeg picks the container from it)
        CHECK(!ext.empty() && last.size() > ext.size() && last.compare(last.size() - 1 - ext.size(), ext.size(), ext) == 0);
        (void)leafName;
    }

    // A warning on stderr is kept as the detail of a Done job.
    const std::string out2 = pathToUtf8(d / "out" / "warn.mkv");
    fakeFfmpeg("warn", fx("inspect_ffv1_flac.txt"));
    v = runOne(h, lossless, in, out2);
    CHECK(v.state == JobState::Done && v.detail == "a warning");

    // ffmpeg fails: the job is Failed with ffmpeg's last line, and its partial file is gone.
    const std::string out3 = pathToUtf8(d / "out" / "fail.mkv");
    fakeFfmpeg("fail", fx("inspect_ffv1_flac.txt"));
    v = runOne(h, lossless, in, out3);
    CHECK(v.state == JobState::Failed);
    CHECK(v.error == "ffmpeg failed: Unknown encoder 'nope'");
    CHECK(v.detail == "first\nUnknown encoder 'nope'");
    CHECK(!fs::exists(pathFromUtf8(out3)));

    // An output that is already there is never touched and never removed.
    const std::string out4 = pathToUtf8(d / "out" / "taken.mkv");
    touch(pathFromUtf8(out4), "precious");
    fakeFfmpeg("ok", fx("inspect_ffv1_flac.txt"));
    v = runOne(h, lossless, in, out4);
    CHECK(v.state == JobState::Failed && v.error.find("already exists") != std::string::npos);
    CHECK(slurp(out4) == "precious");
    CHECK(slurp(fakeDir + "/pid").empty());   // ffmpeg was never started onto it
    // The same for an image sequence's folder: it is not the job's, so nothing in it is touched or removed.
    const Preset& images = builtin("Image sequence (PNG + FLAC)");
    const std::string seq = pathToUtf8(d / "out" / "taken seq");
    touch(pathFromUtf8(seq) / "frame_000001.png", "precious");
    v = runOne(h, images, in, seq);
    CHECK(v.state == JobState::Failed && v.error.find("already exists") != std::string::npos);
    CHECK(slurp(seq + "/frame_000001.png") == "precious" && slurp(fakeDir + "/pid").empty());
    // Something else at the name that is not a file or folder of the right kind (a folder where a file goes) is also left alone.
    const std::string dirAsFile = pathToUtf8(d / "out" / "dir.mkv");
    fs::create_directories(pathFromUtf8(dirAsFile));
    v = runOne(h, lossless, in, dirAsFile);
    CHECK(v.state == JobState::Failed && fs::is_directory(pathFromUtf8(dirAsFile)));

    // A preset that fails the rules (read from the data folder, say): a Failed job with the reason, before anything is made or run.
    {
        Preset bad = lossless;
        bad.extraArgs = "-a\n-b";
        const std::string outBad = pathToUtf8(d / "out" / "bad.mkv");
        v = runOne(h, bad, in, outBad);
        CHECK(v.state == JobState::Failed && v.error == "The preset \"" + bad.name + "\" cannot be used: Extra arguments go on one line.");
        CHECK(!fs::exists(pathFromUtf8(outBad)) && slurp(fakeDir + "/pid").empty());
    }
    // A missing input, a file with no picture, an encoder this ffmpeg lacks: plain reasons, no crash, nothing left behind.
    const std::string out5 = pathToUtf8(d / "out" / "missing.mkv");
    v = runOne(h, lossless, pathToUtf8(d / "in" / "nothere.mkv"), out5);
    CHECK(v.state == JobState::Failed && v.error == "The file nothere.mkv does not exist");
    fakeFfmpeg("ok", fx("inspect_audio_only.txt"));
    v = runOne(h, lossless, in, out5);
    CHECK(v.state == JobState::Failed && v.error == "The file has no video stream" && !fs::exists(pathFromUtf8(out5)));
    fakeFfmpeg("ok", fx("inspect_ffv1_flac.txt"));
    v = runOne(fakeHandle({"ffv1", "flac", "png"}), share, in, pathToUtf8(d / "out" / "noenc.mp4"));   // no libx264, no hardware H.264
    CHECK(v.state == JobState::Failed && v.error == "This ffmpeg has no usable H.264 encoder");
    {   // no ffmpeg anywhere: said in words (PATH emptied for the lookup)
        const char* oldPath = std::getenv("PATH");
        const std::string saved = oldPath ? oldPath : "";
        setenv("PATH", "/nonexistent", 1);
        v = runOne(std::make_shared<FfmpegHandle>(FfmpegHandle::Config{"/nonexistent/vj-ffmpeg", "", {}, ""}), lossless, in, pathToUtf8(d / "out" / "noff.mkv"));
        setenv("PATH", saved.c_str(), 1);
        CHECK(v.state == JobState::Failed && v.error.find("ffmpeg was not found") != std::string::npos);
    }
    {   // an ffmpeg that cannot be started
        FfmpegInfo gone;
        gone.path = "/nonexistent/vj-ffmpeg";
        gone.encoders = {"ffv1", "flac"};
        v = runOne(std::make_shared<FfmpegHandle>(FfmpegHandle::Config(), gone), lossless, in, pathToUtf8(d / "out" / "gone.mkv"));
        CHECK(v.state == JobState::Failed && v.error.find("Could not start ffmpeg") != std::string::npos);
    }

    // An image sequence: the folder is made, and removed again when the job fails.
    const std::string folder = pathToUtf8(d / "out" / "frames");
    fakeFfmpeg("fail", fx("inspect_ffv1_flac.txt"));
    v = runOne(h, builtin("Image sequence (PNG + FLAC)"), in, folder);
    CHECK(v.state == JobState::Failed && !fs::exists(pathFromUtf8(folder)));
    fakeFfmpeg("soundonly", fx("inspect_ffv1_flac.txt"));   // ffmpeg succeeds but writes only the sound: not an export, and nothing is left
    v = runOne(h, builtin("Image sequence (PNG + FLAC)"), in, folder);
    CHECK(v.state == JobState::Failed && v.error == "ffmpeg finished but wrote no pictures" && !fs::exists(pathFromUtf8(folder)));
    fakeFfmpeg("ok", fx("inspect_ffv1_flac.txt"));
    v = runOne(h, builtin("Image sequence (PNG + FLAC)"), in, folder);
    CHECK(v.state == JobState::Done && fs::exists(pathFromUtf8(folder) / "frame_000001.png"));
}

static void ffmpegJobCancel()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "cancel");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    makeFakeScript();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(pathFromUtf8(in));
    const std::string out = pathToUtf8(d / "out" / "hang.mkv");
    const Preset& lossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    fakeFfmpeg("hang", fx("inspect_ffv1_flac.txt"));

    ExportQueue q;
    const int id = q.add(makeFfmpegExportJob(fakeHandle(), lossless, in, out), JobInfo{in, lossless.name, out});
    // Progress from ffmpeg's report: 1 s of a 2 s input.
    CHECK(waitFor([&] { const JobView v = byId(q, id); return v.state == JobState::Running && v.progress > 0.49 && v.progress < 0.51; }, 10000));
    CHECK(fs::exists(pathFromUtf8(out)));
    long pid = std::atol(slurp(fakeDir + "/pid").c_str());
    CHECK(pid > 1 && ::kill((pid_t)pid, 0) == 0);   // the child runs
    const auto t0 = Clock::now();
    CHECK(q.cancel(id));
    CHECK(q.waitIdle(10000));
    CHECK(msSince(t0) < kPromptMs);
    CHECK(byId(q, id).state == JobState::Cancelled);
    CHECK(!fs::exists(pathFromUtf8(out)));          // the partial file is removed
    CHECK(waitFor([&] { return ::kill((pid_t)pid, 0) != 0; }, 10000));   // the child is dead and reaped

    // A quit while an export runs: the destructor kills the child and returns.
    fakeFfmpeg("hang", fx("inspect_ffv1_flac.txt"));
    const std::string out2 = pathToUtf8(d / "out" / "hang2.mkv");
    pid = 0;
    const auto t1 = Clock::now();
    {
        ExportQueue q2;
        q2.add(makeFfmpegExportJob(fakeHandle(), lossless, in, out2), JobInfo{in, lossless.name, out2});
        CHECK(waitFor([&] { return !slurp(fakeDir + "/pid").empty(); }, 10000));
        pid = std::atol(slurp(fakeDir + "/pid").c_str());
    }
    CHECK(msSince(t1) < kPromptMs);
    CHECK(!fs::exists(pathFromUtf8(out2)));
    CHECK(pid > 1 && waitFor([&] { return ::kill((pid_t)pid, 0) != 0; }, 10000));
}

static void sessionAndCancel()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "session");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    makeFakeScript();
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(pathFromUtf8(in));
    FfmpegInfo seed;
    seed.path = fakeDir + "/ffmpeg";
    seed.version.known = true;
    seed.version.major = 7;
    seed.encoders = {"ffv1", "flac"};
    ExportRequest req;
    req.inputs = {in};
    req.presets = {builtin("Lossless (FFV1 + FLAC, MKV)")};
    req.folder = pathToUtf8(d / "out");
    // A second Start while the first batch is still queued: new names, not "already exists" failures.
    fakeFfmpeg("hang", fx("inspect_ffv1_flac.txt"));
    {
        ExportSession session(FfmpegHandle::Config(), seed);
        const std::vector<PlannedJob> one = session.start(req);
        const std::vector<PlannedJob> two = session.start(req);
        CHECK(one.size() == 1 && two.size() == 1);
        if (one.size() == 1 && two.size() == 1) {
            CHECK(one[0].output != two[0].output);
            CHECK(leaf(two[0].output) == "in Lossless (FFV1 + FLAC, MKV) (2).mkv");
        }
        CHECK(waitFor([&] { return !slurp(fakeDir + "/pid").empty(); }, 10000));
        CHECK(session.queue().busy());
        const auto t0 = Clock::now();
        session.queue().cancelAll();
        CHECK(session.queue().waitIdle(10000) && msSince(t0) < kPromptMs);
        for (const JobView& v : session.queue().snapshot()) CHECK(v.state == JobState::Cancelled);
        CHECK(!fs::exists(d / "out" / "in Lossless (FFV1 + FLAC, MKV).mkv"));
        // Once those are gone their names are free again.
        CHECK(session.start(req)[0].output == one[0].output);
    }   // (destroyed with a job queued or running: cancelled)

    // A probe that hangs: the destructor does not wait for it, and neither does a cancelled job.
    touch(fs::path(fakeDir) / "probehang", "30");
    {
        const auto t0 = Clock::now();
        {
            ExportSession session(FfmpegHandle::Config{fakeDir + "/ffmpeg", "", {}, ""});
            session.probeAsync();
            CHECK(waitFor([&] { return session.probing(); }, 1000));
            std::this_thread::sleep_for(std::chrono::milliseconds(200));   // inside the fake's sleep
            CHECK(session.probing());
        }
        CHECK(msSince(t0) < kPromptMs);
        std::atomic<bool> cancel{false};
        std::thread t([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            cancel = true;
        });
        FfmpegHandle h{FfmpegHandle::Config{fakeDir + "/ffmpeg", "", {}, ""}};
        std::string err;
        const auto t1 = Clock::now();
        CHECK(!h.ensureProbed(err, &cancel) && err == "Cancelled");
        t.join();
        CHECK(msSince(t1) < kPromptMs);
    }
    std::remove((fakeDir + "/probehang").c_str());
}

// The handle follows the ffmpeg setting (a window that stays open while Settings change), and a probe that was running while it changed
// does not leave the old answer behind.
static void handleFollowsSetting()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "handle");
    const std::string dirA = pathToUtf8(d / "a"), dirB = pathToUtf8(d / "b");
    fs::create_directories(dirA);
    fs::create_directories(dirB);
    fakeDir = dirA;
    makeFakeScript();
    {   // the same script, another version: 8.0
        std::string text = slurp(dirA + "/ffmpeg");
        const size_t at = text.find("version 7.0");
        text.replace(at, 11, "version 8.0");
        touch(fs::path(dirB) / "ffmpeg", text);
        chmod((dirB + "/ffmpeg").c_str(), 0755);
    }
    const char* oldPath = std::getenv("PATH");
    const std::string saved = oldPath ? oldPath : "";
    setenv("PATH", "/nonexistent", 1);   // no ffmpeg anywhere but where the setting points

    FfmpegHandle h{FfmpegHandle::Config()};
    std::string err;
    CHECK(!h.ensureProbed(err) && err.find("ffmpeg was not found") != std::string::npos);
    FfmpegHandle::Config cfg;
    cfg.userPath = dirA + "/ffmpeg";
    CHECK(h.configure(cfg));      // chosen in Settings: found without a restart
    CHECK(!h.configure(cfg));     // the same again: nothing to do
    CHECK(h.ensureProbed(err) && h.snapshot().path == dirA + "/ffmpeg" && h.snapshot().version.text == "7.0");
    cfg.userPath = dirB + "/ffmpeg";
    CHECK(h.configure(cfg));      // changed: the old one is forgotten
    CHECK(h.snapshot().path.empty());
    CHECK(h.ensureProbed(err) && h.snapshot().path == dirB + "/ffmpeg" && h.snapshot().version.text == "8.0");
    // "Check again": looked for anew with the same setting (here the file is gone by then: not found, not a stale answer).
    std::remove((dirB + "/ffmpeg").c_str());
    h.forget();
    CHECK(!h.ensureProbed(err) && h.snapshot().path.empty());
    // A probe in progress when the setting changes: its answer is dropped and the new setting is used.
    touch(fs::path(dirA) / "probehang", "1");   // A's -version takes 1 s
    cfg.userPath = dirA + "/ffmpeg";
    h.configure(cfg);
    bool ok = false;
    std::string probeErr;
    std::thread t([&] { ok = h.ensureProbed(probeErr); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    touch(fs::path(dirB) / "ffmpeg", slurp(dirA + "/ffmpeg"));
    chmod((dirB + "/ffmpeg").c_str(), 0755);
    cfg.userPath = dirB + "/ffmpeg";
    CHECK(h.configure(cfg));
    t.join();
    CHECK(ok && h.snapshot().path == dirB + "/ffmpeg");
    setenv("PATH", saved.c_str(), 1);
}

// A job waiting for the window's probe must still hear its own cancel.
static void cancelWhileProbeRuns()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "probewait");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    makeFakeScript();
    touch(fs::path(fakeDir) / "probehang", "30");   // -version takes 30 s
    const std::string in = pathToUtf8(d / "in.mkv");
    touch(pathFromUtf8(in));
    ExportRequest req;
    req.inputs = {in};
    req.presets = {builtin("Lossless (FFV1 + FLAC, MKV)")};
    req.folder = pathToUtf8(d / "out");
    FfmpegHandle::Config cfg;
    cfg.userPath = fakeDir + "/ffmpeg";
    const auto t0 = Clock::now();
    {
        ExportSession session(cfg);
        session.probeAsync();
        CHECK(waitFor([&] { return session.probing(); }, 1000));
        session.start(req);
        CHECK(waitFor([&] { return session.queue().snapshot().at(0).state == JobState::Running; }, 10000));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));   // the job is now waiting for the probe
        session.queue().cancelAll();
        CHECK(session.queue().waitIdle(kPromptMs));
        const JobView v = session.queue().snapshot().at(0);
        CHECK(v.state == JobState::Cancelled && v.error == "Cancelled");
        CHECK(msSince(t0) < kPromptMs);   // the probe alone would have taken 30 s
    }
    CHECK(msSince(t0) < kPromptMs);       // (and the session's destructor ended the probe too)
}

static void exportCli()
{
    const fs::path d = vj::rectest::makeTestDir("vj_record_export", "cli");
    fakeDir = pathToUtf8(d / "fake");
    fs::create_directories(fakeDir);
    makeFakeScript();
    fakeFfmpeg("ok", fx("inspect_ffv1_flac.txt"));
    touch(d / "a.mkv");
    touch(d / "b.mkv");
    touch(d / "presets.ini", "preset.Warp.container=mkv\npreset.Warp.videoEncoder=libx264\npreset.Warp.speed=warp\npreset.Warp.audioCodec=flac\n");
    PresetStore store(pathToUtf8(d / "presets.ini"));
    FfmpegHandle::Config cfg;
    cfg.userPath = fakeDir + "/ffmpeg";   // found through the "ffmpeg the person chose"

    auto run = [&](const ExportCliArgs& a, std::string& out, std::string& err) {
        std::FILE* fo = std::tmpfile();
        std::FILE* fe = std::tmpfile();
        const int rc = runExportCli(a, store, cfg, fo, fe);
        auto drain = [](std::FILE* f) {
            std::string s;
            std::rewind(f);
            char buf[512];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
            std::fclose(f);
            return s;
        };
        out = drain(fo);
        err = drain(fe);
        return rc;
    };
    std::string out, err;
    ExportCliArgs a;
    a.files = {pathToUtf8(d / "a.mkv"), pathToUtf8(d / "b.mkv")};
    a.presets = {"Lossless (FFV1 + FLAC, MKV)", "Image sequence (PNG + FLAC)"};
    a.dir = pathToUtf8(d / "o");
    int rc = run(a, out, err);
    CHECK(rc == 0 && err.empty());
    CHECK(out.find("export: 4 job(s), 0 failed\n") != std::string::npos);
    CHECK(out.find("export: OK " + a.files[0] + " [Lossless (FFV1 + FLAC, MKV)] -> " + pathToUtf8(d / "o" / "a Lossless (FFV1 + FLAC, MKV).mkv") + "\n") != std::string::npos);
    CHECK(fs::exists(d / "o" / "b Image sequence (PNG + FLAC)") && fs::exists(d / "o" / "b Lossless (FFV1 + FLAC, MKV).mkv"));
    // Again: nothing is overwritten, the names are numbered.
    CHECK(run(a, out, err) == 0 && fs::exists(d / "o" / "a Lossless (FFV1 + FLAC, MKV) (2).mkv"));
    // A failing ffmpeg: exit 1, one FAIL line per job on stderr.
    fakeFfmpeg("fail", fx("inspect_ffv1_flac.txt"));
    a.dir = pathToUtf8(d / "o3");
    rc = run(a, out, err);
    CHECK(rc == 1 && out == "export: 4 job(s), 4 failed\n");
    CHECK(err.find("export: FAIL ") != std::string::npos && err.find("[Lossless (FFV1 + FLAC, MKV)]: ffmpeg failed: Unknown encoder 'nope'\n") != std::string::npos);
    CHECK(!fs::exists(d / "o3" / "a Lossless (FFV1 + FLAC, MKV).mkv"));
    // A preset from the data folder that breaks the rules is refused at the start with its reason (exit 2), as --record does.
    a.presets = {"Warp"};
    CHECK(run(a, out, err) == 2 && out.empty() && err.find("--export-preset 'Warp': Encoder speed \"warp\"") == 0);
    // A bad request is exit 2 with one line.
    a.presets = {"No Such Preset"};
    CHECK(run(a, out, err) == 2 && err == "unknown --export-preset 'No Such Preset'\n" && out.empty());
    a.presets.clear();
    a.files = {""};   // an empty name is a mistake, not zero jobs
    CHECK(run(a, out, err) == 2 && err == "--export wants a file name, and the one given is empty\n" && out.empty());
    a.files = {pathToUtf8(d / "a.mkv"), ""};
    CHECK(run(a, out, err) == 2 && out.empty());
    a.files.clear();
    CHECK(run(a, out, err) == 2 && err == "--export wants a file\n");
}
#endif

int main()
{
    inputParser();
    progressParser();
    planning();
    selection();
    vaapiNodePerEncoder();
    presetChoices();
    rowText();
    queueBasics();
    queueCancel();
    queueDestructorIsPrompt();
#if defined(_WIN32)
    std::printf("NOTE: the child-process tests need a POSIX shell and were left out\n");
#else
    childStdout();
    captureCancel();
    ffmpegJob();
    ffmpegJobCancel();
    sessionAndCancel();
    handleFollowsSetting();
    cancelWhileProbeRuns();
    exportCli();
#endif
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_export_unit: OK\n");
    return 0;
}
