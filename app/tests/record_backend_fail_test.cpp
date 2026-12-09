// The ffmpeg backend against fake encoders (#1261): shell scripts that stand in for ffmpeg and misbehave on purpose.
// POSIX only (the fakes are #!/bin/sh scripts); elsewhere this prints a note and skips.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "record/backend_ffmpeg.h"
#include "record/ffmpeg_probe.h"
#include "record/record_backend.h"
#include "frame.h"
#include "record/record_presets.h"
#include "record/recorder.h"
#include "record_test_dir.h"

#if !defined(_WIN32)
#include <sys/stat.h>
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

#if defined(_WIN32)
int main()
{
    std::printf("SKIP: the fake-ffmpeg tests need a POSIX shell\n");
    return 77;
}
#else

static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static std::string root;

static std::string writeScript(const std::string& name, const std::string& body)
{
    const std::string path = root + "/" + name;
    {
        std::ofstream f(path, std::ios::binary);
        f << "#!/bin/sh\n" << body << "\n";
    }
    chmod(path.c_str(), 0755);
    return path;
}

// What probeFfmpeg would have made of a real ffmpeg: built by hand, because a fake is not an ffmpeg.
static FfmpegInfo infoFor(const std::string& script)
{
    FfmpegInfo i;
    i.path = script;
    i.version.known = true;
    i.version.major = 7;
    i.version.minor = 0;
    i.version.text = "7.0";
    i.encoders = {"libx264", "ffv1", "png"};
    return i;
}

static Preset presetMkv()
{
    Preset p;
    p.name = "fake";
    p.container = "mkv";
    p.videoEncoder = "ffv1";
    p.pixFmt = "bgr0";
    p.audioCodec = "flac";
    return p;
}

static Format format(unsigned w, unsigned h)
{
    Format f;
    f.width = w;
    f.height = h;
    f.fps = 60;
    f.sampleRate = 44100;
    f.displayAspect = 4.0f / 3.0f;
    return f;
}

struct Frames {
    std::vector<uint32_t> px;
    std::vector<int16_t> pcm;
    Frames(unsigned w, unsigned h) : px(size_t(w) * h, 0x00112233u), pcm(2 * 735, 100) {}
};

static bool video(RecordBackend& b, Frames& fr, uint64_t n)
{
    VideoPacket v;
    v.frame = n + 1;
    v.ptsNs = int64_t(n) * 16666667;
    v.pixels = fr.px.data();
    return b.writeVideo(v);
}

static bool audio(RecordBackend& b, Frames& fr, uint64_t n)
{
    AudioPacket a;
    a.ptsSamples = int64_t(n) * 735;
    a.stereo = fr.pcm.data();
    a.frames = 735;
    return b.writeAudio(a);
}

static bool contains(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// (a) exits at once with status 1 and a message: the first write may already hit the dead pipe.
static void exitsImmediately()
{
    const std::string fake = writeScript("fail1", "echo 'disk full' >&2\nexit 1");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 5000);
    const Preset p = presetMkv();
    std::string err;
    const auto t0 = Clock::now();
    const bool opened = b->open(format(64, 48), p, root + "/a.mkv", err);
    if (!opened) {
        CHECK(contains(err, "disk full"));   // the header write already failed: the reason is in open()'s error
        CHECK(!err.empty());
    } else {
        Frames fr(64, 48);
        bool failed = false;
        for (uint64_t n = 0; n < 600 && !failed; ++n) failed = !video(*b, fr, n) || !audio(*b, fr, n);
        CHECK(failed);   // 600 frames of 12 KiB are far more than a pipe holds
        CHECK(!video(*b, fr, 700));   // and it stays failed
        const CloseResult r = b->close();
        CHECK(!r.ok);
        CHECK(contains(r.error, "disk full"));
        CHECK(contains(r.detail, "disk full"));
        CHECK(contains(r.error, "a.mkv"));   // the partial file is named
    }
    CHECK(msSince(t0) < 5000);
}

// (b) reads a little, then exits with status 0: success is not a reason to hang or to claim a complete file.
static void exitsEarlyWithZero()
{
    const std::string fake = writeScript("early0", "head -c 20000 >/dev/null\nexit 0");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 5000);
    const Preset p = presetMkv();
    std::string err;
    const auto t0 = Clock::now();
    CHECK(b->open(format(64, 48), p, root + "/b.mkv", err));
    Frames fr(64, 48);
    bool failed = false;
    for (uint64_t n = 0; n < 600 && !failed; ++n) failed = !video(*b, fr, n) || !audio(*b, fr, n);
    CHECK(failed);
    const CloseResult r = b->close();
    CHECK(!r.ok);
    CHECK(!r.error.empty());
    CHECK(contains(r.error, "b.mkv"));
    CHECK(msSince(t0) < 5000);
}

// (c) never reads stdin: a write blocks once the pipe is full, and abort() from another thread must release it.
static void abortReleasesBlockedWrite()
{
    const std::string fake = writeScript("sleeper", "exec sleep 30");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 20000);
    const Preset p = presetMkv();
    std::string err;
    CHECK(b->open(format(320, 240), p, root + "/c.mkv", err));
    Frames fr(320, 240);
    std::atomic<bool> writeReturned{false}, writeResult{true};
    std::thread w([&] {
        for (uint64_t n = 0; n < 1000; ++n) {
            if (!video(*b, fr, n)) {
                writeResult = false;
                break;
            }
        }
        writeReturned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(!writeReturned.load());   // really blocked on a full pipe
    const auto t0 = Clock::now();
    b->abort();
    w.join();
    CHECK(!writeResult.load());
    CHECK(msSince(t0) < 2000);
    CHECK(!video(*b, fr, 5000));   // later writes fail too
    const auto t1 = Clock::now();
    const CloseResult r = b->close();
    CHECK(!r.ok);
    CHECK(msSince(t1) < 2000);
    CHECK(contains(r.error, "c.mkv"));
}

// abort() before open(): open() refuses, and no child is left behind.
static void abortBeforeOpen()
{
    const std::string fake = writeScript("sleeper2", "echo started > '" + root + "/d0_ran'\nexec sleep 30");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 20000);
    b->abort();
    const Preset p = presetMkv();
    std::string err;
    const auto t0 = Clock::now();
    CHECK(!b->open(format(64, 48), p, root + "/d0.mkv", err));
    CHECK(!err.empty());
    CHECK(msSince(t0) < 2000);
    CHECK(!fs::exists(root + "/d0_ran"));   // the encoder was never started
}

// (d) takes its input to the end, then will not finish: close() kills it at the injected timeout.
static void doesNotFinish()
{
    const std::string fake = writeScript("slowfinish", "cat >/dev/null\nexec sleep 30");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 600);
    const Preset p = presetMkv();
    std::string err;
    CHECK(b->open(format(64, 48), p, root + "/d.mkv", err));
    Frames fr(64, 48);
    CHECK(video(*b, fr, 0));
    CHECK(audio(*b, fr, 0));
    const auto t0 = Clock::now();
    const CloseResult r = b->close();
    const long took = msSince(t0);
    CHECK(!r.ok);
    CHECK(contains(r.error, "ffmpeg did not finish"));
    CHECK(contains(r.error, "d.mkv"));
    CHECK(took >= 500 && took < 5000);
}

// A fake that behaves: reads everything, exits 0.  The counts are what the backend wrote.
static void succeeds()
{
    const std::string fake = writeScript("good", "cat >/dev/null\nexit 0");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 5000);
    const Preset p = presetMkv();
    std::string err;
    CHECK(b->open(format(64, 48), p, root + "/e.mkv", err));
    Frames fr(64, 48);
    for (uint64_t n = 0; n < 3; ++n) {
        CHECK(video(*b, fr, n));
        CHECK(audio(*b, fr, n));
    }
    const CloseResult r = b->close();
    CHECK(r.ok);
    CHECK(r.error.empty());
    CHECK(r.detail == "video=3 audio=2205");
}

// Hostile stderr: very long lines and control bytes come back bounded and printable.
static void stderrIsBoundedAndSafe()
{
    const std::string fake = writeScript(
        "noisy", "i=0\nwhile [ $i -lt 400 ]; do printf 'line %d ' $i >&2; printf '\\001\\033[31mxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\n' >&2; i=$((i+1)); done\n"
                      "printf 'last words\\n' >&2\nexit 3");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 5000);
    const Preset p = presetMkv();
    std::string err;
    std::string text;
    if (!b->open(format(64, 48), p, root + "/f.mkv", err)) {
        text = err;
    } else {
        Frames fr(64, 48);
        for (uint64_t n = 0; n < 600; ++n)
            if (!video(*b, fr, n)) break;
        text = b->close().error;
    }
    CHECK(contains(text, "last words"));
    CHECK(text.size() < 3000);
    for (unsigned char c : text) CHECK(c == '\n' || c >= 0x20);
}

// No encoder resolves: open() says which one was asked for, and starts nothing.
static void noUsableEncoder()
{
    const std::string fake = writeScript("never", "echo started > '" + root + "/never_ran'\nexit 0");
    FfmpegInfo info = infoFor(fake);
    info.encoders = {"libx265"};
    auto b = makeFfmpegBackendWithTimeout(info, 5000);
    Preset p = presetMkv();
    p.videoEncoder = "auto-h264";
    std::string err;
    CHECK(!b->open(format(64, 48), p, root + "/g.mkv", err));
    CHECK(err == "No usable encoder for auto-h264");
    CHECK(!fs::exists(root + "/never_ran"));

    info.encoders = {"libx264"};
    info.hw["libx264"] = {HwState::Unusable, "broken"};
    auto b2 = makeFfmpegBackendWithTimeout(info, 5000);
    p.videoEncoder = "libx264";
    CHECK(!b2->open(format(64, 48), p, root + "/g.mkv", err));
    CHECK(err == "No usable encoder for libx264");
}

// An image-sequence preset's output is a folder, created by open().
static void imagesFolder()
{
    const std::string fake = writeScript("imgs", "cat >/dev/null\nexit 0");
    auto b = makeFfmpegBackendWithTimeout(infoFor(fake), 5000);
    Preset p = presetMkv();
    p.container = "images";
    p.videoEncoder = "png";
    std::string err;
    const std::string dir = root + "/h/frames";
    CHECK(b->open(format(64, 48), p, dir, err));
    CHECK(fs::is_directory(dir));
    CHECK(b->close().ok);
}

// The Recorder's stop timeout against a healthy ffmpeg that needs a moment to finish after its input ends.  A timeout
// shorter than that makes the Recorder abort a good encoder (the hazard); the App's (kRecorderStopTimeoutMs) is longer
// than the backend's own finish wait, so it never does.
static CloseResult recordWithStopTimeout(std::chrono::milliseconds stopTimeout, const char* leaf)
{
    const std::string fake = writeScript(leaf, "cat >/dev/null\nsleep 1.5\nexit 0");
    Preset p = presetMkv();
    StartParams sp;
    sp.fps = 60;
    sp.sampleRate = 48000;
    sp.displayAspect = 4.0f / 3.0f;
    sp.path = root + "/" + leaf + ".mkv";
    Recorder r(stopTimeout);
    std::string err;
    CHECK(r.start(makeFfmpegBackendWithTimeout(infoFor(fake), kFfmpegFinishTimeoutMs), p, sp, err));
    vj::Frame f;
    f.width = 16;
    f.height = 8;
    f.pixels.assign(size_t(16) * 8, 0x00445566u);
    std::vector<int16_t> a(800 * 2, 3);
    for (int i = 0; i < 4; ++i) {
        r.onAudio(a.data(), 800);
        r.onFrameEnd(f, false);
    }
    return r.stop();
}

static void recorderStopTimeout()
{
    const CloseResult shortT = recordWithStopTimeout(std::chrono::milliseconds(1000), "slowflush_a");
    CHECK(!shortT.ok);
    CHECK(contains(shortT.error, "stopped responding"));
    const CloseResult longT = recordWithStopTimeout(std::chrono::milliseconds(5000), "slowflush_b");
    CHECK(longT.ok);
    CHECK(longT.error.empty());
    static_assert(kRecorderStopTimeoutMs > kFfmpegFinishTimeoutMs, "the Recorder must outwait the backend's finish wait");
}

int main()
{
    root = vj::rectest::makeTestDir("vj_record_backend_fail").string();   // unique per process; removed at exit
    std::error_code ec;

    exitsImmediately();
    exitsEarlyWithZero();
    abortReleasesBlockedWrite();
    abortBeforeOpen();
    doesNotFinish();
    succeeds();
    stderrIsBoundedAndSafe();
    noUsableEncoder();
    imagesFolder();
    recorderStopTimeout();

    fs::remove_all(root, ec);
    if (g_failures) {
        std::printf("FAIL record_backend_fail: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_backend_fail: all checks passed\n");
    return 0;
}
#endif
