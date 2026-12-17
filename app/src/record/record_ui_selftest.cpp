// --record-ui-test (#1261): the windowed recording code paths, driven headless by hand.  Dev check only; split from record_ui.cpp
// because it is test scaffolding, not UI.  Compiled with the other src/record/ files, never in the Mac App Store edition.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

#include "app.h"
#include "record/path_utf8.h"
#include "record/record_flow.h"
#include "record/record_presets.h"
#include "record/record_ui_state.h"

namespace vj {

using recui::baseName;
using recui::dialogAsked;
using recui::ffmpegPicked;
using recui::folderPicked;

// ---- --record-ui-test ---------------------------------------------------------------------------------------------------------------

// Dev check, headless: the menu / F12 code paths of a window, driven by hand -- the flow, the ffmpeg job thread, the cache,
// the folder and file name, the start on the core's thread, pause, the helper-thread stop, the synchronous stop -- everything
// except ImGui and GL.  The UI thread's per-frame step (recordingFrame) is pumped by this loop in place of the main loop.
bool App::recordUiSelfTest(const CliArgs& a)
{
    recUiTest_ = true;
    recFolder_ = a.recordUiTest;
    recSource_ = "game";
    recCliSource_.clear();
    recPresetName_ = a.recordPreset;
    recEncoder_.clear();
    const bool ffmpeg = recordBackend_ != "null";
    const auto fail = [](const std::string& why) {
        std::fprintf(stderr, "record-ui: FAIL %s\n", why.c_str());
        return false;
    };
    const auto pump = [&](rec::Phase want, int timeoutMs) {
        for (int t = 0; t < timeoutMs && recFlow_.phase() != want; t += 10) {
            recordingFrame();
            SDL_Delay(10);
        }
        return recFlow_.phase() == want;
    };
    const auto frames = [&](unsigned n) {
        for (unsigned i = 0; i < n; i += 16) {
            runHeadlessFrames(std::min(16u, n - i));
            emuCall([this] { audio.clear(); });   // the dummy device drains in real time
            recordingFrame();
        }
    };
    const auto startsWith = [](const std::string& s, const char* p) { return s.rfind(p, 0) == 0; };
    const char* const kDot = "REC ";
    const char* const kBars = "PAUSED ";

    // 1. Start.  With ffmpeg: Checking first (a start asked again is withdrawn, and asked a third time it waits).
    toggleRecording();
    if (ffmpeg) {
        if (recFlow_.phase() != rec::Phase::Checking || recordIndicatorText() != rec::kIndicatorChecking) return fail("start did not begin the check");
        toggleRecording();
        if (recFlow_.phase() != rec::Phase::Checking || recFlow_.wantStart()) return fail("a second toggle did not withdraw the start");
        toggleRecording();
        if (!recFlow_.wantStart()) return fail("a third toggle did not ask again");
    }
    if (!pump(rec::Phase::Recording, 120000)) return fail("never reached Recording");
    const std::string first = recordOutPath_;

    // 2. Record, pause, resume.
    frames(48);
    if (!startsWith(recordIndicatorText(), kDot)) return fail("indicator while recording: " + recordIndicatorText());
    toggleRecordingPause();
    frames(32);
    if (recorder.state() != rec::State::Paused || !startsWith(recordIndicatorText(), kBars)) return fail("not paused: " + recordIndicatorText());
    toggleRecordingPause();
    frames(32);
    if (recorder.state() != rec::State::Recording || !startsWith(recordIndicatorText(), kDot)) return fail("not resumed: " + recordIndicatorText());

    // 3. Stop on the helper thread: Finishing at once, everything ignored, then Idle with the result reported.
    toggleRecording();
    if (recFlow_.phase() != rec::Phase::Finishing || recordIndicatorText() != rec::kIndicatorFinishing) return fail("stop did not begin finishing");
    toggleRecording();
    toggleRecordingPause();
    if (recFlow_.phase() != rec::Phase::Finishing) return fail("a request during Finishing was not ignored");
    if (!pump(rec::Phase::Idle, 60000)) return fail("never finished");
    if (!recordLast_.ok) return fail("the recording failed: " + recordLast_.error);
    if (ffmpeg) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(rec::pathFromUtf8(first), ec);
        if (ec || size == 0) return fail("no file at " + first);
    }

    // 4. A second recording from the cache, ended the way a content close ends it (synchronously).
    toggleRecording();
    if (recFlow_.phase() != rec::Phase::Recording) return fail("the second start did not go straight to Recording");
    frames(32);
    stopRecording();
    if (recFlow_.phase() != rec::Phase::Idle || !recordLast_.ok) return fail("the synchronous stop: " + recordLast_.error);
    const std::string second = recordOutPath_;
    if (ffmpeg && second == first) return fail("the second recording reused the first one's file name");

    // 4b. --record FILE in a window, with a preset saved in Settings that is not the default's: the file name is checked and
    // completed against THAT preset (a bare name gets .mkv, not .mp4; a name of another container is refused, nothing starts).
    if (ffmpeg) {
        const std::string mkvPreset = "Lossless (FFV1 + FLAC, MKV)";   // (FFV1 is built into every ffmpeg)
        const std::string saved = recPresetName_;
        const std::string cliBase = rec::pathToUtf8(rec::pathFromUtf8(a.recordUiTest) / "cli-clip");
        recPresetName_ = mkvPreset;
        recCliPath_ = cliBase;
        recUi().useCliPath = true;
        toggleRecording();
        if (recFlow_.phase() != rec::Phase::Recording) return fail("--record with a saved preset did not start");
        if (recordPath_ != cliBase + ".mkv") return fail("--record FILE did not take the saved preset's extension: " + recordPath_);
        frames(16);
        stopRecording();
        recCliPath_ = cliBase + ".mp4";   // the saved preset writes .mkv
        recUi().useCliPath = true;
        toggleRecording();
        if (recFlow_.phase() != rec::Phase::Idle || recordSession_) return fail("a --record name of another container still started");
        recCliPath_.clear();
        recUi().useCliPath = false;
        recPresetName_ = saved;
        recordLast_ = rec::CloseResult();
    }

    // 5. A folder that cannot be written: said so, nothing started.
    const std::string good = recFolder_;
    {   // a regular file stands where the folder's parent should be: no platform can make a folder under it
        const std::string notDir = rec::pathToUtf8(rec::pathFromUtf8(a.recordUiTest) / "vj-not-a-folder");
        if (SDL_IOStream* f = SDL_IOFromFile(notDir.c_str(), "wb")) SDL_CloseIO(f);
        recFolder_ = notDir + "/sub";
    }
    toggleRecording();
    recFolder_ = good;
    if (recFlow_.phase() != rec::Phase::Idle || recordSession_) return fail("a folder that cannot be made still started a recording");

    // 5b. A preset (or the encoder setting) names an encoder this ffmpeg does not have: nothing starts, the Recording tab opens.
    if (ffmpeg) {
        recEncoder_ = "vj_no_such_encoder";
        showSettings = false;
        devSelectTab.clear();
        toggleRecording();
        recEncoder_.clear();
        if (recFlow_.phase() != rec::Phase::Idle || recordSession_) return fail("an encoder this ffmpeg lacks still started a recording");
        if (!showSettings || devSelectTab != "Recording") return fail("the Recording tab did not open for a missing encoder");
        showSettings = false;
        devSelectTab.clear();
    }

    // 5c. Streaming (#1275), against the ingest the caller runs at --stream (tests/stream_loopback_test.py): a recording refuses a stream, a
    // stream starts through the same check, a paused game does not stop it (the picture is held and the stream stays LIVE), the recording
    // key does not stop it, and its own toggle does.
    if (ffmpeg && !a.stream.empty()) {
        toggleRecording();
        if (recFlow_.phase() != rec::Phase::Recording) return fail("the recording for the stream check did not start");
        toggleStreaming();
        if (streaming_ || recFlow_.phase() != rec::Phase::Recording) return fail("a stream started on top of a recording");
        stopRecording();
        if (recFlow_.phase() != rec::Phase::Idle || !recordLast_.ok) return fail("the recording before the stream: " + recordLast_.error);
        // #1285: Stream, cancel it, then press Record before the ffmpeg check ends: it records locally and never streams.
        discardFfmpegCache();
        toggleStreaming();
        if (recFlow_.phase() != rec::Phase::Checking || !recFlow_.wantStart() || !recFlow_.stream()) return fail("the stream start did not wait for the check");
        toggleStreaming();   // cancels
        if (recFlow_.wantStart() || recFlow_.stream() || streamIntent_) return fail("a cancelled stream start left its intent behind");
        toggleRecording();   // arms a RECORDING
        if (!recFlow_.wantStart() || recFlow_.stream() || streamIntent_) return fail("the recording press did not arm a recording");
        if (!pump(rec::Phase::Recording, 120000)) return fail("the recording after the cancelled stream never started");
        if (streaming_) return fail("the recording shortcut started a live stream after a cancelled stream start");
        stopRecording();
        if (recFlow_.phase() != rec::Phase::Idle || !recordLast_.ok) return fail("the recording after the cancelled stream: " + recordLast_.error);
        recordLast_ = rec::CloseResult();
        // A pending recording is not turned into a stream either.
        discardFfmpegCache();
        toggleRecording();
        toggleStreaming();
        if (recFlow_.stream() || !recFlow_.wantStart()) return fail("Start Streaming converted a pending recording");
        if (!pump(rec::Phase::Recording, 120000) || streaming_) return fail("the pending recording became a stream");
        stopRecording();
        if (recFlow_.phase() != rec::Phase::Idle) return fail("the pending recording did not stop");
        recordLast_ = rec::CloseResult();
        toggleStreaming();
        if (!pump(rec::Phase::Recording, 120000) || !streaming_) return fail("the stream never started");
        frames(30);
        toggleRecordingPause();   // the game stands still: nothing reaches the Recorder; the stream goes on with the held picture
        for (int i = 0; i < 400; i++) {
            recordingFrame();
            SDL_Delay(10);
        }
        if (recFlow_.phase() != rec::Phase::Recording || !startsWith(recordIndicatorText(), "LIVE ")) return fail("the held stream is not LIVE: " + recordIndicatorText());
        toggleRecordingPause();
        frames(30);
        toggleRecording();   // F12 is the recording's key: the stream stays
        if (recFlow_.phase() != rec::Phase::Recording || !streaming_) return fail("the recording key stopped the stream");
        toggleStreaming();
        if (recFlow_.phase() != rec::Phase::Finishing) return fail("Stop Streaming did not begin finishing");
        if (!pump(rec::Phase::Idle, 60000)) return fail("the stream never finished");
        if (!recordLast_.ok) return fail("the stream failed: " + recordLast_.error);
        if (streaming_ || !recordIndicatorText().empty()) return fail("the stream left its state behind");
        recordLast_ = rec::CloseResult();
    }

    // 6. ffmpeg gone between the check and the start: the session fails when the first frame opens the encoder; the failure is
    // found by the per-frame poll, stopped on the helper thread, reported once, and the cache is dropped so the next start looks again.
    if (ffmpeg) {
        ffmpegInfo_.path = "/nonexistent/vj-removed-ffmpeg";
        toggleRecording();
        if (recFlow_.phase() != rec::Phase::Recording) return fail("the start with a vanished ffmpeg was refused up front");
        for (int i = 0; i < 100 && recFlow_.phase() == rec::Phase::Recording; i++) frames(16);
        if (recFlow_.phase() == rec::Phase::Recording) return fail("a vanished ffmpeg never failed the session");
        if (!pump(rec::Phase::Idle, 60000)) return fail("a failed session never finished");
        if (recordLast_.ok || recUi().failureDetail.empty()) return fail("the failure was not kept for the Details area");
        if (ffmpegChecked_) return fail("the ffmpeg cache survived a failure");
    }

    // 7. A file dialog's answer arrives on another thread while nothing else is going on (the Recording tab, Idle): the tick must
    // stay on until the answer is taken, and taking it must apply it.  (Last: it drops the ffmpeg cache.)
    {
        if (recFlow_.phase() != rec::Phase::Idle) return fail("not idle before the dialog check");
        dialogAsked();
        recordTick_ = true;
        recordingFrame();
        if (!recordTick_) return fail("the tick stopped while a file dialog was open");
        const char* pick[] = {"/nonexistent/vj-picked-ffmpeg", nullptr};
        ffmpegPicked(nullptr, pick, 0);
        recordTick_ = false;   // as if nothing had kept it on
        recordingFrame();      // (what the main loop would not call: the answer itself must keep the tick, see below)
        if (recFfmpegUser_ != "/nonexistent/vj-picked-ffmpeg") return fail("the picked ffmpeg was not taken");
        dialogAsked();
        recordTick_ = true;
        const char* none[] = {nullptr};
        folderPicked(nullptr, none, 0);   // cancelled
        recordingFrame();
        if (recFolder_ != good) return fail("a cancelled folder dialog changed the folder");
        if (!pump(rec::Phase::Idle, 60000)) return fail("the check after the picked ffmpeg never ended");
        recUi().revealUntil = 0;   // (the "Show in ..." button of the saves above keeps the tick on for 12 s: not what is checked here)
        for (int i = 0; i < 400 && recordTick_; i++) { recordingFrame(); SDL_Delay(10); }
        if (recordTick_) return fail("the tick never went off after the dialogs were answered");
        setRecordingSetting("record.ffmpeg", "");
    }

    recordLast_ = rec::CloseResult();   // headless would turn the deliberate failure of step 6 into its own exit code
    std::printf("record-ui: OK %s %s\n", baseName(first).c_str(), baseName(second).c_str());
    std::fflush(stdout);
    return true;
}

}  // namespace vj
