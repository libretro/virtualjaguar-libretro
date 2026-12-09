// Video recording, the windowed side (#1261): File menu and hotkeys (F12 start / stop, Shift+F12 pause), the indicator on the
// picture, Settings > Recording (presets, encoder, folder, ffmpeg and its install help), and the threads that keep ffmpeg off
// the UI thread.  The Recorder, the backends and the headless path are in record_app.cpp and the rest of src/record/.
//
// The states (rec::Flow, record_flow.h) and who performs each transition.  "UI" is the thread that runs the ImGui frame, the
// SDL events and the menu clicks; every transition below happens there, the helper threads only compute and set a flag.
//
//   state      event                                   thread        next state
//   ---------  --------------------------------------  ------------  -----------------------------------------------------
//   Idle       toggle, game loaded, ffmpeg checked     UI            Idle -> Recording (beginRecordingNow; the Recorder is
//                                                                    started on the core's thread through emuCall, which the
//                                                                    UI waits for), or stays Idle when the start fails
//   Idle       toggle, ffmpeg not checked / encoder    UI            Checking (startRecordingJob: a helper thread finds and
//              not tested                                             probes ffmpeg and tests the hardware encoder)
//   Idle       toggle, no game                         UI            Idle (toast "Load a game to record")
//   Idle       Recording tab shown, never checked      UI            Checking (a job with no start behind it)
//   Checking   job done (flag seen by recordingFrame)  UI            Idle; then Recording when a start was waiting (as above)
//   Checking   toggle                                  UI            Checking, the waiting start withdrawn (or asked again)
//   Recording  toggle (F12, menu)                      UI            Finishing: the shader capture is flushed (GL) here, then
//                                                                    Recorder::stop() runs on the finish helper thread
//   Recording  Recorder failure (takeFailure, or the   UI            Finishing: toast(error, 8 s) once, detail kept for the
//              Recorder went inactive)                               Recording tab, the same helper-thread stop
//   Recording  pause / resume                          UI            Recording (Recorder::requestPause; takes effect at the
//                                                                    core's next frame end)
//   Finishing  any toggle / pause                      UI            Finishing (ignored)
//   Finishing  helper thread done (flag seen)          UI            Idle: joined, shader GL objects released, "Saved <file>"
//                                                                    or the error reported
//   any        content close / switch, BIOS boot,      UI            Idle, synchronously: a Finishing helper is joined first,
//              app exit                                              a live session is stopped in place (may block up to the
//                                                                    Recorder's stop timeout, as before)
//
// The two helper threads (ffmpeg job, finish) are joined: when their flag is seen, by the synchronous stop, by "Check again"
// once the running job ends, and by recordingShutdown() / ~RecordUiState.  Nothing is detached.
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "app.h"
#include "imgui.h"
#include "paths.h"
#include "platform/file_access.h"
#include "platform/platform.h"
#include "record/ffmpeg_probe.h"
#include "record/install_hint.h"
#include "record/record_flow.h"
#include "record/record_presets.h"
#include "tv/tv_shell.h"
#include "tv_more_settings.h"
#include "ui_util.h"

namespace vj {

namespace {

#ifdef __APPLE__
const char* const kRevealLabel = "Show in Finder";
#elif defined(_WIN32)
const char* const kRevealLabel = "Show in File Explorer";
#else
const char* const kRevealLabel = "Show in file manager";
#endif

// File dialogs answer on whatever thread SDL likes: the answer waits here for the UI thread (recordingFrame).
std::mutex g_mailMu;
std::string g_mailFfmpeg, g_mailFolder;
bool g_mailFfmpegSet = false, g_mailFolderSet = false;
int g_dialogsOpen = 0;   // asked for, not yet answered (under g_mailMu): keeps recordingFrame() running until the answer is drained

void SDLCALL ffmpegPicked(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_mailMu);
    if (g_dialogsOpen > 0) g_dialogsOpen--;
    g_mailFfmpegSet = true;
    g_mailFfmpeg = list && list[0] ? list[0] : "";   // cancelled or failed: empty, ignored
}

void SDLCALL folderPicked(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_mailMu);
    if (g_dialogsOpen > 0) g_dialogsOpen--;
    g_mailFolderSet = true;
    g_mailFolder = list && list[0] ? list[0] : "";
}

void dialogAsked()
{
    std::lock_guard<std::mutex> lk(g_mailMu);
    g_dialogsOpen++;
}

std::string baseName(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

// A path for the screen: the file name first, then where it is.
std::string pathLabel(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    if (s == std::string::npos) return path;
    return path.substr(s + 1) + "  (" + path.substr(0, s + 1) + ")";
}

rec::Os thisOs()
{
#if defined(__APPLE__)
    return rec::Os::MacOS;
#elif defined(_WIN32)
    return rec::Os::Windows;
#else
    return rec::Os::Linux;
#endif
}

}  // namespace

// ---- state kept for the windowed recording UI ------------------------------------------------------------------------------------------
struct PresetEditor {
    bool open = false;
    bool isNew = false;
    std::string original;                // the user preset being edited ("" for a new one)
    char name[128] = {}, speed[64] = {}, extra[512] = {}, pixFmt[48] = {}, audioCodec[48] = {};
    rec::Preset p;                       // the numbers and choices
    std::vector<std::string> errors;     // from presetErrors and the store's own refusal, shown above the buttons
};

struct RecordUiState {
    // The ffmpeg job: find + probe + test the encoder (+ the other hardware encoders, a "sweep").  Inputs are copied in; the
    // thread writes `info` / `found` and then sets `done`.  The UI thread reads them only after seeing `done`.
    struct Job {
        std::thread th;
        std::atomic<bool> done{false}, cancel{false};
        bool running = false, sweep = false;
        bool recheck = false;            // Check again was pressed while it ran: its answer is dropped and a fresh job follows
        uint64_t gen = 0;
        bool found = false;
        rec::FfmpegInfo info;
    } job;
    int startTries = 0;                  // checks one start has gone through (a guard against a loop)

    // The finish helper: Recorder::stop().
    std::thread finishThr;
    std::atomic<bool> finishDone{false};
    rec::CloseResult finishResult;

    // The session
    bool failureToasted = false;         // the failure was already shown: the report after stop() must not say it again
    bool sizeNoticed = false;
    bool useCliPath = false;             // the next start writes to --record FILE
    std::string failureDetail;           // for Settings > Recording > Details
    std::string lastPath;                // the last good recording
    double revealUntil = 0;              // the "Show in ..." button after a save stays up until then

    // Settings > Recording
    std::unique_ptr<rec::PresetStore> store;
    PresetEditor ed;
    char folderBuf[512] = {};
    bool folderEdited = false;
    bool scrollToInstall = false;
    rec::InstallHint hint;
    bool haveHint = false;
    std::string cmdBuf;

    ~RecordUiState()
    {
        job.cancel.store(true);
        if (job.th.joinable()) job.th.join();
        if (finishThr.joinable()) finishThr.join();   // (App::recordingShutdown did this earlier; this is the backstop)
    }
};

RecordUiState& App::recUi()
{
    if (!recUi_) {
        recUi_ = std::make_shared<RecordUiState>();
        recUi_->store = std::make_unique<rec::PresetStore>(paths.root + "recording-presets.ini");
    }
    return *recUi_;
}

// ---- settings ------------------------------------------------------------------------------------------------------------------------

bool App::recordingAvailable() const
{
#ifdef VJ_MAC_APP_STORE
    return false;
#else
    return windowedRecording();
#endif
}

void App::loadRecordingSettings()
{
    recSource_ = cfg.get("record.source", "game");
    if (recSource_ != "game" && recSource_ != "shader") recSource_ = "game";
    recPresetName_ = cfg.get("record.preset", rec::builtinPresets().front().name);
    recEncoder_ = cfg.get("record.encoder", "");
    recFolder_ = cfg.get("record.folder", "");
    recFfmpegUser_ = cfg.get("record.ffmpeg", "");
}

void App::setRecordingSetting(const char* key, const std::string& value)
{
    const std::string k = key;
    if (k == "record.source") recSource_ = value;
    else if (k == "record.preset") recPresetName_ = value;
    else if (k == "record.encoder") recEncoder_ = value;
    else if (k == "record.folder") recFolder_ = value;
    else if (k == "record.ffmpeg") recFfmpegUser_ = value;
    if (value.empty() && (k == "record.encoder" || k == "record.folder" || k == "record.ffmpeg")) cfg.erase(key);   // unset = the default
    else cfg.set(key, value);
    cfg.save();
}

std::string App::effectiveRecordSource() const { return recCliSource_.empty() ? recSource_ : recCliSource_; }
std::string App::effectiveRecordPresetName() const { return recCliPreset_.empty() ? recPresetName_ : recCliPreset_; }

rec::Preset App::effectiveRecordPreset()
{
    rec::Preset p;
    if (const rec::Preset* f = recUi().store->find(effectiveRecordPresetName())) p = *f;
    else p = rec::builtinPresets().front();   // deleted, or never there: the default, so a start never fails on a missing name
    if (!recEncoder_.empty()) p.videoEncoder = recEncoder_;
    return p;
}

// ---- menu, hotkeys ---------------------------------------------------------------------------------------------------------------------

void App::showRecordingSettings(bool installPanel)
{
    devSelectTab = "Recording";
    if (installPanel) recUi().scrollToInstall = true;
    if (tvMode.active()) {
        if (host.isLoaded() && !tvShell().menuOpen() && !tvShell().openMenu()) return;
        tvMoreSettingsOpen(*this);
    } else {
        showSettings = true;
    }
}

App::RecReady App::recordReadiness()
{
    if (recordBackend_ == "null") return RecReady::Ready;
    if (!ffmpegChecked_) return RecReady::NeedCheck;
    if (!ffmpegProbed_) return RecReady::NoFfmpeg;
    if (ffmpegInfo_.tooOld) return RecReady::TooOld;
    const std::string e = rec::resolveEncoder(effectiveRecordPreset().videoEncoder, ffmpegInfo_);
    if (e.empty()) return RecReady::NoEncoder;
    if (rec::isHardwareEncoder(e) && !ffmpegInfo_.hw.count(e)) return RecReady::NeedCheck;   // not tested yet: the job tests it
    return RecReady::Ready;
}

void App::toggleRecording()
{
#ifndef VJ_MAC_APP_STORE
    if (!recordingAvailable()) return;
    if (recFlow_.phase() == rec::Phase::Idle && haltedNow() && !threaded()) {   // a START only: inline, the UI runs inside retro_run and the core cannot be re-entered (stop and pause never touch the core)
        toast(kHaltedToast, 2.5, 2);
        return;
    }
    RecordUiState& u = recUi();
    RecReady rd = recordReadiness();
    if (recFlow_.phase() == rec::Phase::Idle && host.isLoaded()) {
        if (rd == RecReady::NoFfmpeg || rd == RecReady::TooOld) {   // maybe it was installed since: look again, in the background
            ffmpegChecked_ = false;
            ffmpegProbed_ = false;
            ffmpegInfo_ = rec::FfmpegInfo();
            ffmpegGen_++;
            rd = RecReady::NeedCheck;
        } else if (rd == RecReady::NoEncoder) {
            startRecordingFromUi();   // says which encoder and opens the tab
            return;
        }
    }
    switch (recFlow_.toggle(host.isLoaded(), rd == RecReady::Ready)) {
    case rec::FlowAct::NeedGame: toast("Load a game to record", 3.0, 2); break;
    case rec::FlowAct::Ignored: break;
    case rec::FlowAct::BeginCheck:
        u.startTries = 0;
        startRecordingJob(false);
        break;
    case rec::FlowAct::StartNow: recFlow_.started(beginRecordingNow()); break;
    case rec::FlowAct::StopNow: stopRecordingAsync(); break;
    case rec::FlowAct::CancelStart: toast("Recording cancelled", 1.5); break;
    case rec::FlowAct::None:
        if (recFlow_.wantStart()) {   // asked again while checking
            u.job.cancel.store(true);   // a hardware sweep gives way: the start only needs the chosen encoder
        }
        break;
    }
    recordTick_ = true;
#endif
}

// Idle, the answer is in: what the cache says decides.
void App::startRecordingFromUi()
{
    RecordUiState& u = recUi();
    switch (recordReadiness()) {
    case RecReady::NeedCheck:
        if (++u.startTries > 3) {
            toast("Could not check ffmpeg", 4.0, 2);
            break;
        }
        if (recFlow_.toggle(host.isLoaded(), false) == rec::FlowAct::BeginCheck) startRecordingJob(false);
        break;
    case RecReady::NoFfmpeg:
    case RecReady::TooOld: showRecordingSettings(true); break;   // the install panel says what to do
    case RecReady::NoEncoder:
        toast("No usable encoder for " + effectiveRecordPreset().videoEncoder + ". Pick another in Settings > Recording.", 6.0, 2);
        showRecordingSettings();
        break;
    case RecReady::Ready:
        if (!host.isLoaded()) break;
        recFlow_.toggle(true, true);   // Idle: StartNow
        recFlow_.started(beginRecordingNow());
        break;
    }
    recordTick_ = true;
}

// Idle, ffmpeg ready.  Picks the preset, the folder and the file; starts the session; false (with a toast) when it cannot.
bool App::beginRecordingNow()
{
    RecordUiState& u = recUi();
    std::string err;
    const bool cli = u.useCliPath && !recCliPath_.empty();
    u.useCliPath = false;
    // Nothing may touch recordPreset_ while a session or a helper-thread stop holds a pointer to it: phase Idle means neither does.
    recordPreset_ = effectiveRecordPreset();
    if (cli) {
        recordPath_ = recCliPath_;
    } else {
        const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
        const std::string folder = rec::recordingFolder(recFolder_, videos ? videos : "", paths.portable, paths.root);
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        // create_directories succeeds on a folder that exists, writable or not: try to make a file in it.
        const std::string probe = folder + ".vj-write-test";
        bool writable = false;
        if (FILE* f = std::fopen(probe.c_str(), "wb")) {
            writable = true;
            std::fclose(f);
            std::filesystem::remove(probe, ec);
        }
        if (!writable) {
            toast("Cannot save recordings to " + folder + ". Pick another folder in Settings > Recording.", 7.0, 2);
            showRecordingSettings();
            return false;
        }
        recordPath_ = rec::outputPath(folder, pathStem(host.contentPath()), recordPreset_, std::time(nullptr));
    }
    u.failureToasted = false;
    u.sizeNoticed = false;
    recordLast_ = rec::CloseResult();
    const bool shader = effectiveRecordSource() == "shader";
    bool ok = false;
    if (shader) {
        ok = startShaderRecording(err);
    } else {
        // The Recorder starts on the core's thread; threaded, that is the emulation thread, and emuCall waits for it.
        ok = emuCall([&] { return startRecording(err); });
        if (!ok && err.empty()) err = haltedNow() ? std::string(kHaltedToast) : std::string("the emulation thread is busy");
    }
    if (!ok) {
        toast("Could not start recording: " + err, 6.0, 2);
        u.failureDetail = err;
    }
    return ok;
}

// ---- the ffmpeg job ----------------------------------------------------------------------------------------------------------------

void App::startRecordingJob(bool sweep)
{
    RecordUiState& u = recUi();
    if (u.job.running) return;
    const char* base = SDL_GetBasePath();
    const std::string exeDir = base ? base : "";
    const std::string userPath = recFfmpegUser_;
    const std::string wanted = effectiveRecordPreset().videoEncoder;
    rec::FfmpegInfo seed = ffmpegProbed_ ? ffmpegInfo_ : rec::FfmpegInfo();
    RecordUiState::Job& j = u.job;
    j.done.store(false);
    j.cancel.store(false);
    j.sweep = sweep;
    j.gen = ffmpegGen_;
    j.found = false;
    j.info = rec::FfmpegInfo();
    j.running = true;
    try {
        j.th = std::thread([&j, seed, exeDir, userPath, wanted, sweep]() mutable {
            rec::FfmpegInfo info = std::move(seed);
            bool found = !info.path.empty();
            if (!found) {
                const std::string path = rec::findFfmpeg(userPath, exeDir, rec::ffmpegSearchDirs());
                rec::FfmpegInfo probed;
                if (!path.empty() && rec::probeFfmpeg(path, probed)) {
                    info = std::move(probed);
                    found = true;
                }
            }
            if (found && !info.tooOld) {
                rec::chooseEncoder(wanted, info);   // the chain the start will walk: tested here, never on the UI or core thread
                if (sweep)
                    for (const std::string& e : rec::untestedHardware(info)) {
                        if (j.cancel.load()) break;
                        rec::testHardwareEncoder(info, e);
                    }
            }
            j.info = std::move(info);
            j.found = found;
            j.done.store(true, std::memory_order_release);
        });
    } catch (const std::exception&) {
        j.running = false;
        recFlow_.checkDone(false);
        toast("Could not check ffmpeg", 4.0, 2);
    }
    recordTick_ = true;
}

void App::finishRecordingJob()
{
    RecordUiState& u = recUi();
    RecordUiState::Job& j = u.job;
    if (j.th.joinable()) j.th.join();
    j.running = false;
    if (j.recheck) {   // the cache was discarded while it ran: this answer is stale
        j.recheck = false;
        startRecordingJob(recFlow_.phase() != rec::Phase::Recording);
        return;
    }
    if (j.gen == ffmpegGen_) {
        ffmpegInfo_ = std::move(j.info);
        ffmpegProbed_ = j.found;
        ffmpegChecked_ = true;
        u.haveHint = false;
    }
    if (recFlow_.phase() == rec::Phase::Checking && recFlow_.checkDone(host.isLoaded())) startRecordingFromUi();
}

// "Check again" and "Choose ffmpeg...": forget what was learned and look again, off the UI thread.
void App::discardFfmpegCache()
{
    RecordUiState& u = recUi();
    ffmpegChecked_ = false;
    ffmpegProbed_ = false;
    ffmpegInfo_ = rec::FfmpegInfo();
    ffmpegGen_++;
    u.haveHint = false;
    if (u.job.running) {   // never joined here: one step can take seconds.  It stops at its next step; its answer is dropped.
        u.job.cancel.store(true);
        u.job.recheck = true;
    } else {
        if (recFlow_.phase() == rec::Phase::Idle) recFlow_.beginBackgroundCheck();
        startRecordingJob(recFlow_.phase() != rec::Phase::Recording);
    }
    recordTick_ = true;
}

// ---- stopping ---------------------------------------------------------------------------------------------------------------------------

// UI thread.  The picture still in flight is flushed here (GL), then Recorder::stop() (which waits for ffmpeg, up to the
// Recorder's stop timeout) runs on a helper thread; recordingFrame() sees `finishDone` and reports.
void App::stopRecordingAsync()
{
    if (!recordSession_) {   // nothing to stop (a stop is already running, or none was ever live): never leave the phase stuck
        if (!recUi_ || !recUi_->finishThr.joinable()) recFlow_.reset();
        return;
    }
    if (recFlow_.phase() == rec::Phase::Recording) (void)recFlow_.failed();   // Recording -> Finishing (a toggle already did it)
    RecordUiState& u = recUi();
    recordSession_ = false;
    if (shaderRec_) shaderCap_.flush(recorder);
    u.finishDone.store(false);
    try {
        u.finishThr = std::thread([this, &u] {
            u.finishResult = recorder.stop();
            u.finishDone.store(true, std::memory_order_release);
        });
    } catch (const std::exception&) {
        endRecordingSession(recorder.stop());   // no thread to be had: stop in place, as the exit paths do
        recFlow_.reset();
    }
    recordTick_ = true;
}

void App::joinRecordingFinish()
{
    if (!recUi_ || !recUi_->finishThr.joinable()) return;
    recUi_->finishThr.join();
    endRecordingSession(recUi_->finishResult);
    recFlow_.finished();
}

void App::reportRecording(const rec::CloseResult& r)
{
    RecordUiState& u = recUi();
    if (!r.ok) {
        u.failureDetail = r.error + (r.detail.empty() ? std::string() : "\n" + r.detail);
        if (!u.failureToasted) toast(r.error, 8.0, 2);
        if (r.error != "Nothing was drawn to record") {   // ffmpeg may be gone or changed: look again before the next start
            ffmpegChecked_ = false;
            ffmpegProbed_ = false;
            ffmpegGen_++;
        }
    } else {
        u.failureDetail.clear();
        u.lastPath = recordOutPath_;
        u.revealUntil = now() + 12.0;
        toast("Saved " + baseName(recordOutPath_), 5.0);
    }
    u.failureToasted = false;
    recordTick_ = true;
}

void App::recordingShutdown()
{
    if (!recUi_) return;
    recUi_->job.cancel.store(true);   // a hardware test in flight finishes (10 s at the most); no further step starts
    if (recUi_->job.th.joinable()) recUi_->job.th.join();
    recUi_->job.running = false;
    joinRecordingFinish();
}

// ---- once per UI frame while recordTick_ ---------------------------------------------------------------------------------------

void App::recordingFrame()
{
    RecordUiState& u = recUi();
    {   // a file dialog's answer
        std::string ff, fo;
        bool haveFf = false, haveFo = false;
        {
            std::lock_guard<std::mutex> lk(g_mailMu);
            haveFf = g_mailFfmpegSet;
            haveFo = g_mailFolderSet;
            if (haveFf) { ff = g_mailFfmpeg; g_mailFfmpegSet = false; }
            if (haveFo) { fo = g_mailFolder; g_mailFolderSet = false; }
        }
        if (haveFf && !ff.empty()) {
            setRecordingSetting("record.ffmpeg", ff);
            discardFfmpegCache();
        }
        if (haveFo && !fo.empty()) {
            setRecordingSetting("record.folder", fo);
            u.folderEdited = false;
        }
    }
    if (u.job.running && u.job.done.load(std::memory_order_acquire)) finishRecordingJob();
    if (u.finishThr.joinable() && u.finishDone.load(std::memory_order_acquire)) joinRecordingFinish();
    if (recFlow_.phase() == rec::Phase::Recording) {
        rec::CloseResult f;
        if (recorder.takeFailure(f)) {   // the Recorder ended the session itself (ffmpeg died, the encoder stalled)
            u.failureToasted = true;
            toast(f.error, 8.0, 2);
            u.failureDetail = f.error + (f.detail.empty() ? std::string() : "\n" + f.detail);
            stopRecordingAsync();
        } else if (!u.sizeNoticed && recorder.sizeChanged()) {
            u.sizeNoticed = true;
            toast("The game changed picture size; the recording keeps the size it started with.", 6.0);
        }
    }
    if (recAutoStart_) {   // --record in a window: when the game shows a picture
        if (!host.isLoaded() || recFlow_.phase() != rec::Phase::Idle || ++recAutoWait_ > 1800) {
            if (recAutoWait_ > 1800 && host.isLoaded()) toast("Could not start the recording: there was nothing to record", 5.0, 2);
            recAutoStart_ = false;
        } else if (!u.job.running && video.hasFrame() && (effectiveRecordSource() != "shader" || video.lastDrawnTexture() != 0)) {
            recAutoStart_ = false;
            u.useCliPath = true;
            toggleRecording();
        }
    }
    bool dialogPending;
    {
        std::lock_guard<std::mutex> lk(g_mailMu);
        dialogPending = g_dialogsOpen > 0 || g_mailFfmpegSet || g_mailFolderSet;
    }
    recordTick_ = recAutoStart_ || dialogPending || u.job.running || u.finishThr.joinable() || recFlow_.phase() != rec::Phase::Idle ||
                  u.revealUntil > now();
}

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
        const auto size = std::filesystem::file_size(first, ec);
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

    // 5. A folder that cannot be written: said so, nothing started.
    const std::string good = recFolder_;
    {   // a regular file stands where the folder's parent should be: no platform can make a folder under it
        const std::string notDir = (std::filesystem::path(a.recordUiTest) / "vj-not-a-folder").string();
        if (FILE* f = std::fopen(notDir.c_str(), "wb")) std::fclose(f);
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

// ---- the indicator ---------------------------------------------------------------------------------------------------------------------

std::string App::recordIndicatorText() const
{
    return rec::indicatorText(recFlow_.phase(), recorder.stats(), recorder.state() == rec::State::Paused);
}

void App::drawRecordingIndicator(ImDrawList* dl, float areaX, float areaY, float areaW)
{
    const rec::Phase ph = recFlow_.phase();
    if (ph != rec::Phase::Idle) {
        const bool paused = ph == rec::Phase::Recording && recorder.state() == rec::State::Paused;
        std::string text;
        if (ph == rec::Phase::Recording) text = rec::indicatorTail(recorder.stats());   // the glyph is drawn, not typed: the font has neither
        else text = rec::indicatorText(ph, rec::Stats(), false);
        const float fs = ImGui::GetFontSize();
        const bool glyph = ph == rec::Phase::Recording;
        const float glyphW = glyph ? (paused ? fs * 0.75f : fs * 0.7f) : 0.0f;
        const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
        const float padX = 6.0f, padY = 3.0f, gap = glyph ? fs * 0.3f : 0.0f;
        const float w = padX * 2 + glyphW + gap + ts.x, h = ts.y + padY * 2;
        const ImVec2 p0(areaX + areaW - w - 8.0f, areaY + 6.0f), p1(p0.x + w, p0.y + h);
        dl->AddRectFilled(p0, p1, ui::u32(ui::overlay().fpsBg), 4.0f);
        const ImU32 col = ui::u32(paused ? ui::overlay().osdWarn : ui::overlay().toastRed);   // red recording, amber paused
        const float cy = p0.y + h * 0.5f, x = p0.x + padX;
        if (glyph && !paused) {
            dl->AddCircleFilled(ImVec2(x + glyphW * 0.5f, cy), fs * 0.32f, col);
        } else if (glyph) {   // two bars
            const float bw = fs * 0.2f, bh = fs * 0.62f;
            dl->AddRectFilled(ImVec2(x + glyphW * 0.12f, cy - bh * 0.5f), ImVec2(x + glyphW * 0.12f + bw, cy + bh * 0.5f), col);
            dl->AddRectFilled(ImVec2(x + glyphW * 0.12f + bw * 1.7f, cy - bh * 0.5f), ImVec2(x + glyphW * 0.12f + bw * 2.7f, cy + bh * 0.5f), col);
        }
        dl->AddText(ImVec2(x + glyphW + gap, p0.y + padY), glyph ? col : ui::u32(ui::overlay().fpsText), text.c_str());
    }
    // After a save: a button for the file manager (the toast itself cannot be clicked).
    RecordUiState& u = recUi();
    if (!u.lastPath.empty() && u.revealUntil > now()) {
        ImGui::SetNextWindowPos(ImVec2(areaX + areaW - 8.0f, areaY + 6.0f + ImGui::GetFontSize() * 2.2f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.85f);
        if (ImGui::Begin("##recreveal", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing)) {
            if (ImGui::SmallButton(kRevealLabel)) {
                platform::revealFile(u.lastPath);
                u.revealUntil = 0;
            }
        }
        ImGui::End();
    }
}

// ---- Settings > Recording ----------------------------------------------------------------------------------------------------------

namespace {

void copyTo(char* dst, size_t n, const std::string& s)
{
    std::snprintf(dst, n, "%s", s.c_str());
}

// A combo of strings: `value` is changed and true returned when one was picked.
bool stringCombo(const char* id, std::string& value, const std::vector<std::string>& options)
{
    bool changed = false;
    if (ImGui::BeginCombo(id, value.c_str())) {
        for (const std::string& o : options) {
            if (ImGui::Selectable(o.c_str(), o == value)) {
                value = o;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

// The encoder combo: the automatic picks, hardware, software.  Greyed ones cannot be picked.  `value` = what the preset stores;
// `anyLabel` (non-null): an extra first entry for "" (the preset's own encoder).
bool encoderCombo(const char* id, std::string& value, const rec::FfmpegInfo* info, const char* anyLabel)
{
    std::vector<rec::EncoderChoice> choices;
    if (info && !info->path.empty()) choices = rec::encoderChoices(*info);
    else choices = {{"auto-h264", "Automatic (H.264)", false, true, false}, {"auto-hevc", "Automatic (HEVC)", false, true, false}};
    std::string shown = value.empty() && anyLabel ? std::string(anyLabel) : value;
    for (const rec::EncoderChoice& c : choices)
        if (c.value == value) shown = c.label;
    bool changed = false;
    if (ImGui::BeginCombo(id, shown.c_str())) {
        if (anyLabel && ImGui::Selectable(anyLabel, value.empty())) {
            value.clear();
            changed = true;
        }
        bool hwHeader = false, swHeader = false, known = value.empty();
        for (const rec::EncoderChoice& c : choices) {
            if (c.value == value) known = true;
            if (c.hardware && !hwHeader) {
                hwHeader = true;
                ImGui::SeparatorText("Hardware");
            } else if (!c.hardware && c.value.rfind("auto-", 0) != 0 && !swHeader) {
                swHeader = true;
                ImGui::SeparatorText("Software");
            }
            if (ImGui::Selectable(c.label.c_str(), c.value == value, c.enabled ? 0 : ImGuiSelectableFlags_Disabled)) {
                value = c.value;
                changed = true;
            }
        }
        if (!known) {   // a preset names an encoder this ffmpeg does not have: keep it visible, greyed
            ImGui::BeginDisabled();
            ImGui::Selectable((value + " (not in this ffmpeg)").c_str(), true);
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void openEditor(RecordUiState& u, const rec::Preset& src, bool isNew)
{
    PresetEditor& e = u.ed;
    e = PresetEditor();
    e.open = true;
    e.isNew = isNew;
    e.p = src;
    e.original = isNew ? std::string() : src.name;
    copyTo(e.name, sizeof e.name, src.name);
    copyTo(e.speed, sizeof e.speed, src.speed);
    copyTo(e.extra, sizeof e.extra, src.extraArgs);
    copyTo(e.pixFmt, sizeof e.pixFmt, src.pixFmt);
    copyTo(e.audioCodec, sizeof e.audioCodec, src.audioCodec);
}

}  // namespace

void App::drawRecordingTab()
{
    RecordUiState& u = recUi();
    rec::PresetStore& store = *u.store;
    ImGui::TextWrapped("Record the game to a video file. F12 starts and stops, Shift+F12 pauses. The File menu does the same.");
    ImGui::TextWrapped("Recording needs ffmpeg, a free program. Virtual Jaguar does not include it.");
    ImGui::Spacing();

    // ---- ffmpeg: looked for the first time this tab is shown ------------------------------------------------------------------------------
    if (!u.job.running && recFlow_.phase() == rec::Phase::Idle && recordBackend_ != "null") {
        if (!ffmpegChecked_) {
            recFlow_.beginBackgroundCheck();
            startRecordingJob(true);
        } else if (ffmpegProbed_ && !ffmpegInfo_.tooOld && !rec::untestedHardware(ffmpegInfo_).empty()) {
            recFlow_.beginBackgroundCheck();   // the hardware encoders are tested once, in the background
            startRecordingJob(true);
        }
    }
    const bool checking = u.job.running;

    ImGui::SeparatorText("Recording");
    // Source
    {
        const std::string eff = effectiveRecordSource();
        const char* labels[] = {"The game's picture", "What you see (with the shader)"};
        int cur = eff == "shader" ? 1 : 0;
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        if (ImGui::Combo("Picture", &cur, labels, 2)) {
            recCliSource_.clear();   // choosing here ends the command line's override
            setRecordingSetting("record.source", cur == 1 ? "shader" : "game");
        }
        ui::hint("What you see keeps the shader and is recorded at the size it is drawn now. The game's picture is as the game makes it.");
        if (!recCliSource_.empty()) ui::hint("--record-source sets this for now. It is not saved.");
    }
    // Preset
    {
        const std::vector<rec::Preset> all = store.all();
        std::string curName = effectiveRecordPresetName();
        const rec::Preset* found = store.find(curName);
        if (!found) {
            ui::coloredWrapped(ui::vec4(ui::pal().warning), ("The preset \"" + curName + "\" is not there. " + rec::builtinPresets().front().name + " is used.").c_str());
            found = &rec::builtinPresets().front();
        }
        const rec::Preset curCopy = *found;   // (the store's own entry is gone after a save, duplicate or delete below)
        const rec::Preset* cur = &curCopy;
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        if (ImGui::BeginCombo("Preset", (cur->name + (cur->builtin ? "  (built in)" : "")).c_str())) {
            for (const rec::Preset& p : all)
                if (ImGui::Selectable((p.name + (p.builtin ? "  (built in)" : "")).c_str(), p.name == cur->name)) {
                    recCliPreset_.clear();
                    setRecordingSetting("record.preset", p.name);
                }
            ImGui::EndCombo();
        }
        if (!recCliPreset_.empty()) ui::hint("--record-preset sets this for now. It is not saved.");
        const bool user = !cur->builtin;
        // Changes go to the next recording only: a recording in progress keeps the preset it started with.
        if (ImGui::Button("Duplicate")) {
            const std::string n = store.duplicate(cur->name);
            if (n.empty()) toast("Could not save the preset", 4.0, 2);
            else {
                recCliPreset_.clear();
                setRecordingSetting("record.preset", n);
                if (const rec::Preset* d = store.find(n)) openEditor(u, *d, false);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("New")) {
            rec::Preset p = rec::builtinPresets().front();
            p.builtin = false;
            std::string n = "New preset";
            for (int i = 2; store.find(n); ++i) n = "New preset " + std::to_string(i);
            p.name = n;
            openEditor(u, p, true);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!user);
        if (ImGui::Button("Edit")) openEditor(u, *cur, false);
        ImGui::SameLine();
        if (ImGui::Button("Delete")) ImGui::OpenPopup("Delete preset?");
        ImGui::EndDisabled();
        if (!user) {
            ImGui::SameLine();
            ImGui::TextDisabled("Built-in presets cannot be changed. Duplicate one to make your own.");
        }
        if (ImGui::BeginPopupModal("Delete preset?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Delete \"%s\"?", cur->name.c_str());
            if (ImGui::Button("Delete")) {
                const std::string gone = cur->name;
                if (store.remove(gone)) {
                    if (recPresetName_ == gone) setRecordingSetting("record.preset", rec::builtinPresets().front().name);
                    if (u.ed.open && u.ed.original == gone) u.ed = PresetEditor();
                } else {
                    toast("Could not delete the preset", 4.0, 2);
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    // Encoder
    {
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        std::string enc = recEncoder_;
        if (encoderCombo("Encoder", enc, ffmpegProbed_ ? &ffmpegInfo_ : nullptr, "The preset's own")) setRecordingSetting("record.encoder", enc);
        ui::hint(checking ? "Checking which hardware encoders work\xE2\x80\xA6" : "Hardware encoders are faster; software ones work everywhere.");
    }
    // Folder
    {
        const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
        const std::string eff = rec::recordingFolder(recFolder_, videos ? videos : "", paths.portable, paths.root);
        if (!u.folderEdited) copyTo(u.folderBuf, sizeof u.folderBuf, recFolder_.empty() ? std::string() : recFolder_);
        const float btnW = ui::Flow::buttonW("Choose\xE2\x80\xA6") + ImGui::GetStyle().ItemSpacing.x;
        ImGui::SetNextItemWidth(std::max(ui::em(8), ImGui::GetContentRegionAvail().x - btnW - ui::em(5)));
        ImGui::InputTextWithHint("Folder", eff.c_str(), u.folderBuf, sizeof u.folderBuf);
        if (ImGui::IsItemEdited()) u.folderEdited = true;
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            setRecordingSetting("record.folder", u.folderBuf);
            u.folderEdited = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Choose\xE2\x80\xA6") && window()) {
            dialogAsked();
            recordTick_ = true;   // the answer comes on another thread: recordingFrame() must run to take it
            files::openFolder(folderPicked, nullptr, window(), eff.c_str(), false);
        }
        ui::hint("Files are named after the game and the time. The folder is made when the first recording starts.");
    }
    // Start / stop
    {
        const rec::Phase ph = recFlow_.phase();
        const char* label = ph == rec::Phase::Recording ? "Stop recording" : "Start recording";
        ImGui::BeginDisabled(ph == rec::Phase::Finishing || (ph == rec::Phase::Idle && !host.isLoaded()));
        if (ImGui::Button(label)) toggleRecording();
        ImGui::EndDisabled();
        const std::string t = recordIndicatorText();
        if (ph != rec::Phase::Idle) {
            ImGui::SameLine();
            ImGui::TextUnformatted(ph == rec::Phase::Recording ? rec::indicatorTail(recorder.stats()).c_str() : t.c_str());
        } else if (!host.isLoaded()) {
            ImGui::SameLine();
            ImGui::TextDisabled("Load a game to record.");
        }
    }

    // ---- the preset editor -----------------------------------------------------------------------------------------------------------------
    if (u.ed.open) {
        PresetEditor& e = u.ed;
        ImGui::Spacing();
        ImGui::SeparatorText(e.isNew ? "New preset" : "Edit preset");
        const float w = ui::fitWidth(0.6f, 14.0f, 28.0f);
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("Name", e.name, sizeof e.name);
        ImGui::SetNextItemWidth(w);
        stringCombo("Container", e.p.container, rec::containerChoices());
        ImGui::SetNextItemWidth(w);
        encoderCombo("Video encoder", e.p.videoEncoder, ffmpegProbed_ ? &ffmpegInfo_ : nullptr, nullptr);
        ImGui::SetNextItemWidth(w);
        ImGui::InputInt("Quality (0 best, 63 smallest)", &e.p.quality);
        ImGui::SetNextItemWidth(w);
        ImGui::InputInt("Bitrate in kbps (0: use the quality)", &e.p.bitrateKbps);
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("Encoder speed (blank: default)", e.speed, sizeof e.speed);
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("Pixel format", e.pixFmt, sizeof e.pixFmt);
        ImGui::SetNextItemWidth(w);
        ImGui::InputInt("Scale up by (0: off)", &e.p.scaleMultiple);
        ImGui::SetNextItemWidth(w);
        ImGui::InputInt("Scale up until this tall (0: off)", &e.p.minLines);
        ImGui::Checkbox("Smooth scaling", &e.p.scaleSmooth);
        ImGui::SetNextItemWidth(w);
        ImGui::InputDouble("Frame rate (0: the game's)", &e.p.fps, 0.0, 0.0, "%.3f");
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("Audio codec", e.audioCodec, sizeof e.audioCodec);
        ImGui::SetNextItemWidth(w);
        ImGui::InputInt("Audio bitrate in kbps", &e.p.audioKbps);
        if (e.p.container == "images") {
            ImGui::SetNextItemWidth(w);
            stringCombo("Image format", e.p.imageFormat, {"png", "jpg", "webp"});
        }
        ImGui::SetNextItemWidth(ui::fitWidth(1.0f, 14.0f, 60.0f));
        ImGui::InputText("Extra ffmpeg arguments", e.extra, sizeof e.extra);
        for (const std::string& m : e.errors) ui::coloredWrapped(ui::vec4(ui::pal().error), m.c_str());
        if (ImGui::Button("Save")) {
            e.p.name = e.name;
            e.p.speed = e.speed;
            e.p.pixFmt = e.pixFmt;
            e.p.audioCodec = e.audioCodec;
            e.p.extraArgs = e.extra;
            e.p.builtin = false;
            e.errors = rec::presetErrors(e.p);
            if (e.p.name != e.original && store.find(e.p.name)) e.errors.push_back("There is already a preset called \"" + e.p.name + "\".");
            std::string err;
            if (e.errors.empty() && !store.save(e.p, err)) e.errors.push_back(err);
            if (e.errors.empty()) {
                if (!e.original.empty() && e.original != e.p.name) {   // renamed: the old name goes
                    store.remove(e.original);
                    if (recPresetName_ == e.original) setRecordingSetting("record.preset", e.p.name);
                }
                if (e.isNew) {
                    recCliPreset_.clear();
                    setRecordingSetting("record.preset", e.p.name);
                }
                e = PresetEditor();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) e = PresetEditor();
    }

    // ---- ffmpeg -----------------------------------------------------------------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::SeparatorText("ffmpeg");
    if (checking) {
        ImGui::TextUnformatted(rec::kIndicatorChecking);
    } else if (ffmpegChecked_ && ffmpegProbed_ && !ffmpegInfo_.tooOld) {
        ImGui::TextWrapped("ffmpeg %s", ffmpegInfo_.version.text.c_str());
        ui::hint("%s", pathLabel(ffmpegInfo_.path).c_str());
        if (!recFfmpegUser_.empty() && recFfmpegUser_ != ffmpegInfo_.path)
            ui::coloredWrapped(ui::vec4(ui::pal().warning), ("The ffmpeg you chose (" + baseName(recFfmpegUser_) + ") could not be used.").c_str());
    } else if (ffmpegChecked_) {
        const bool tooOld = ffmpegProbed_ && ffmpegInfo_.tooOld;
        if (!u.haveHint) {
            u.hint = rec::chooseInstallHint(thisOs(), rec::detectPackageManagers(), rec::runningInFlatpak(), tooOld);
            u.cmdBuf = u.hint.command;
            u.haveHint = true;
        }
        if (u.scrollToInstall) {
            ImGui::SetScrollHereY(0.0f);
            u.scrollToInstall = false;
        }
        ui::coloredWrapped(ui::vec4(ui::pal().warning), tooOld ? ("Your ffmpeg is version " + ffmpegInfo_.version.text + ". Version 5.1 or newer is needed.").c_str()
                                                           : !recFfmpegUser_.empty()
                                                               ? ("The file you chose (" + baseName(recFfmpegUser_) + ") could not be used as ffmpeg.").c_str()
                                                               : "ffmpeg was not found.");
        ImGui::TextWrapped("%s", u.hint.summary.c_str());
        if (!u.hint.command.empty()) {
            ImGui::SetNextItemWidth(std::max(ui::em(8), ImGui::GetContentRegionAvail().x - ui::Flow::buttonW("Copy") - ImGui::GetStyle().ItemSpacing.x));
            ImGui::InputText("##cmd", u.cmdBuf.data(), u.cmdBuf.size() + 1, ImGuiInputTextFlags_ReadOnly);
            ImGui::SameLine();
            if (ImGui::Button("Copy")) ImGui::SetClipboardText(u.hint.command.c_str());
            ui::hint("Run this in a terminal, then press Check again. Virtual Jaguar never runs it for you.");
        }
        if (!u.hint.url.empty() && ImGui::Button("ffmpeg.org")) SDL_OpenURL(u.hint.url.c_str());
    }
    if (ImGui::Button("Choose ffmpeg\xE2\x80\xA6") && window()) {
        dialogAsked();
        recordTick_ = true;
        files::openFile(ffmpegPicked, nullptr, window(), nullptr, 0, nullptr, false);
    }
    ImGui::SameLine();
    if (ImGui::Button("Check again")) discardFfmpegCache();
    if (!recFfmpegUser_.empty()) {
        ImGui::SameLine();
        if (ImGui::Button("Forget my choice")) {
            setRecordingSetting("record.ffmpeg", "");
            discardFfmpegCache();
        }
    }
    if (recordBackend_ == "null") ui::hint("--record-backend null is on for this run: nothing is written.");

    // ---- the last recording and what went wrong ------------------------------------------------------------------------------------------
    if (!u.lastPath.empty() || !u.failureDetail.empty()) {
        ImGui::Spacing();
        ImGui::SeparatorText("Last recording");
        if (!u.lastPath.empty()) {
            ImGui::TextWrapped("%s", pathLabel(u.lastPath).c_str());
            if (ImGui::Button(kRevealLabel)) platform::revealFile(u.lastPath);
        }
        if (!u.failureDetail.empty() && ImGui::CollapsingHeader("Details", ImGuiTreeNodeFlags_DefaultOpen)) {
            std::string d = u.failureDetail;
            ImGui::InputTextMultiline("##details", d.data(), d.size() + 1, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 8.0f), ImGuiInputTextFlags_ReadOnly);
            if (ImGui::Button("Copy details")) ImGui::SetClipboardText(u.failureDetail.c_str());
        }
    }
}

}  // namespace vj
