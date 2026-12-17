// The pure side of the recording UI (#1261): the indicator text, the start / stop state machine, the encoder list, preset
// validation and the default output folder.  No window, no GL, no App.  (The menu items are tested in platform_test.cpp.)
#include <SDL3/SDL.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "record/path_utf8.h"
#include "record/record_flow.h"
#include "platform/file_url.h"
#include "record/record_hotkeys.h"
#include "record_test_dir.h"

using namespace vj::rec;

static int g_checks = 0, g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static constexpr int64_t kSec = 1000000000LL;

static void testIndicator()
{
    Stats s;
    s.durationNs = (60 + 42) * kSec;   // 01:42
    CHECK(indicatorTail(s) == "01:42");
    CHECK(formatIndicator(s, false) == "REC 01:42");
    CHECK(formatIndicator(s, true) == "PAUSED 01:42");
    s.droppedFrames = 3;
    CHECK(formatIndicator(s, false) == "REC 01:42  3 dropped");
    s.droppedFrames = 1;
    s.skippedFrames = 2;
    CHECK(formatIndicator(s, true) == "PAUSED 01:42  3 dropped");   // dropped + skipped
    s.droppedFrames = s.skippedFrames = 0;
    CHECK(formatIndicator(s, false).find("dropped") == std::string::npos);

    // Time: the seconds are floored; 0 and negative read 00:00; an hour or more is H:MM:SS.
    CHECK(formatDuration(0) == "00:00");
    CHECK(formatDuration(-5 * kSec) == "00:00");
    CHECK(formatDuration(59 * kSec + 999999999LL) == "00:59");
    CHECK(formatDuration(3599 * kSec) == "59:59");
    CHECK(formatDuration(3600 * kSec) == "1:00:00");
    CHECK(formatDuration((2 * 3600 + 3 * 60 + 4) * kSec) == "2:03:04");

    // The other phases.
    CHECK(std::string(kIndicatorFinishing) == "Finishing\xE2\x80\xA6");
    CHECK(std::string(kIndicatorChecking) == "Checking ffmpeg\xE2\x80\xA6");
    s.durationNs = 5 * kSec;
    CHECK(indicatorText(Phase::Idle, s, false).empty());
    CHECK(indicatorText(Phase::Checking, s, false) == kIndicatorChecking);
    CHECK(indicatorText(Phase::Finishing, s, true) == kIndicatorFinishing);   // no timer, paused or not
    CHECK(indicatorText(Phase::Recording, s, false) == "REC 00:05");
    CHECK(indicatorText(Phase::Recording, s, true) == "PAUSED 00:05");
}

static void testFlow()
{
    // No game: say so, whatever else.
    {
        Flow f;
        CHECK(f.toggle(false, true) == FlowAct::NeedGame && f.phase() == Phase::Idle);
        CHECK(f.toggle(false, false) == FlowAct::NeedGame && f.phase() == Phase::Idle);
    }
    // ffmpeg already checked: start at once; a failed start leaves Idle; a good one Recording.
    {
        Flow f;
        CHECK(f.toggle(true, true) == FlowAct::StartNow && f.phase() == Phase::Idle);
        f.started(false);
        CHECK(f.phase() == Phase::Idle && !f.canPause());
        CHECK(f.toggle(true, true) == FlowAct::StartNow);
        f.started(true);
        CHECK(f.phase() == Phase::Recording && f.canPause());
        // Stop: Finishing at once; everything is ignored until the helper thread is joined.
        CHECK(f.toggle(true, true) == FlowAct::StopNow && f.phase() == Phase::Finishing);
        CHECK(!f.canPause());
        CHECK(f.toggle(true, true) == FlowAct::Ignored && f.phase() == Phase::Finishing);
        CHECK(f.toggle(false, false) == FlowAct::Ignored);
        CHECK(f.failed() == FlowAct::None && f.phase() == Phase::Finishing);   // a failure while finishing is not a second stop
        f.finished();
        CHECK(f.phase() == Phase::Idle);
    }
    // First use: check, then start when the check arrives.
    {
        Flow f;
        CHECK(f.toggle(true, false) == FlowAct::BeginCheck && f.phase() == Phase::Checking && f.wantStart());
        CHECK(f.checkDone(true) == true && f.phase() == Phase::Idle && !f.wantStart());
        f.started(true);
        CHECK(f.phase() == Phase::Recording);
    }
    // Toggle while Checking withdraws the start; the check still finishes, and starts nothing.
    {
        Flow f;
        f.toggle(true, false);
        CHECK(f.toggle(true, false) == FlowAct::CancelStart && f.phase() == Phase::Checking && !f.wantStart());
        CHECK(f.checkDone(true) == false && f.phase() == Phase::Idle);
    }
    // ... and a third toggle asks again.
    {
        Flow f;
        f.toggle(true, false);
        f.toggle(true, false);
        CHECK(f.toggle(true, false) == FlowAct::None && f.wantStart());
        CHECK(f.checkDone(true) == true);
    }
    // #1285: the request owns its mode.  Stream -> Cancel -> Record before the check ends records; it never streams.
    {
        Flow f;
        CHECK(f.toggle(true, false, true) == FlowAct::BeginCheck && f.stream());
        CHECK(f.toggle(true, false, false) == FlowAct::CancelStart && !f.wantStart() && !f.stream());
        CHECK(f.toggle(true, false, false) == FlowAct::None && f.wantStart() && !f.stream());
        CHECK(f.checkDone(true) == true && !f.stream());
    }
    // A recording press while a stream start waits is a cancel, not a conversion.
    {
        Flow f;
        f.toggle(true, false, true);
        CHECK(f.toggle(true, false, false) == FlowAct::CancelStart && !f.stream());
        CHECK(f.checkDone(true) == false && !f.stream());
    }
    // Cancel, then ask for the stream again: the stream.
    {
        Flow f;
        f.toggle(true, false, true);
        f.toggle(true, false, true);
        CHECK(f.toggle(true, false, true) == FlowAct::None && f.wantStart() && f.stream());
        CHECK(f.checkDone(true) == true && f.stream());
    }
    // A background check (the tab's) with no start behind it: a recording press arms a recording.
    {
        Flow f;
        f.beginBackgroundCheck();
        CHECK(!f.stream());
        f.toggle(true, false, false);
        CHECK(f.wantStart() && !f.stream());
    }
    // The game closing or a failed check withdraws the stream too.
    {
        Flow f;
        f.toggle(true, false, true);
        f.contentChanged();
        CHECK(!f.stream() && !f.wantStart());
        Flow g;
        g.toggle(true, false, true);
        CHECK(g.checkDone(false) == false && !g.stream());
        Flow h;
        h.toggle(true, false, true);
        h.toggle(false, false, true);   // no game
        CHECK(!h.stream() && !h.wantStart());
    }
    // The tab's check, then the user presses Start while it runs: the start waits for it.
    {
        Flow f;
        f.beginBackgroundCheck();
        CHECK(f.phase() == Phase::Checking && !f.wantStart());
        CHECK(f.toggle(true, false) == FlowAct::None && f.wantStart());
        CHECK(f.checkDone(true) == true);
    }
    // The game went away while checking: no start.
    {
        Flow f;
        f.toggle(true, false);
        CHECK(f.checkDone(false) == false && f.phase() == Phase::Idle);
        CHECK(f.checkDone(true) == false);   // not Checking any more: nothing happens
    }
    // The game was closed or replaced by another while checking: the start asked for the old one is withdrawn, the check carries on.
    {
        Flow f;
        CHECK(f.toggle(true, false) == FlowAct::BeginCheck);
        f.contentChanged();
        CHECK(!f.wantStart() && f.phase() == Phase::Checking);
        CHECK(f.checkDone(true) == false && f.phase() == Phase::Idle);
        CHECK(f.toggle(true, true) == FlowAct::StartNow);   // the next request starts normally
    }
    // A failure while recording stops it, once.
    {
        Flow f;
        f.toggle(true, true);
        f.started(true);
        CHECK(f.failed() == FlowAct::StopNow && f.phase() == Phase::Finishing);
        CHECK(f.failed() == FlowAct::None);
        f.finished();
        CHECK(f.phase() == Phase::Idle);
    }
    // A synchronous stop (content close, quit) puts it back to Idle from anywhere.
    {
        Flow f;
        f.toggle(true, false);
        f.reset();
        CHECK(f.phase() == Phase::Idle && !f.wantStart());
        f.toggle(true, true);
        f.started(true);
        f.reset();
        CHECK(f.phase() == Phase::Idle && !f.canPause());
    }
    // started(true) from anywhere but Idle is a bug, but must not leave Finishing.
    {
        Flow f;
        f.toggle(true, true);
        f.started(true);
        f.toggle(true, true);
        f.started(true);
        CHECK(f.phase() == Phase::Finishing);
    }
}

static FfmpegInfo fakeInfo()
{
    FfmpegInfo i;
    i.path = "/usr/bin/ffmpeg";
    i.encoders = {"libx264", "libx265", "ffv1", "prores_ks", "libsvtav1", "png", "aac", "flac",
                  "h264_videotoolbox", "h264_nvenc", "hevc_nvenc", "libopus"};
    i.hw["h264_nvenc"] = {HwState::Unusable, "Cannot load nvcuda.dll"};
    i.hw["hevc_nvenc"] = {HwState::Usable, ""};
    return i;
}

static const EncoderChoice* findChoice(const std::vector<EncoderChoice>& v, const std::string& value)
{
    for (const EncoderChoice& c : v)
        if (c.value == value) return &c;
    return nullptr;
}

static void testEncoderChoices()
{
    CHECK(isHardwareEncoder("h264_videotoolbox") && isHardwareEncoder("hevc_nvenc") && isHardwareEncoder("av1_qsv") &&
          isHardwareEncoder("h264_amf") && isHardwareEncoder("h264_vaapi") && isHardwareEncoder("h264_mf"));
    CHECK(!isHardwareEncoder("libx264") && !isHardwareEncoder("ffv1") && !isHardwareEncoder("auto-h264") && !isHardwareEncoder(""));

    const FfmpegInfo info = fakeInfo();
    const std::vector<EncoderChoice> v = encoderChoices(info);
    CHECK(!v.empty());
    // The automatic picks come first.
    CHECK(v.size() >= 2 && v[0].value == "auto-h264" && v[1].value == "auto-hevc" && v[0].enabled && !v[0].hardware);
    // Only what this ffmpeg has: no libvpx, no aac (an audio encoder).
    CHECK(!findChoice(v, "libvpx-vp9") && !findChoice(v, "aac") && !findChoice(v, "h264_qsv"));
    // Software: usable, plain names.
    const EncoderChoice* x = findChoice(v, "libx264");
    CHECK(x && x->enabled && !x->hardware && !x->checking && x->label.find("libx264") != std::string::npos);
    CHECK(findChoice(v, "ffv1") && findChoice(v, "prores_ks") && findChoice(v, "libsvtav1") && findChoice(v, "png"));
    // Hardware: tested usable, tested unusable (greyed, labelled with the reason), and untested ("checking…").
    const EncoderChoice* ok = findChoice(v, "hevc_nvenc");
    CHECK(ok && ok->hardware && ok->enabled && !ok->checking);
    const EncoderChoice* bad = findChoice(v, "h264_nvenc");
    CHECK(bad && bad->hardware && !bad->enabled && !bad->checking && bad->label.find("Cannot load nvcuda.dll") != std::string::npos);
    const EncoderChoice* wait = findChoice(v, "h264_videotoolbox");
    CHECK(wait && wait->hardware && !wait->enabled && wait->checking && wait->label.find("checking\xE2\x80\xA6") != std::string::npos);
    // Order: automatic, then hardware, then software.
    size_t lastHw = 0, firstSw = v.size();
    for (size_t i = 2; i < v.size(); ++i) {
        if (v[i].hardware) lastHw = i;
        else if (firstSw == v.size()) firstSw = i;
    }
    CHECK(lastHw < firstSw);

    const std::vector<std::string> todo = untestedHardware(info);
    CHECK(todo.size() == 1 && todo[0] == "h264_videotoolbox");
    FfmpegInfo done = info;
    done.hw["h264_videotoolbox"] = {HwState::Usable, ""};
    CHECK(untestedHardware(done).empty());
    // Nothing in ffmpeg: the automatic picks only (they are unusable, but listed; the start says why).
    FfmpegInfo none;
    none.path = "ffmpeg";
    none.encoders = {"aac"};
    const std::vector<EncoderChoice> n = encoderChoices(none);
    CHECK(n.size() == 2 && n[0].value == "auto-h264" && n[1].value == "auto-hevc");
}

// chooseEncoder walks past a hardware encoder whose test fails.  The "ffmpeg" here does not exist, so every test of a
// hardware encoder fails at once (no process runs).
static void testChooseEncoder()
{
    FfmpegInfo info;
    info.path = "/nonexistent/vj-no-ffmpeg";
    info.encoders = {"h264_nvenc", "libx264", "hevc_nvenc"};
    CHECK(chooseEncoder("auto-h264", info) == "libx264");
    CHECK(info.hw.count("h264_nvenc") && info.hw["h264_nvenc"].first == HwState::Unusable);   // tested on the way, kept
    CHECK(!info.hw.count("hevc_nvenc"));                                                       // not on the way
    CHECK(chooseEncoder("libx264", info) == "libx264");
    CHECK(chooseEncoder("h264_nvenc", info).empty());                                          // asked for by name, unusable
    CHECK(chooseEncoder("auto-hevc", info).empty());                                           // libx265 is not there
    CHECK(info.hw.count("hevc_nvenc") && info.hw["hevc_nvenc"].first == HwState::Unusable);
    CHECK(chooseEncoder("libvpx-vp9", info).empty());                                          // not in this ffmpeg
}

static void testContainerExtension()
{
    const Preset share = builtinPresets().front();   // Share (H.264 MP4)
    std::string f, err;
    f = "clip.mp4";
    CHECK(applyContainerExtension(f, share, err) && f == "clip.mp4");
    f = "clip.MP4";
    CHECK(applyContainerExtension(f, share, err) && f == "clip.MP4");   // case does not matter
    f = "clip";
    CHECK(applyContainerExtension(f, share, err) && f == "clip.mp4");
    f = "/some.dir/clip";   // a dot in a folder is not an extension
    CHECK(applyContainerExtension(f, share, err) && f == "/some.dir/clip.mp4");
    f = "clip.mkv";
    CHECK(!applyContainerExtension(f, share, err) && err == "--record: clip.mkv ends in .mkv but the preset writes .mp4");
    f = "clip.Mov";
    CHECK(!applyContainerExtension(f, share, err) && err == "--record: clip.Mov ends in .Mov but the preset writes .mp4");
    Preset images = share;
    images.container = "images";
    f = "frames.d";
    CHECK(applyContainerExtension(f, images, err) && f == "frames.d");   // a folder name: no check, nothing appended
    f = "frames";
    CHECK(applyContainerExtension(f, images, err) && f == "frames");
}

static void testPresetErrors()
{
    Preset p = builtinPresets().front();
    p.name = "Mine";
    p.builtin = false;
    CHECK(presetErrors(p).empty());
    for (const Preset& b : builtinPresets()) CHECK(presetErrors(b).empty());   // the built-ins pass their own rules

    Preset q = p;
    q.name = "";
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.container = "avi";
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.videoEncoder = "";
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.quality = -1;
    CHECK(presetErrors(q).size() == 1);
    q.quality = 64;
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.bitrateKbps = -3;
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.scaleMultiple = 9;
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.fps = -1;
    CHECK(presetErrors(q).size() == 1);
    q.fps = 500;
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.audioKbps = -1;
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.container = "images";
    q.imageFormat = "gif";
    CHECK(presetErrors(q).size() == 1);
    q = p;
    q.extraArgs = "-x\n-y";   // one line only
    CHECK(presetErrors(q).size() == 1);
    // WebM holds only VP8 / VP9 / AV1 video and Opus / Vorbis audio.  The video and the audio are told apart; other containers
    // are not judged.
    q = p;
    q.container = "webm";
    q.videoEncoder = "libvpx-vp9";
    q.audioCodec = "libopus";
    CHECK(presetErrors(q).empty());
    q.videoEncoder = "libsvtav1";
    CHECK(presetErrors(q).empty());
    q.videoEncoder = "av1_nvenc";
    q.audioCodec = "libvorbis";
    CHECK(presetErrors(q).empty());
    q.videoEncoder = "prores_ks";   // the finding: WebM with ProRes
    q.audioCodec = "libopus";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "auto-h264";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "libx264";   // what the encoder setting makes of a WebM preset
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "libvpx-vp9";
    q.audioCodec = "aac";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "libx264";
    CHECK(presetErrors(q).size() == 2);
    q.container = "mkv";   // Matroska and the rest hold these
    CHECK(presetErrors(q).empty());
    q.container = "mov";
    q.videoEncoder = "prores_ks";
    CHECK(presetErrors(q).empty());
    // Several problems: several lines.
    q = p;
    q.name = "";
    q.quality = 99;
    CHECK(presetErrors(q).size() == 2);
    CHECK(containerChoices().size() == 5 && containerChoices().front() == "mp4");
}

// The speed word and the extra arguments are judged like the other fields (#1277).
static void testSpeedAndExtraErrors()
{
    Preset p = builtinPresets().front();
    p.name = "Mine";
    p.builtin = false;
    Preset q = p;
    q.speed = "p3";   // NVENC's word, on an encoder that is not known yet (the auto pick may become x264)
    CHECK(presetErrors(q).size() == 1 && presetErrors(q)[0].find("p3") != std::string::npos);
    q.videoEncoder = "h264_nvenc";
    CHECK(presetErrors(q).empty());
    q.speed = "p9";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "libsvtav1";
    q.speed = "8";
    CHECK(presetErrors(q).empty());
    q.speed = "14";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "libx265";
    q.speed = "5";
    CHECK(presetErrors(q).size() == 1);
    q.videoEncoder = "h264_videotoolbox";   // takes no speed: the word is not passed, and not an error
    q.speed = "bogus";
    CHECK(presetErrors(q).empty());
    q.container = "images";   // an image sequence has no speed at all
    q.videoEncoder = "libx264";
    CHECK(presetErrors(q).empty());

    q = p;
    q.extraArgs = "-metadata title=\"Two Words\" -shortest";
    CHECK(presetErrors(q).empty());
    q.extraArgs = "-metadata title=\"Two Words";   // an unclosed quote is not an error
    CHECK(presetErrors(q).empty());
    q.extraArgs = "-metadata artist=O'Brien -i C:\\dir\\";
    CHECK(presetErrors(q).empty());
    q.extraArgs = "-a\n-b";   // the one-line rule says so once, not twice
    CHECK(presetErrors(q).size() == 1);
}

// A preset read from the user's file is held to the rules of an edited one: listed, but it says why it cannot start (#1277).
static void testLoadedPresetsAreChecked()
{
    namespace fs = std::filesystem;
    const fs::path dir = vj::rectest::makeTestDir("vj_record_ui_smoke", "loaded");
    const std::string file = pathToUtf8(dir) + "/recording-presets.ini";
    {
        PresetStore st(file);
        Preset good = builtinPresets().front();
        good.name = "Fine";
        good.builtin = false;
        Preset bad = good;
        bad.name = "Hand edited";
        bad.quality = 99;        // out of range
        bad.container = "webm";   // with H.264 and AAC
        std::string err;
        CHECK(st.save(good, err) && st.save(bad, err));   // the store keeps whatever it is given; the screens check
    }
    PresetStore again(file);   // "loaded from disk"
    const Preset* good = again.find("Fine");
    const Preset* bad = again.find("Hand edited");
    CHECK(good && bad);
    if (!good || !bad) return;
    CHECK(presetBlockReason(*good).empty() && presetChoiceLabel(*good) == "Fine");
    CHECK(!presetBlockReason(*bad).empty() && presetChoiceLabel(*bad) == "Hand edited  (needs fixing)");
    CHECK(presetBlockReason(*bad) == presetErrors(*bad).front());
    CHECK(presetChoiceLabel(builtinPresets().front()) == builtinPresets().front().name + "  (built in)");
    // The label follows the encoder override, as the errors shown and Start do: broken only by its stored encoder, fine under the
    // override, and the reverse.
    {
        Preset p = builtinPresets().front();
        p.builtin = false;
        p.name = "WebM";
        p.container = "webm";
        p.videoEncoder = "libx264";   // not a WebM encoder
        p.audioCodec = "libopus";
        CHECK(!presetBlockReason(p).empty() && presetChoiceLabel(p) == "WebM  (needs fixing)");
        CHECK(presetChoiceLabel(p, "libvpx-vp9") == "WebM" && presetBlockReason(withEncoderOverride(p, "libvpx-vp9")).empty());
        CHECK(presetChoiceLabel(p, "") == presetChoiceLabel(p));
        Preset n = builtinPresets().front();
        n.builtin = false;
        n.name = "Nv";
        n.videoEncoder = "h264_nvenc";
        n.speed = "p3";
        CHECK(presetBlockReason(n).empty() && presetChoiceLabel(n) == "Nv");
        CHECK(presetChoiceLabel(n, "libx264") == "Nv  (needs fixing)");   // libx264 takes no p3
        CHECK(withEncoderOverride(n, "libx264").videoEncoder == "libx264" && withEncoderOverride(n, "").videoEncoder == "h264_nvenc");
    }
    CHECK(again.all().size() == builtinPresets().size() + 2);   // both stay listed (and so editable)
    // Fixing it in the editor and saving makes it usable.
    Preset fixed = *bad;
    fixed.quality = 20;
    fixed.container = "mp4";
    std::string err;
    CHECK(presetErrors(fixed).empty() && again.save(fixed, err));
    CHECK(presetBlockReason(*again.find("Hand edited")).empty());
}

// The menu says Resume the moment the pause was asked for; the saved-notice and folder helpers.
static void testSmallDecisions()
{
    CHECK(pauseRequestShown(Phase::Recording, true) && !pauseRequestShown(Phase::Recording, false));
    CHECK(!pauseRequestShown(Phase::Idle, true) && !pauseRequestShown(Phase::Finishing, true) && !pauseRequestShown(Phase::Checking, true));

    CHECK(savedToastText("/home/u/Videos/Virtual Jaguar/Zool 2026-01-02 03.04.05.mp4", false) == "Saved Zool 2026-01-02 03.04.05.mp4");
    CHECK(savedToastText("/home/u/Videos/Virtual Jaguar/Zool.mp4", true) == "Saved Zool.mp4 in /home/u/Videos/Virtual Jaguar");
    CHECK(savedToastText("C:\\Users\\u\\Videos\\Zool.mkv", true) == "Saved Zool.mkv in C:\\Users\\u\\Videos");
    CHECK(savedToastText("Zool.mkv", true) == "Saved Zool.mkv");   // no folder part to name
    CHECK(savedToastText("/", true).find("Saved") == 0);
    CHECK(savedToastSeconds(true) > savedToastSeconds(false) && savedToastSeconds(false) > 0);

    CHECK(folderToOpen("/home/u/Videos/Virtual Jaguar/") == "/home/u/Videos/Virtual Jaguar");
    CHECK(folderToOpen("C:\\Clips\\") == "C:\\Clips");
    CHECK(folderToOpen("/") == "/" && folderToOpen("C:\\") == "C:\\" && folderToOpen("") == "");
    CHECK(folderToOpen("/a/b") == "/a/b");
#if !defined(_WIN32)
    {   // a relative folder is made absolute (the file manager's URL needs a path from the root)
        const std::string rel = folderToReveal("clips/session/");
        CHECK(rel.size() > 1 && rel[0] == '/' && rel.size() >= 13 && rel.compare(rel.size() - 13, 13, "clips/session") == 0);
        CHECK(folderToReveal("/home/u/Videos/") == "/home/u/Videos" && folderToReveal("").empty());
    }
#endif
    // The URL for it: plain absolute paths unchanged, everything else percent-encoded.
    CHECK(vj::platform::folderFileUrl("/home/u/Videos", false) == "file:///home/u/Videos");
    CHECK(vj::platform::folderFileUrl("/home/u/My Clips #1 100%", false) == "file:///home/u/My%20Clips%20%231%20100%25");
    CHECK(vj::platform::folderFileUrl("/a/b?c=d&e", false) == "file:///a/b%3Fc%3Dd%26e");
    CHECK(vj::platform::folderFileUrl("/home/u/\xC3\xA9t\xC3\xA9", false) == "file:///home/u/%C3%A9t%C3%A9");
    CHECK(vj::platform::folderFileUrl("C:\\Users\\me\\My Clips", true) == "file:///C:/Users/me/My%20Clips");
    CHECK(vj::platform::folderFileUrl("D:\\a#b", true) == "file:///D:/a%23b");
    CHECK(vj::platform::folderFileUrl("\\\\server\\share\\My Clips", true) == "file://server/share/My%20Clips");
}

// Quitting does not wait for a hardware test (#1277): the cancel flag ends the test in flight and the choice with it.
#if !defined(_WIN32)
static void testChooseEncoderCancel()
{
    namespace fs = std::filesystem;
    const fs::path dir = vj::rectest::makeTestDir("vj_record_ui_smoke", "cancel");
    const std::string ff = pathToUtf8(dir) + "/ffmpeg";
    { std::ofstream(ff) << "#!/bin/sh\nexec sleep 30\n"; }
    ::chmod(ff.c_str(), 0755);
    FfmpegInfo info;
    info.path = ff;
    info.encoders = {"h264_nvenc", "libx264"};
    std::atomic<bool> cancel{false};
    std::thread setter([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        cancel = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(chooseEncoder("auto-h264", info, &cancel).empty());   // not libx264: the answer is "stopped", not "next one"
    setter.join();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    CHECK(!info.hw.count("h264_nvenc"));   // no verdict was recorded
    // Already cancelled: no child is started at all.
    FfmpegInfo again;
    again.path = ff;
    again.encoders = {"h264_nvenc", "libx264"};
    CHECK(chooseEncoder("auto-h264", again, &cancel).empty() && !again.hw.count("h264_nvenc"));
    // Software needs no test, so it still resolves under a set flag.
    CHECK(chooseEncoder("libx264", again, &cancel) == "libx264");
}
#endif

// The recording keys (#1277): F12 and Shift+F12 by default, rebindable; read from and written to the config as text.
static void testHotKeys()
{
    const HotKey f12 = defaultRecordToggleKey(), sf12 = defaultRecordPauseKey();
    CHECK(f12.key == SDLK_F12 && f12.mods == 0 && sf12.key == SDLK_F12 && sf12.mods == kHotShift);
    CHECK(hotKeyToString(f12) == "F12" && hotKeyToString(sf12) == "Shift+F12" && hotKeyToString(HotKey{}).empty());
    // Matching is exact on modifiers: F12 is not Shift+F12, and the left / right keys count alike; Caps Lock and Num Lock are not modifiers.
    CHECK(hotKeyMatches(f12, SDLK_F12, 0) && !hotKeyMatches(f12, SDLK_F12, SDL_KMOD_LSHIFT) && !hotKeyMatches(f12, SDLK_F11, 0));
    CHECK(hotKeyMatches(sf12, SDLK_F12, SDL_KMOD_LSHIFT) && hotKeyMatches(sf12, SDLK_F12, SDL_KMOD_RSHIFT) &&
          hotKeyMatches(sf12, SDLK_F12, SDL_KMOD_SHIFT) && !hotKeyMatches(sf12, SDLK_F12, SDL_KMOD_LSHIFT | SDL_KMOD_LCTRL));
    CHECK(hotKeyMatches(f12, SDLK_F12, SDL_KMOD_CAPS | SDL_KMOD_NUM) && !hotKeyMatches(HotKey{}, 0, 0));
    CHECK(hotModsFromSdl(SDL_KMOD_LCTRL | SDL_KMOD_RALT | SDL_KMOD_LGUI) == (kHotCtrl | kHotAlt | kHotGui));

    // Text form: round trip, case, other spellings, and what is refused.
    HotKey k;
    for (const char* text : {"F12", "Shift+F12", "Ctrl+R", "Ctrl+Alt+F9", "Shift+Ctrl+Alt+Gui+F5", "Alt+Return", "Ctrl+Space", "F1", "Ctrl+Shift+Home"}) {
        CHECK(parseHotKey(text, k));
        const std::string back = hotKeyToString(k);
        HotKey again;
        CHECK(parseHotKey(back, again) && again == k);
    }
    CHECK(parseHotKey("shift+f12", k) && k == sf12);
    CHECK(parseHotKey("Control+Shift+F2", k) && k.mods == (kHotCtrl | kHotShift) && k.key == SDLK_F2);
    CHECK(parseHotKey("Cmd+F7", k) && k.mods == kHotGui);
    CHECK(parseHotKey("Ctrl+r", k) && hotKeyToString(k) == "Ctrl+R");
    CHECK(hotKeyToString(HotKey{SDLK_F12, kHotGui | kHotCtrl | kHotAlt | kHotShift}) == "Shift+Ctrl+Alt+Gui+F12");   // fixed order
    const HotKey keep{SDLK_F3, 0};
    k = keep;
    CHECK(!parseHotKey("", k) && !parseHotKey("Shift+", k) && !parseHotKey("Bogus+F12", k) && !parseHotKey("Shift+Shift+F12", k) &&
          !parseHotKey("F99x", k) && !parseHotKey("Shift", k) && !parseHotKey("Ctrl+Alt", k) && !parseHotKey("+F12", k));
    CHECK(k == keep);   // untouched on failure

    // What may be a recording key: a function key, or a key with Ctrl / Alt / Cmd; not one the app uses; not the other recording key.
    const HotKey none{};
    CHECK(hotKeyProblem(f12, sf12).empty() && hotKeyProblem(sf12, f12).empty());   // the defaults pass
    CHECK(hotKeyProblem(HotKey{SDLK_F13, 0}, none).empty() && hotKeyProblem(HotKey{SDLK_F12, kHotCtrl | kHotShift}, none).empty());
    CHECK(hotKeyProblem(HotKey{SDLK_J, kHotCtrl}, none).empty() && hotKeyProblem(HotKey{SDLK_J, kHotAlt}, none).empty());
    CHECK(!hotKeyProblem(none, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_R, 0}, none).empty());                  // a plain letter is typed into the game
    CHECK(!hotKeyProblem(HotKey{SDLK_R, kHotShift}, none).empty());          // Shift alone does not help
    CHECK(!hotKeyProblem(HotKey{SDLK_LSHIFT, 0}, none).empty());             // a modifier by itself
    CHECK(hotKeyProblem(HotKey{SDLK_F11, 0}, none).find("fullscreen") != std::string::npos);
    CHECK(hotKeyProblem(HotKey{SDLK_F8, 0}, none).find("pause") != std::string::npos);
    CHECK(!hotKeyProblem(HotKey{SDLK_F5, 0}, none).empty() && !hotKeyProblem(HotKey{SDLK_ESCAPE, 0}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_R, kHotCtrl}, none).empty() && !hotKeyProblem(HotKey{SDLK_O, kHotGui}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_RETURN, kHotAlt}, none).empty());
    CHECK(!hotKeyProblem(f12, f12).empty());   // the same as the other
    // Reserved as handleHotkey matches: its Ctrl/Cmd shortcuts fire with any extra modifier, its F-keys whatever is held.
    CHECK(!hotKeyProblem(HotKey{SDLK_R, kHotCtrl | kHotShift}, none).empty() && !hotKeyProblem(HotKey{SDLK_O, kHotCtrl | kHotAlt}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_N, kHotGui | kHotShift | kHotAlt}, none).empty() && !hotKeyProblem(HotKey{SDLK_T, kHotCtrl | kHotShift | kHotAlt}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_F5, kHotCtrl}, none).empty() && !hotKeyProblem(HotKey{SDLK_F11, kHotShift | kHotAlt}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_RETURN, kHotAlt | kHotCtrl}, none).empty());
    for (uint32_t bare : {SDLK_UP, SDLK_DOWN, SDLK_LEFT, SDLK_RIGHT, SDLK_HOME, SDLK_END, SDLK_PAGEUP, SDLK_INSERT, SDLK_DELETE, SDLK_KP_5,
                          SDLK_KP_ENTER, SDLK_PRINTSCREEN, SDLK_PAUSE, SDLK_SPACE, SDLK_BACKSPACE})
        CHECK(!hotKeyProblem(HotKey{bare, 0}, none).empty());          // not function keys
    CHECK(hotKeyProblem(HotKey{SDLK_F13, 0}, none).empty() && hotKeyProblem(HotKey{SDLK_F24, 0}, none).empty());
    CHECK(hotKeyProblem(HotKey{SDLK_UP, kHotCtrl}, none).empty());   // with Ctrl any key is fine
    CHECK(hotKeyProblem(HotKey{SDLK_F12, kHotCtrl}, none).empty());
    // Held recording keys: the press, its repeats, its release and the snapshot are the app's; a key that reached the game keeps its release.
    {
        ConsumedKeys c;
        const uint32_t f12 = SDL_SCANCODE_F12, other = SDL_SCANCODE_J;
        CHECK(c.onDown(f12, false, true) && c.holds(f12) && c.held().size() == 1);
        CHECK(c.onDown(f12, true, false) && c.onDown(f12, true, false));          // the repeats of a consumed key
        CHECK(!c.onDown(other, false, false) && !c.onDown(other, true, false));    // a game key and its repeats go through
        CHECK(!c.onUp(other));                                                     // ... and so does its release
        CHECK(c.onUp(f12) && !c.holds(f12) && c.held().empty());                   // the consumed key's release is hidden once
        CHECK(!c.onUp(f12) && !c.onDown(f12, true, false));                        // then it is an ordinary key again
        CHECK(c.onDown(SDL_SCANCODE_F9 + 4, false, true) && c.onDown(f12, false, true) && c.held().size() == 2);   // a rebound key and the default
        c.clear();                                                                 // focus lost
        CHECK(c.held().empty() && !c.onUp(f12));
        CHECK(c.onDown(f12, false, true) && !c.onDown(f12, false, false) && !c.holds(f12));   // a fresh press that is not consumed starts over
    }
    CHECK(captureRoutesFirst(true, false) && !captureRoutesFirst(true, true) && !captureRoutesFirst(false, false));   // Ctrl+F12 is its own key (the match is exact on modifiers)
    CHECK(!captureWaitExpired(100, 100) && !captureWaitExpired(102, 100) && captureWaitExpired(103, 100));   // a rebind nobody draws any more is over
    // The library zoom, and the native menu's equivalents (read from platform/commands.cpp): cmd+p, cmd+s, cmd+alt+l, cmd+ctrl+f ...
    CHECK(!hotKeyProblem(HotKey{SDLK_0, kHotCtrl}, none).empty() && !hotKeyProblem(HotKey{SDLK_EQUALS, kHotGui}, none).empty() &&
          !hotKeyProblem(HotKey{SDLK_MINUS, kHotCtrl | kHotShift}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_P, kHotGui}, none).empty() && !hotKeyProblem(HotKey{SDLK_S, kHotCtrl}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_L, kHotGui | kHotAlt}, none).empty() && !hotKeyProblem(HotKey{SDLK_F, kHotGui | kHotCtrl}, none).empty());
    CHECK(!hotKeyProblem(HotKey{SDLK_Q, kHotGui}, none).empty() && !hotKeyProblem(HotKey{SDLK_W, kHotGui}, none).empty());
    CHECK(hotKeyProblem(HotKey{SDLK_P, kHotAlt}, none).empty() && hotKeyProblem(HotKey{SDLK_J, kHotCtrl}, none).empty());

    // From the settings: "" and anything unreadable or no longer allowed are the defaults; two equal keys give both defaults.
    HotKey t, p;
    recordKeysFromSettings("", "", t, p);
    CHECK(t == f12 && p == sf12);
    recordKeysFromSettings("Ctrl+F13", "Alt+F13", t, p);
    CHECK(t.key == SDLK_F13 && t.mods == kHotCtrl && p.key == SDLK_F13 && p.mods == kHotAlt);
    recordKeysFromSettings("nonsense", "F5", t, p);   // F5 is save state
    CHECK(t == f12 && p == sf12);
    recordKeysFromSettings("Ctrl+F13", "Ctrl+F13", t, p);
    CHECK(t == f12 && p == sf12);
    recordKeysFromSettings("Ctrl+J", "", t, p);
    CHECK(t.key == SDLK_J && p == sf12);
    CHECK(std::string(kRecordToggleKeySetting) == "record.key.toggle" && std::string(kRecordPauseKeySetting) == "record.key.pause");
    CHECK(!hotKeyLabel(f12).empty() && hotKeyLabel(HotKey{}) == "none");
    // The stream key (#1275): none unless set; never the toggle or pause key, never a key the app already uses.
    CHECK(std::string(kRecordStreamKeySetting) == "record.key.stream");
    CHECK(!streamKeyFromSetting("", f12, sf12).valid());
    CHECK(!streamKeyFromSetting("nonsense", f12, sf12).valid());
    CHECK(!streamKeyFromSetting("F5", f12, sf12).valid());          // save state
    CHECK(!streamKeyFromSetting("F12", f12, sf12).valid());         // the toggle key
    CHECK(!streamKeyFromSetting("Shift+F12", f12, sf12).valid());   // the pause key
    {
        const HotKey sk = streamKeyFromSetting("Ctrl+F13", f12, sf12);
        CHECK(sk.key == SDLK_F13 && sk.mods == kHotCtrl);
    }
}

static void testFolder()
{
    CHECK(recordingFolder("/media/clips", "/home/u/Videos/", false, "/data/") == "/media/clips/");
    CHECK(recordingFolder("/media/clips/", "/home/u/Videos/", false, "/data/") == "/media/clips/");
    CHECK(recordingFolder("C:\\Clips", "", false, "/data/") == "C:\\Clips\\");
    CHECK(recordingFolder("", "/home/u/Videos/", false, "/data/") == "/home/u/Videos/Virtual Jaguar/");
    CHECK(recordingFolder("", "/home/u/Videos", false, "/data/") == "/home/u/Videos/Virtual Jaguar/");   // SDL's has a separator; be safe
    CHECK(recordingFolder("", "/home/u/Videos/", true, "/app/data/") == "/app/data/recordings/");        // portable: beside the data
    CHECK(recordingFolder("", "", false, "/data/") == "/data/recordings/");                                // no Videos folder
    CHECK(recordingFolder("/media/clips", "", true, "/app/data/") == "/media/clips/");                     // a chosen folder wins
}

static std::string slurp(const std::filesystem::path& f)
{
    std::ifstream in(f, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
}

// The writable check makes and removes a file in the folder.  A file of the same name that was already there is somebody's: it
// stays, with its contents (the check used to open it for writing, which truncates, and then delete it).
static void testFolderWritable()
{
    namespace fs = std::filesystem;
    const fs::path dir = vj::rectest::makeTestDir("vj_record_ui_smoke");
    const std::string folder = pathToUtf8(dir) + "/";
    CHECK(folderWritable(folder));
    CHECK(fs::is_empty(dir));   // its own file is gone again

    const fs::path mine = dir / ".vj-write-test";
    {
        std::ofstream f(mine, std::ios::binary);
        f << "the user's notes";
    }
    CHECK(folderWritable(folder));
    CHECK(fs::exists(mine) && slurp(mine) == "the user's notes");
    CHECK(fs::directory_iterator(dir) != fs::directory_iterator() && std::distance(fs::directory_iterator(dir), fs::directory_iterator()) == 1);

    CHECK(!folderWritable(folder + "no-such-folder/"));   // nothing can be made there
    // a regular file where the folder should be
    CHECK(!folderWritable(pathToUtf8(mine) + "/"));
}

int main()
{
    testFolderWritable();
    testIndicator();
    testFlow();
    testEncoderChoices();
    testChooseEncoder();
    testContainerExtension();
    testPresetErrors();
    testSpeedAndExtraErrors();
    testLoadedPresetsAreChecked();
    testSmallDecisions();
#if !defined(_WIN32)
    testChooseEncoderCancel();
#endif
    testHotKeys();
    testFolder();
    if (g_failures) {
        std::printf("record_ui_smoke: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("record_ui_smoke: %d checks OK\n", g_checks);
    return 0;
}
