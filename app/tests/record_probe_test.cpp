// Finding and probing ffmpeg, install hints, and the process wrapper (#1261).
// The tests that run fake executables (#!/bin/sh scripts) or a real child process are POSIX-only.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/install_hint.h"
#include "record/proc.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

using namespace vj::rec;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

using Clock = std::chrono::steady_clock;
static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static std::string fixture(const char* name)
{
    std::ifstream f(std::string(VJ_TEST_FIXTURES) + "/record/" + name, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::string tempDir(const char* leaf)
{
    fs::path d = fs::temp_directory_path() / (std::string("vj_record_probe_") + leaf);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return d.string();
}

#if !defined(_WIN32)
static std::string writeScript(const std::string& path, const std::string& body)
{
    fs::create_directories(fs::path(path).parent_path());
    {
        std::ofstream f(path, std::ios::binary);
        f << "#!/bin/sh\n" << body << "\n";
    }
    chmod(path.c_str(), 0755);
    return path;
}
#endif

static void parseVersionCases()
{
    Version v = parseVersion(fixture("version_9_1.txt"));
    CHECK(v.known && v.major == 9 && v.minor == 1 && v.text == "9.1");
    CHECK(v.known);

    v = parseVersion(fixture("version_ubuntu_4_4.txt"));
    CHECK(v.known && v.major == 4 && v.minor == 4);

    v = parseVersion(fixture("version_git.txt"));
    CHECK(!v.known && v.text == "N-109542-gabc123");

    v = parseVersion(fixture("version_n6.txt"));
    CHECK(v.known && v.major == 6 && v.minor == 1);

    // Junk in, nothing out, and nothing thrown.
    CHECK(!parseVersion("").known);
    CHECK(!parseVersion("ffmpeg version").known);
    CHECK(!parseVersion("ffmpeg version git-2024-01-01-abcdef").known);
    CHECK(!parseVersion("something else entirely\n").known);
    CHECK(!parseVersion("ffmpeg version 99999999999.5").known);
}

static void probeFlags()
{
    // The too-old rule lives in probeFfmpeg; this is the same arithmetic on parsed values, via a fake ffmpeg below.
    CHECK(parseVersion("ffmpeg version 5.1").known);
    CHECK(parseVersion("ffmpeg version 5.0.3").minor == 0);
}

static void parseEncodersCases()
{
    std::set<std::string> mac = parseEncoders(fixture("encoders_macos.txt"));
    CHECK(mac.count("libx264"));
    CHECK(mac.count("ffv1"));
    CHECK(mac.count("h264_videotoolbox"));
    CHECK(!mac.count("Encoders:"));
    CHECK(!mac.count("V....."));
    CHECK(!mac.count("="));
    CHECK(!mac.count("------"));
    CHECK(mac.size() > 100);

    std::set<std::string> lin = parseEncoders(fixture("encoders_linux.txt"));
    CHECK(lin.count("h264_vaapi"));
    CHECK(lin.count("h264_nvenc"));
    CHECK(lin.count("libx264"));
    CHECK(lin.count("ffv1"));
    CHECK(lin.count("pcm_s16le"));
    CHECK(!lin.count("Video"));
    CHECK(!lin.count("Encoders:"));

    // Unexpected output must not crash or invent encoders.
    CHECK(parseEncoders("").empty());
    CHECK(parseEncoders("ffmpeg: command not found\n").empty());
    CHECK(parseEncoders("Encoders:\n V..... = Video\n ------\n").empty());
    // CRLF line ends (a Windows ffmpeg).
    std::set<std::string> crlf = parseEncoders("Encoders:\r\n V..... = Video\r\n ------\r\n V....D libx264              desc\r\n");
    CHECK(crlf.size() == 1 && crlf.count("libx264"));
}

static FfmpegInfo infoWith(std::initializer_list<const char*> encs)
{
    FfmpegInfo i;
    for (const char* e : encs) i.encoders.insert(e);
    return i;
}

static void resolveAuto()
{
    FfmpegInfo a = infoWith({"h264_nvenc", "libx264"});
    a.hw["h264_nvenc"] = {HwState::Unusable, "no device"};
    CHECK(resolveEncoder("auto-h264", a) == "libx264");

    FfmpegInfo b = infoWith({"h264_videotoolbox", "libx264"});
    b.hw["h264_videotoolbox"] = {HwState::Usable, ""};
    CHECK(resolveEncoder("auto-h264", b) == "h264_videotoolbox");

    FfmpegInfo untested = infoWith({"h264_videotoolbox", "libx264"});
    CHECK(resolveEncoder("auto-h264", untested) == "h264_videotoolbox");   // not Unusable is enough

    CHECK(resolveEncoder("auto-h264", infoWith({})) == "");
    CHECK(resolveEncoder("auto-hevc", infoWith({"libx264"})) == "");
    CHECK(resolveEncoder("hevc_videotoolbox", infoWith({"h264_videotoolbox"})) == "");

    FfmpegInfo c = infoWith({"hevc_vaapi", "libx265", "h264_mf"});
    c.hw["hevc_vaapi"] = {HwState::Unusable, "x"};
    CHECK(resolveEncoder("auto-hevc", c) == "libx265");
    CHECK(resolveEncoder("auto-h264", c) == "h264_mf");   // last resort, after libx264 and libopenh264
    CHECK(resolveEncoder("auto-h264", infoWith({"libopenh264", "h264_mf"})) == "libopenh264");   // Fedora's ffmpeg-free: no x264
    CHECK(resolveEncoder("auto-h264", infoWith({"libx264", "libopenh264"})) == "libx264");
    FfmpegInfo oh = infoWith({"h264_videotoolbox", "libopenh264"});
    oh.hw["h264_videotoolbox"] = {HwState::Unusable, "x"};
    CHECK(resolveEncoder("auto-h264", oh) == "libopenh264");
    CHECK(resolveEncoder("hevc_vaapi", c) == "");          // a specific name that is unusable
    CHECK(resolveEncoder("libx265", c) == "libx265");
    CHECK(resolveEncoder("ffv1", c) == "");

    // The order: hardware first, VA-API before libx264.
    FfmpegInfo d = infoWith({"libx264", "h264_vaapi", "h264_qsv", "h264_amf"});
    CHECK(resolveEncoder("auto-h264", d) == "h264_qsv");
    d.hw["h264_qsv"] = {HwState::Unusable, ""};
    CHECK(resolveEncoder("auto-h264", d) == "h264_amf");
    d.hw["h264_amf"] = {HwState::Unusable, ""};
    CHECK(resolveEncoder("auto-h264", d) == "h264_vaapi");
}

static void installHintTable()
{
    const std::string url = "https://ffmpeg.org/download.html";
    auto hint = [](Os os, std::set<std::string> m, bool flatpak = false, bool old = false) { return chooseInstallHint(os, m, flatpak, old); };

    struct Row { Os os; const char* mgr; const char* cmd; };
    const Row rows[] = {
        {Os::MacOS, "brew", "brew install ffmpeg"},
        {Os::MacOS, "port", "sudo port install ffmpeg"},
        {Os::Windows, "winget", "winget install Gyan.FFmpeg"},
        {Os::Windows, "scoop", "scoop install ffmpeg"},
        {Os::Windows, "choco", "choco install ffmpeg"},
        {Os::Linux, "apt", "sudo apt install ffmpeg"},
        {Os::Linux, "dnf", "sudo dnf install ffmpeg-free"},
        {Os::Linux, "yum", "sudo yum install ffmpeg"},
        {Os::Linux, "pacman", "sudo pacman -S ffmpeg"},
        {Os::Linux, "zypper", "sudo zypper install ffmpeg"},
    };
    for (const Row& r : rows) {
        InstallHint h = hint(r.os, {r.mgr});
        CHECK(h.command == r.cmd);
        CHECK(h.url == url);
        CHECK(!h.summary.empty());
        InstallHint o = hint(r.os, {r.mgr}, false, true);
        CHECK(o.command == r.cmd);
        CHECK(o.summary.rfind("ffmpeg is too old", 0) == 0);
        CHECK(h.summary.rfind("ffmpeg is too old", 0) != 0);
    }

    // First match wins.
    CHECK(hint(Os::MacOS, {"brew", "port"}).command == "brew install ffmpeg");
    CHECK(hint(Os::Windows, {"choco", "scoop", "winget"}).command == "winget install Gyan.FFmpeg");
    CHECK(hint(Os::Windows, {"choco", "scoop"}).command == "scoop install ffmpeg");
    CHECK(hint(Os::Linux, {"zypper", "pacman", "dnf"}).command == "sudo dnf install ffmpeg-free");
    CHECK(hint(Os::Linux, {"apt", "dnf"}).command == "sudo apt install ffmpeg");
    // A manager of another platform does not match.
    CHECK(hint(Os::Linux, {"brew"}).command.empty());
    CHECK(hint(Os::MacOS, {"apt"}).command.empty());

    // No manager: no command, the URL, and a summary that says what to do.
    for (Os os : {Os::MacOS, Os::Windows, Os::Linux}) {
        InstallHint h = hint(os, {});
        CHECK(h.command.empty());
        CHECK(h.url == url);
        CHECK(h.summary.rfind("ffmpeg was not found", 0) == 0);
        CHECK(hint(os, {}, false, true).summary.rfind("ffmpeg is too old", 0) == 0);
    }
    CHECK(hint(Os::MacOS, {}).summary.find("Homebrew") != std::string::npos);
    CHECK(hint(Os::MacOS, {}).summary.find("https://brew.sh") != std::string::npos);

    // Flatpak: the sandbox cannot see the host's ffmpeg, so no host command, whatever managers exist.
    for (Os os : {Os::MacOS, Os::Windows, Os::Linux}) {
        InstallHint h = hint(os, {"apt", "brew"}, true);
        CHECK(h.command.empty());
        CHECK(h.summary == "The Flatpak build cannot use the system's ffmpeg. Choose an ffmpeg program in a folder the app can read.");
        CHECK(h.summary.find("ffmpeg-full") == std::string::npos && h.summary.find("codecs-extra") == std::string::npos);
        CHECK(h.url == url);
        CHECK(hint(os, {}, true, true).summary == h.summary);   // too old reads the same: the tab's own line above says which
    }
}

#if !defined(_WIN32)

static void findOrder()
{
    const std::string root = tempDir("find");
    const std::string user = writeScript(root + "/user/myffmpeg", "exit 0");
    const std::string exeDir = root + "/app";
    const std::string beside = writeScript(exeDir + "/ffmpeg", "exit 0");
    const std::string dirA = root + "/a", dirB = root + "/b";
    const std::string inA = writeScript(dirA + "/ffmpeg", "exit 0");
    writeScript(dirB + "/ffmpeg", "exit 0");
    const std::string onPathDir = root + "/pathdir";
    const std::string onPath = writeScript(onPathDir + "/ffmpeg", "exit 0");

    const char* oldPath = std::getenv("PATH");
    const std::string saved = oldPath ? oldPath : "";
    setenv("PATH", (root + "/emptypath").c_str(), 1);   // a PATH that holds no ffmpeg: the real one must not leak in

    CHECK(findFfmpeg(user, exeDir, {dirA, dirB}) == user);                 // the user's path wins
    CHECK(findFfmpeg("", exeDir, {dirA, dirB}) == beside);                 // then next to the app
    CHECK(findFfmpeg(root + "/user/missing", exeDir, {dirA, dirB}) == beside);   // a user path that does not exist falls through
    CHECK(findFfmpeg(root + "/user", exeDir, {dirA, dirB}) == beside);     // a directory is not an executable
    CHECK(findFfmpeg("", root + "/nowhere", {dirA, dirB}) == inA);         // then the search dirs, in order
    CHECK(findFfmpeg("", "", {root + "/none", dirB, dirA}) == dirB + "/ffmpeg");
    CHECK(findFfmpeg("", "", {}) == "");
    CHECK(findFfmpeg("", "", {root + "/none"}) == "");

    // Not executable: skipped.
    const std::string plain = root + "/plain/ffmpeg";
    fs::create_directories(root + "/plain");
    { std::ofstream f(plain); f << "x"; }
    chmod(plain.c_str(), 0644);
    CHECK(findFfmpeg("", "", {root + "/plain"}) == "");
    CHECK(findFfmpeg(plain, "", {}) == "");

    // The macOS bundle: exeDir is Contents/MacOS, ffmpeg in Contents/Resources.
    const std::string res = writeScript(root + "/App.app/Contents/Resources/ffmpeg", "exit 0");
    fs::create_directories(root + "/App.app/Contents/MacOS");
    CHECK(fs::equivalent(findFfmpeg("", root + "/App.app/Contents/MacOS", {}), res));

    // PATH comes after the app and before the search dirs.
    setenv("PATH", (root + "/emptypath:" + onPathDir).c_str(), 1);
    CHECK(findFfmpeg("", "", {dirA}) == onPath);
    CHECK(findFfmpeg("", exeDir, {dirA}) == beside);

    setenv("PATH", saved.c_str(), 1);
}

static void runCaptureCases()
{
    const std::string root = tempDir("run");
    // Timeout: a 5 s sleep with a 200 ms limit.
    const std::string sleeper = writeScript(root + "/sleeper", "exec sleep 5");
    Clock::time_point t = Clock::now();
    ProcResult r = runCapture({sleeper}, 200);
    CHECK(r.started && r.timedOut && r.exitCode == -1);
    CHECK(msSince(t) < 2000);

    // The same when the script does not exec: the sleep it left behind holds the pipes, which must not stall the return.
    const std::string forker = writeScript(root + "/forker", "sleep 3\nexit 0");
    t = Clock::now();
    r = runCapture({forker}, 200);
    CHECK(r.started && r.timedOut);
    CHECK(msSince(t) < 2000);

    // Exit code and both streams.
    const std::string mixed = writeScript(root + "/mixed", "echo hello\necho oops >&2\nexit 7");
    r = runCapture({mixed}, 5000);
    CHECK(r.started && !r.timedOut && r.exitCode == 7);
    CHECK(r.out == "hello\n" && r.err == "oops\n");

    // A chatty child fills both pipes well past their capacity; it must neither deadlock nor lose bytes.
    const std::string chatty = writeScript(root + "/chatty",
        "head -c 400000 /dev/zero | tr '\\0' x\nhead -c 300000 /dev/zero | tr '\\0' y >&2\nexit 0");
    r = runCapture({chatty}, 10000);
    CHECK(r.started && !r.timedOut && r.exitCode == 0);
    CHECK(r.out.size() == 400000 && r.err.size() == 300000);

    // Not found.
    r = runCapture({root + "/does-not-exist"}, 1000);
    CHECK(!r.started);
    r = runCapture({}, 1000);
    CHECK(!r.started);
}

static void childCases()
{
    const std::string root = tempDir("child");
    std::string err;

    // Feeds a child that drains stdin: more than a pipe holds, so write() must wait for room, not fail.
    {
        const std::string sink = writeScript(root + "/sink", "cat >/dev/null\necho done >&2\nexit 0");
        Child c;
        CHECK(c.spawn({sink}, err));
        std::vector<char> block(1 << 20, 'q');
        CHECK(c.write(block.data(), block.size()));
        CHECK(c.write(block.data(), block.size()));
        c.closeInput();
        c.closeInput();                                   // idempotent
        CHECK(!c.write(block.data(), 16));                // after closeInput
        int code = -1;
        CHECK(c.wait(5000, code) && code == 0);
        CHECK(c.stderrTail() == "done");
    }

    // A dead child: write returns false and the process survives (SIGPIPE is ignored).
    {
        const std::string die = writeScript(root + "/die", "echo first >&2\necho second >&2\necho third >&2\nexit 3");
        Child c;
        CHECK(c.spawn({die}, err));
        int code = -1;
        CHECK(c.wait(5000, code) && code == 3);
        std::vector<char> block(1 << 16, 'q');
        bool ok = true;
        for (int i = 0; i < 4 && ok; ++i) ok = c.write(block.data(), block.size());
        CHECK(!ok);
        CHECK(c.stderrTail() == "first\nsecond\nthird");
        CHECK(c.stderrTail(2) == "second\nthird");
        CHECK(c.stderrTail(0).empty());
        int again = -1;
        CHECK(c.wait(0, again) && again == 3);            // wait is repeatable
    }

    // A child that exits while we are still writing a pipe-full.
    {
        const std::string early = writeScript(root + "/early", "head -c 1000 >/dev/null\nexit 0");
        Child c;
        CHECK(c.spawn({early}, err));
        std::vector<char> block(4 << 20, 'q');
        Clock::time_point t = Clock::now();
        CHECK(!c.write(block.data(), block.size()));
        CHECK(msSince(t) < 5000);
    }

    // wait() with a timeout on a running child, then kill() reaps it.
    {
        const std::string sleeper = writeScript(root + "/sleeper", "exec sleep 30");
        Child c;
        CHECK(c.spawn({sleeper}, err));
        int code = 12345;
        Clock::time_point t = Clock::now();
        CHECK(!c.wait(150, code) && code == 12345);
        CHECK(msSince(t) >= 100 && msSince(t) < 3000);
        c.kill();
        CHECK(c.wait(0, code));                           // reaped: exited
        c.kill();                                         // a second kill is harmless
    }

    // abort() from another thread releases a write() that is blocked on a child that never reads.
    {
        const std::string stuck = writeScript(root + "/stuck", "exec sleep 30");
        Child c;
        CHECK(c.spawn({stuck}, err));
        std::atomic<int> result{-1};
        std::thread w([&] {
            std::vector<char> block(16 << 20, 'q');
            result = c.write(block.data(), block.size()) ? 1 : 0;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(result.load() == -1);                       // still blocked
        Clock::time_point t = Clock::now();
        c.abort();
        w.join();
        CHECK(result.load() == 0);
        CHECK(msSince(t) < 3000);
        CHECK(!c.write("x", 1));                          // stays failed
        int code = 0;
        CHECK(c.wait(3000, code));                        // the aborted child is reaped by wait()
    }

    // abort() racing wait() and kill() from another thread: no crash, child always reaped, repeated.
    for (int i = 0; i < 6; ++i) {
        const std::string sl = writeScript(root + "/sleeper3", "exec sleep 30");
        Child c;
        CHECK(c.spawn({sl}, err));
        std::atomic<bool> go{false};
        std::thread a([&] {
            while (!go.load()) {}
            for (int k = 0; k < 20; ++k) c.abort();
        });
        go = true;
        int code = 0;
        if (i % 2) {
            CHECK(c.wait(5000, code));   // abort kills the child, so wait sees it exit
        } else {
            c.kill();
            CHECK(c.wait(0, code));
        }
        a.join();   // the contract: no abort() in flight when the Child is destroyed
    }

    // Destroying a Child with a live child kills it and returns promptly; abort() before spawn is harmless.
    {
        const std::string sleeper = writeScript(root + "/sleeper2", "exec sleep 30");
        Clock::time_point t = Clock::now();
        {
            Child c;
            c.abort();
            Child d;
            CHECK(d.spawn({sleeper}, err));
            CHECK(!d.spawn({sleeper}, err));              // already spawned
        }
        CHECK(msSince(t) < 3000);
    }

    // Spawn failures, and calls on a Child that never spawned.
    {
        Child c;
        CHECK(!c.spawn({root + "/does-not-exist"}, err) && !err.empty());
        CHECK(!c.spawn({}, err));
        int code = 0;
        CHECK(!c.write("x", 1));
        CHECK(!c.wait(0, code));
        c.closeInput();
        c.kill();
        CHECK(c.stderrTail().empty());
    }

    // stderr is bounded: a flood keeps only the tail.
    {
        const std::string flood = writeScript(root + "/flood", "i=0\nwhile [ $i -lt 3000 ]; do echo \"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx $i\" >&2; i=$((i+1)); done\nexit 0");
        Child c;
        CHECK(c.spawn({flood}, err));
        int code = -1;
        CHECK(c.wait(20000, code) && code == 0);
        CHECK(c.stderrTail(1) == "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx 2999");
    }
}

static void probeWithFakeFfmpeg()
{
    const std::string root = tempDir("probe");
    const std::string enc = "Encoders:\n V..... = Video\n ------\n V....D libx264              x\n V....D ffv1                 y\n V....D h264_nvenc           z\n";
    auto fake = [&](const std::string& name, const std::string& versionLine) {
        std::string body =
            "case \"$1\" in\n"
            "  -version) echo '" + versionLine + "'; exit 0;;\n"
            "esac\n"
            "for a in \"$@\"; do case \"$a\" in -encoders) printf '%s' '" + enc + "'; exit 0;; esac; done\n"
            "for a in \"$@\"; do case \"$a\" in h264_nvenc) echo 'Cannot load libcuda.so.1' >&2; echo 'Error initializing output stream' >&2; exit 1;; esac; done\n"
            "exit 0";
        return writeScript(root + "/" + name, body);
    };

    FfmpegInfo info;
    CHECK(probeFfmpeg(fake("ff61", "ffmpeg version 6.1.1 Copyright"), info));
    CHECK(info.version.known && info.version.major == 6 && !info.tooOld);
    CHECK(info.encoders.count("libx264") && info.encoders.count("h264_nvenc") && info.encoders.size() == 3);
    CHECK(info.path.size() > 0);

    CHECK(probeFfmpeg(fake("ff44", "ffmpeg version 4.4.2-0ubuntu0.22.04.1 Copyright"), info) && info.tooOld);
    CHECK(probeFfmpeg(fake("ff50", "ffmpeg version 5.0.3 Copyright"), info) && info.tooOld);
    CHECK(probeFfmpeg(fake("ff51", "ffmpeg version 5.1 Copyright"), info) && !info.tooOld);
    CHECK(probeFfmpeg(fake("ffgit", "ffmpeg version N-109542-gabc123 Copyright"), info) && !info.version.known && !info.tooOld);

    // The hardware test: a failing encoder is Unusable with the last stderr line as the reason; a working one is Usable.
    CHECK(probeFfmpeg(fake("ff61b", "ffmpeg version 6.1.1"), info));
    testHardwareEncoder(info, "h264_nvenc");
    CHECK(info.hw["h264_nvenc"].first == HwState::Unusable);
    CHECK(info.hw["h264_nvenc"].second == "Error initializing output stream");
    testHardwareEncoder(info, "libx264");
    CHECK(info.hw["libx264"].first == HwState::Usable);
    testHardwareEncoder(info, "h264_vaapi");   // not listed
    CHECK(info.hw["h264_vaapi"].first == HwState::Unusable);
    CHECK(resolveEncoder("auto-h264", info) == "libx264");

    // A program that is not an ffmpeg, one that fails, and one that is missing.
    CHECK(!probeFfmpeg(writeScript(root + "/bad", "exit 1"), info));
    CHECK(!probeFfmpeg(root + "/missing", info));
    // Not an ffmpeg: no "ffmpeg version" line, or a version line but no encoders.
    CHECK(!probeFfmpeg(writeScript(root + "/odd", "echo hello"), info));
    CHECK(!probeFfmpeg(writeScript(root + "/noenc", "echo 'ffmpeg version 6.1 Copyright'"), info));
    CHECK(!probeFfmpeg(writeScript(root + "/nover", "echo 'something version 6.1'\nprintf ' ------\\n V....D libx264 x\\n'"), info));

    // A hardware encoder that hangs is Unusable ("timed out"); skipped here, the 10 s limit would slow the suite.
}

// The hardware test encodes with the arguments a recording uses: an encoder that rejects one of them is Unusable, and `auto` goes on
// to the software one.  An x86 VideoToolbox, for one, refuses -q:v ("qscale not available").
static void hardwareTestUsesRealArguments()
{
    const std::string root = tempDir("realargs");
    const std::string log = root + "/args.log";
    const std::string enc =
        "Encoders:\n V..... = Video\n ------\n V....D libx264              x\n V....D h264_videotoolbox    y\n V....D h264_vaapi           z\n";
    // Logs every encode's arguments (one per line), and fails on -q:v like an x86 VideoToolbox.
    const std::string body =
        "case \"$1\" in\n"
        "  -version) echo 'ffmpeg version 6.1.1'; exit 0;;\n"
        "esac\n"
        "for a in \"$@\"; do case \"$a\" in -encoders) printf '%s' '" + enc + "'; exit 0;; esac; done\n"
        "printf '%s\\n' \"$@\" > '" + log + "'\n"
        "for a in \"$@\"; do case \"$a\" in -q:v) echo 'Error: qscale not available for encoder' >&2; exit 1;; esac; done\n"
        "exit 0";
    const std::string ff = writeScript(root + "/ffmpeg", body);

    FfmpegInfo info;
    CHECK(probeFfmpeg(ff, info));
    info.hw["h264_vaapi"] = {HwState::Unusable, "no render node here"};   // (tested on its own below)
    testHardwareEncoder(info, "h264_videotoolbox");
    CHECK(info.hw["h264_videotoolbox"].first == HwState::Unusable);
    CHECK(info.hw["h264_videotoolbox"].second == "Error: qscale not available for encoder");
    CHECK(resolveEncoder("auto-h264", info) == "libx264");   // the next candidate

    // VAAPI: the device, the upload chain and the quality are in the test's command line.
    info.hw.erase("h264_vaapi");
    testHardwareEncoder(info, "h264_vaapi");
    CHECK(info.hw["h264_vaapi"].first == HwState::Usable);
    std::ifstream in(log);
    std::vector<std::string> seen;
    for (std::string line; std::getline(in, line);) seen.push_back(line);
    auto has = [&](const std::string& a) { return std::find(seen.begin(), seen.end(), a) != seen.end(); };
    CHECK(has("-vaapi_device") && has("/dev/dri/renderD128") && has("h264_vaapi") && has("-qp") && has("-frames:v"));
    bool chain = false;
    for (const std::string& a : seen) chain = chain || (a.find("format=nv12,hwupload") != std::string::npos);
    CHECK(chain);
    // Nothing of the file or the container: it encodes to nowhere.
    CHECK(has("null") && !has("-movflags") && !has("-c:a"));

    // The same argument list is what the free function builds.
    const std::vector<std::string> built = buildProbeArgs("h264_vaapi");
    CHECK(built == seen);
}

static void probeRealFfmpeg()
{
    const std::string ff = findFfmpeg("", "", ffmpegSearchDirs());
    if (ff.empty()) {
        std::printf("note: no ffmpeg on this machine; the real-ffmpeg probe is skipped\n");
        return;
    }
    FfmpegInfo info;
    CHECK(probeFfmpeg(ff, info));
    CHECK(info.encoders.count("ffv1"));
    CHECK(info.version.text.size() > 0);
}

static void packageManagers()
{
    // Nothing is run; with a PATH holding only our fake managers, exactly those are found.
    const std::string root = tempDir("mgr");
    writeScript(root + "/bin/apt", "exit 99");
    writeScript(root + "/bin/zypper", "exit 99");
    writeScript(root + "/bin/not-a-manager", "exit 99");
    const char* oldPath = std::getenv("PATH");
    const std::string saved = oldPath ? oldPath : "";
    setenv("PATH", (root + "/bin").c_str(), 1);
    std::set<std::string> m = detectPackageManagers();
    setenv("PATH", saved.c_str(), 1);
    CHECK(m.count("apt") && m.count("zypper") && !m.count("not-a-manager"));
    // The fixed locations are searched too, so a real brew/port may add to the set; the fakes must still be in it.
    CHECK(runningInFlatpak() == fs::exists("/.flatpak-info"));
}

#endif  // !_WIN32

int main()
{
    parseVersionCases();
    probeFlags();
    parseEncodersCases();
    resolveAuto();
    installHintTable();
#if !defined(_WIN32)
    findOrder();
    runCaptureCases();
    childCases();
    probeWithFakeFfmpeg();
    hardwareTestUsesRealArguments();
    probeRealFfmpeg();
    packageManagers();
#else
    std::printf("note: the fake-executable and child-process tests are POSIX-only and are not compiled on Windows\n");
#endif
    if (g_failures) {
        std::printf("FAIL %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_probe: all checks passed\n");
    return 0;
}
