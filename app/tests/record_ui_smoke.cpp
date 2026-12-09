// The pure side of the recording UI (#1261): the indicator text, the start / stop state machine, the encoder list, preset
// validation and the default output folder.  No window, no GL, no App.  (The menu items are tested in platform_test.cpp.)
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "record/path_utf8.h"
#include "record/record_flow.h"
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
    testFolder();
    if (g_failures) {
        std::printf("record_ui_smoke: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("record_ui_smoke: %d checks OK\n", g_checks);
    return 0;
}
