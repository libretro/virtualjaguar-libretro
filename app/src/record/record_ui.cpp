// Video recording, the windowed side (#1261): File menu and hotkeys (F12 start / stop, Shift+F12 pause by default), the indicator on the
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
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "app.h"
#include "imgui.h"
#include "paths.h"
#include "platform/file_access.h"
#include "platform/platform.h"
#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/install_hint.h"
#include "record/record_flow.h"
#include "record/path_utf8.h"
#include "record/record_presets.h"
#include "record/record_ui_state.h"
#include "record/vaapi_device.h"
#include "tv/tv_shell.h"
#include "tv_more_settings.h"
#include "ui_util.h"

namespace vj {

namespace {

// "the macOS encoder", "the Windows encoder": the OS backend's name inside a sentence (osCaps().name starts one).
std::string osEncoderName()
{
    std::string s = rec::osCaps().name;
    if (!s.empty() && s[0] == 'T') s[0] = 't';
    return s;
}

#ifdef __APPLE__
const char* const kRevealLabel = "Show in Finder";
#elif defined(_WIN32)
const char* const kRevealLabel = "Show in File Explorer";
#else
const char* const kRevealLabel = "Show in file manager";
#endif
const char* const kRevealFolderLabel = "Show folder";

// File dialogs answer on whatever thread SDL likes: the answer waits here for the UI thread (recordingFrame).
std::mutex g_mailMu;
std::string g_mailFfmpeg, g_mailFolder;
bool g_mailFfmpegSet = false, g_mailFolderSet = false;
int g_dialogsOpen = 0;   // asked for, not yet answered (under g_mailMu): keeps recordingFrame() running until the answer is drained


// A path for the screen: the file name first, then where it is.
// The user's Videos folder, where recordings go unless a folder is chosen.  The Store edition's sandbox may not write to it (the container's
// Movies folder is a link to the real one, which needs the movies entitlement the edition does not ask for): there the default is the
// app's own data folder, always writable, and the folder picker (which keeps its grant across launches) names any other.
std::string videosFolder()
{
#ifdef VJ_MAC_APP_STORE
    return std::string();
#else
    const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
    return videos ? videos : "";
#endif
}

std::string pathLabel(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    if (s == std::string::npos) return path;
    return path.substr(s + 1) + "  (" + path.substr(0, s + 1) + ")";
}

#if VJ_RECORD_FFMPEG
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
#endif   // VJ_RECORD_FFMPEG

}  // namespace

namespace recui {

#if VJ_RECORD_FFMPEG
void SDLCALL ffmpegPicked(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_mailMu);
    if (g_dialogsOpen > 0) g_dialogsOpen--;
    g_mailFfmpegSet = true;
    g_mailFfmpeg = list && list[0] ? list[0] : "";   // cancelled or failed: empty, ignored
}
#endif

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

}  // namespace recui

using recui::baseName;
using recui::dialogAsked;
using recui::folderPicked;
#if VJ_RECORD_FFMPEG
using recui::ffmpegPicked;
#endif

RecordUiState& App::recUi()
{
    if (!recUi_) {
        recUi_ = std::make_shared<RecordUiState>();
        recUi_->store = std::make_unique<rec::PresetStore>(paths.root + "recording-presets.ini");
    }
    return *recUi_;
}

// ---- settings ------------------------------------------------------------------------------------------------------------------------

bool App::recordingAvailable() const { return windowedRecording(); }

void App::loadRecordingSettings()
{
    recSource_ = cfg.get("record.source", "game");
    if (recSource_ != "game" && recSource_ != "shader") recSource_ = "game";
    recPresetName_ = cfg.get("record.preset", rec::builtinPresets().front().name);
#if VJ_RECORD_FFMPEG
    recEncoder_ = cfg.get("record.encoder", "");
#else
    recEncoder_.clear();   // the Store edition has no control for this ffmpeg encoder name: a saved one (from another edition) is left in config.ini and not used
#endif
    recFolder_ = cfg.get("record.folder", "");
    recFfmpegUser_ = cfg.get("record.ffmpeg", "");
    recBackendSetting_ = rec::backendSettingName(rec::parseBackendSetting(cfg.get("record.backend", "auto")));
    recOverlayName_ = cfg.get("record.overlay", "");
    recVaapiDevice_ = cfg.get("record.vaapi_device", "");
    rec::recordKeysFromSettings(cfg.get(rec::kRecordToggleKeySetting, ""), cfg.get(rec::kRecordPauseKeySetting, ""), recKeyToggle_, recKeyPause_);
    loadStreamSettings();   // (#1275; after the keys: the stream key may not equal either)
}

void App::setRecordingSetting(const char* key, const std::string& value)
{
    const std::string k = key;
    if (k == "record.source") recSource_ = value;
    else if (k == "record.preset") recPresetName_ = value;
    else if (k == "record.encoder") recEncoder_ = value;
    else if (k == "record.folder") recFolder_ = value;
    else if (k == "record.ffmpeg") recFfmpegUser_ = value;
    else if (k == "record.backend") recBackendSetting_ = rec::backendSettingName(rec::parseBackendSetting(value));
    else if (k == "record.vaapi_device") recVaapiDevice_ = value;
    else if (k == "record.overlay") recOverlayName_ = value;
    if (value.empty() && (k == "record.encoder" || k == "record.folder" || k == "record.ffmpeg" || k == "record.vaapi_device" || k == "record.backend" ||
                          k == "record.overlay" || k == rec::kRecordToggleKeySetting || k == rec::kRecordPauseKeySetting || k == rec::kRecordStreamKeySetting))
        cfg.erase(key);   // unset = the default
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
    return rec::withEncoderOverride(p, recEncoder_);
}

// ---- menu, hotkeys ---------------------------------------------------------------------------------------------------------------------

bool App::recordingPauseShown() const { return rec::pauseRequestShown(recFlow_.phase(), recorder.pauseRequested()); }

// handleHotkey's share: the two recording keys (F12 and Shift+F12 unless rebound in Settings > Recording).
bool App::recordingKeyHandled(const SDL_KeyboardEvent& k)
{
    if (rec::hotKeyMatches(recKeyToggle_, k.key, k.mod)) {
        toggleRecording();
        return true;
    }
    if (rec::hotKeyMatches(recKeyPause_, k.key, k.mod)) {
        toggleRecordingPause();
        return true;
    }
    if (recKeyStream_.valid() && rec::hotKeyMatches(recKeyStream_, k.key, k.mod)) {
        toggleStreaming();
        return true;
    }
    return false;
}

// A key pressed while Settings > Recording waits for a new recording key.  True: the press was for the capture (it is not a hotkey and
// does not reach the game).  Escape cancels; a modifier alone keeps waiting; a key the rules refuse says why and keeps waiting.
bool App::recordingKeyWaiting() const
{
    return recUi_ && recUi_->keyWait != RecordUiState::KeyWait::None && !rec::captureWaitExpired(ImGui::GetFrameCount(), recUi_->keyWaitFrame);
}

bool App::recordingKeyCaptured(const SDL_KeyboardEvent& k)
{
    if (!recUi_ || recUi_->keyWait == RecordUiState::KeyWait::None) return false;
    RecordUiState& u = *recUi_;
    if (rec::captureWaitExpired(ImGui::GetFrameCount(), u.keyWaitFrame)) {   // the Keys section stopped drawing (the tab or window was closed): its wait is over, the key is a normal one
        u.keyWait = RecordUiState::KeyWait::None;
        u.keyNote.clear();
        return false;
    }
    const rec::HotKey got{k.key, rec::hotModsFromSdl(k.mod)};
    if (k.key == SDLK_ESCAPE && got.mods == 0) {
        u.keyWait = RecordUiState::KeyWait::None;
        u.keyNote.clear();
        return true;
    }
    if (k.key == SDLK_LSHIFT || k.key == SDLK_RSHIFT || k.key == SDLK_LCTRL || k.key == SDLK_RCTRL || k.key == SDLK_LALT || k.key == SDLK_RALT ||
        k.key == SDLK_LGUI || k.key == SDLK_RGUI)
        return true;   // the modifier of a chord; wait for the key
    if (u.keyWait == RecordUiState::KeyWait::Stream) {   // the stream key: no default, must differ from the other two
        u.keyNote = rec::hotKeyProblem(got, recKeyToggle_);
        if (u.keyNote.empty() && got == recKeyPause_) u.keyNote = rec::hotKeyLabel(got) + " is the other recording key.";
        if (!u.keyNote.empty()) return true;
        recKeyStream_ = got;
        setRecordingSetting(rec::kRecordStreamKeySetting, rec::hotKeyToString(got));
        u.keyWait = RecordUiState::KeyWait::None;
        return true;
    }
    const bool toggle = u.keyWait == RecordUiState::KeyWait::Toggle;
    u.keyNote = rec::hotKeyProblem(got, toggle ? recKeyPause_ : recKeyToggle_);
    if (u.keyNote.empty() && recKeyStream_.valid() && got == recKeyStream_) u.keyNote = rec::hotKeyLabel(got) + " is the stream key.";
    if (!u.keyNote.empty()) return true;
    const rec::HotKey def = toggle ? rec::defaultRecordToggleKey() : rec::defaultRecordPauseKey();
    (toggle ? recKeyToggle_ : recKeyPause_) = got;
    setRecordingSetting(toggle ? rec::kRecordToggleKeySetting : rec::kRecordPauseKeySetting, got == def ? std::string() : rec::hotKeyToString(got));
    u.keyWait = RecordUiState::KeyWait::None;
    return true;
}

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

std::string App::effectiveBackendSetting() const
{
    return !recordBackend_.empty() && recordBackend_ != "null" ? recordBackend_ : recBackendSetting_;
}

rec::BackendChoice App::recordChoice() { return recordChoice(effectiveRecordPreset()); }

rec::BackendChoice App::recordChoice(const rec::Preset& preset)
{
#if !VJ_RECORD_FFMPEG
    // The Store edition has the OS encoder only: nothing to look for, nothing to choose.
    rec::BackendChoice c;
    c.decided = true;
    c.kind = rec::BackendKind::Os;
    c.why = "Recording uses " + osEncoderName() + ".";
    const std::vector<std::string> bad = rec::osPresetErrors(preset, rec::osCaps());
    if (!bad.empty()) c.error = bad.front();
    return c;
#else
    rec::BackendFacts f;
    f.setting = rec::parseBackendSetting(effectiveBackendSetting());
    f.ffmpeg = !ffmpegChecked_ ? rec::FfmpegState::Unchecked
               : !ffmpegProbed_ ? rec::FfmpegState::Missing
               : ffmpegInfo_.tooOld ? rec::FfmpegState::TooOld
                                    : rec::FfmpegState::Usable;
    f.explicitRequest = !recordBackend_.empty();
    f.osAvailable = rec::osBackendAvailable();
    f.osName = osEncoderName();
    if (f.osAvailable) {
        const std::vector<std::string> bad = rec::osPresetErrors(preset, rec::osCaps());
        if (!bad.empty()) f.osPresetProblem = bad.front();
    }
    return rec::chooseBackend(f);
#endif
}

App::RecReady App::recordReadiness()
{
    if (recordBackend_ == "null" && !streamIntent_) return RecReady::Ready;   // (a stream has no null backend: it needs ffmpeg)
    if (!streamIntent_) {   // a stream is always ffmpeg's (#1275): the backend choice is for recordings
        const rec::BackendChoice c = recordChoice();
        if (!c.decided) return RecReady::NeedCheck;
        if (c.kind == rec::BackendKind::Os) return c.error.empty() ? RecReady::Ready : RecReady::NoEncoder;   // says why and opens the tab
    }
#if !VJ_RECORD_FFMPEG
    return RecReady::NoEncoder;   // (never reached: the Store edition's choice is the OS encoder, and it has no streaming)
#else
    if (!ffmpegChecked_) return RecReady::NeedCheck;
    if (!ffmpegProbed_) return RecReady::NoFfmpeg;
    if (ffmpegInfo_.tooOld) return RecReady::TooOld;
    if (streamIntent_ && !ffmpegInfo_.streamCapsKnown) return RecReady::NeedCheck;   // a stream needs the protocol list: the background check asks for it (a failed or cancelled ask is asked again there, never from the start call)
    const std::string e = rec::resolveEncoder(wantedEncoder(), ffmpegInfo_);
    if (e.empty()) return RecReady::NoEncoder;
    if (rec::isHardwareEncoder(e) && !ffmpegInfo_.hw.count(e)) return RecReady::NeedCheck;   // not tested yet: the job tests it
    return RecReady::Ready;
#endif
}

void App::toggleRecording()
{
    const bool viaStream = streamNext_;   // (taken first: every return below leaves it cleared)
    streamNext_ = false;
    if (!recordingAvailable()) return;
    // One session at a time (#1275): the recording key does not stop a stream (the stream's own key and File > Stop Streaming do), and a
    // Start Streaming asked for while a recording runs was refused by toggleStreaming().
    if (!viaStream && streaming_ && recFlow_.phase() != rec::Phase::Idle) {
        toast("A stream is running. Stop it from File > Stop Streaming.", 3.5, 2);
        return;
    }
    if (recFlow_.phase() == rec::Phase::Idle && haltedNow() && !threaded()) {   // a START only: inline, the UI runs inside retro_run and the core cannot be re-entered (stop and pause never touch the core)
        toast(kHaltedToast, 2.5, 2);
        return;
    }
    // The mode belongs to the toggle that arms the start (#1285): an Idle press or one that re-arms a withdrawn start decides it; a press that
    // cancels a pending start (or stops a session) carries none.  A recording press can therefore never find a stream waiting.
    streamIntent_ = (recFlow_.phase() == rec::Phase::Idle || (recFlow_.phase() == rec::Phase::Checking && !recFlow_.wantStart())) && viaStream;
    RecordUiState& u = recUi();
    RecReady rd = recordReadiness();
    if (recFlow_.phase() == rec::Phase::Idle && host.isLoaded()) {
#if VJ_RECORD_FFMPEG
        if (rd == RecReady::NoFfmpeg || rd == RecReady::TooOld) {   // maybe it was installed since: look again, in the background
            ffmpegChecked_ = false;
            ffmpegProbed_ = false;
            ffmpegInfo_ = rec::FfmpegInfo();
            ffmpegGen_++;
            rd = RecReady::NeedCheck;
        } else
#endif
        if (rd == RecReady::NoEncoder) {
            startRecordingFromUi();   // says which encoder and opens the tab
            return;
        }
    }
    switch (recFlow_.toggle(host.isLoaded(), rd == RecReady::Ready, viaStream)) {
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
    streamIntent_ = recFlow_.phase() == rec::Phase::Checking && recFlow_.wantStart() && recFlow_.stream();   // only a start still waiting for the check keeps it
    recordTick_ = true;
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
        if (recFlow_.toggle(host.isLoaded(), false, streamIntent_) == rec::FlowAct::BeginCheck) startRecordingJob(false);
        break;
    case RecReady::NoFfmpeg:
    case RecReady::TooOld: showRecordingSettings(true); break;   // the install panel says what to do
    case RecReady::NoEncoder:
        if (const rec::BackendChoice c = recordChoice(); !streamIntent_ && c.decided && c.kind == rec::BackendKind::Os)
            toast(c.error.empty() ? std::string(rec::osCaps().name) + " cannot record this preset. Pick another in Settings > Recording." : c.error, 8.0, 2);
#if VJ_RECORD_FFMPEG
        else toast("No usable encoder for " + wantedEncoder() + ". Pick another in Settings > Recording.", 6.0, 2);
#else
        else toast("This preset cannot be recorded. Pick another in Settings > Recording.", 6.0, 2);
#endif
        showRecordingSettings();
        break;
    case RecReady::Ready:
        if (!host.isLoaded()) break;
        recFlow_.toggle(true, true, streamIntent_);   // Idle: StartNow
        recFlow_.started(beginRecordingNow());
        break;
    }
    if (recFlow_.phase() != rec::Phase::Checking) streamIntent_ = false;
    recordTick_ = true;
}

// Idle, ffmpeg ready.  Picks the preset, the folder and the file; starts the session; false (with a toast) when it cannot.
bool App::beginRecordingNow()
{
    if (streamIntent_) return beginStreamingNow();   // (stream_app.cpp: the same start, a stream's settings and backend)
    RecordUiState& u = recUi();
    std::string err;
    const bool cli = u.useCliPath && !recCliPath_.empty();
    u.useCliPath = false;
    // Nothing may touch recordPreset_ while a session or a helper-thread stop holds a pointer to it: phase Idle means neither does.
    recordPreset_ = effectiveRecordPreset();
    // The preset as it will really be used (the encoder setting has replaced its own encoder): a container that cannot hold the
    // codec, say, is said now, not after ffmpeg has failed to start.
    {
        const rec::BackendChoice c = recordChoice();
        const std::vector<std::string> bad = rec::presetErrors(recordPreset_, c.kind);
        if (!bad.empty()) {
            toast("Cannot record with the preset \"" + recordPreset_.name + "\": " + bad.front(), 8.0, 2);
            showRecordingSettings();
            return false;
        }
    }
    if (cli) {
        // --record FILE against the preset this window really uses (Settings, unless --record-preset named one): a name with
        // no extension gets the container's, one with another container's is refused.
        recordPath_ = recCliPath_;
        if (recordBackend_ != "null" && !rec::applyContainerExtension(recordPath_, recordPreset_, err)) {   // (null writes nothing: any name)
            toast(err, 8.0, 2);
            u.failureDetail = err;
            return false;
        }
    } else {
        const std::string folder = rec::recordingFolder(recFolder_, videosFolder(), paths.portable, paths.root);
        std::error_code ec;
        std::filesystem::create_directories(rec::pathFromUtf8(folder), ec);
        // create_directories succeeds on a folder that exists, writable or not: try to make a file in it.
        if (!rec::folderWritable(folder)) {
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
    } else if (windowedRecording()) {
        reportOverlayNotes(overlayNotes_);
    }
    return ok;
}

// ---- the ffmpeg job ----------------------------------------------------------------------------------------------------------------

#if !VJ_RECORD_FFMPEG
void App::startRecordingJob(bool) {}   // (nothing to look for in this edition)
void App::finishRecordingJob() {}
#else
void App::startRecordingJob(bool sweep)
{
    RecordUiState& u = recUi();
    if (u.job.running) return;
    const char* base = SDL_GetBasePath();
    const std::string exeDir = base ? base : "";
    const std::string userPath = recFfmpegUser_;
    const std::string vaapiUser = recVaapiDevice_;
    const std::string wanted = wantedEncoder();
    rec::FfmpegInfo seed = ffmpegProbed_ ? ffmpegInfo_ : rec::FfmpegInfo();
    RecordUiState::Job& j = u.job;
    j.done.store(false);
    j.cancel.store(false);
    j.abort.store(false);
    j.sweep = sweep;
    j.gen = ffmpegGen_;
    j.found = false;
    j.info = rec::FfmpegInfo();
    j.running = true;
    try {
        j.th = std::thread([&j, seed, exeDir, userPath, vaapiUser, wanted, sweep]() mutable {
            rec::FfmpegInfo info = std::move(seed);
            bool found = !info.path.empty();
            if (!found) {
                const std::string path = rec::findFfmpeg(userPath, exeDir, rec::ffmpegSearchDirs());
                rec::FfmpegInfo probed;
                if (!path.empty() && rec::probeFfmpeg(path, probed, &j.abort)) {
                    info = std::move(probed);
                    found = true;
                }
            }
            if (found && !info.tooOld) {
                rec::chooseVaapiDevice(info, vaapiUser);   // the setting, else the first render node this user can open
                if (!info.streamCapsKnown) rec::probeStreamCaps(info, &j.abort);   // the protocols and containers: Settings > Streaming greys what is missing
                rec::chooseEncoder(wanted, info, &j.abort);   // the chain the start will walk: tested here, never on the UI or core thread
                if (sweep)
                    for (const std::string& e : rec::untestedHardware(info)) {
                        if (j.cancel.load() || j.abort.load()) break;
                        rec::testHardwareEncoder(info, e, &j.abort);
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
    if (recFlow_.phase() == rec::Phase::Checking) {
        const bool stream = recFlow_.stream();   // the pending request's own mode, read before checkDone releases it
        if (recFlow_.checkDone(host.isLoaded())) {
            streamIntent_ = stream;
            startRecordingFromUi();
        } else {
            streamIntent_ = false;
        }
    }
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
    if (u.job.running) {   // never joined here: one step can take seconds.  The child in flight is killed; its answer is dropped.
        u.job.cancel.store(true);
        u.job.abort.store(true);
        u.job.recheck = true;
    } else {
        if (recFlow_.phase() == rec::Phase::Idle) recFlow_.beginBackgroundCheck();
        startRecordingJob(recFlow_.phase() != rec::Phase::Recording);
    }
    recordTick_ = true;
}

#endif   // VJ_RECORD_FFMPEG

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
        toast(rec::savedToastText(recordOutPath_, tvMode.active()), rec::savedToastSeconds(tvMode.active()));   // TV mode: names the folder too (no file manager to open)
    }
    u.failureToasted = false;
    recordTick_ = true;
}

void App::recordingShutdown()
{
    if (!recUi_) return;
    recUi_->job.cancel.store(true);
    recUi_->job.abort.store(true);   // the probe or encoder test in flight is killed (the join below takes milliseconds, not the 10 s a test may run)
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
#if VJ_RECORD_FFMPEG
        if (haveFf && !ff.empty()) {
            setRecordingSetting("record.ffmpeg", ff);
            discardFfmpegCache();
        }
#endif
        if (haveFo && !fo.empty()) {
            setRecordingSetting("record.folder", fo);
            u.folderEdited = false;
        }
    }
    if (u.job.running && u.job.done.load(std::memory_order_acquire)) finishRecordingJob();
    if (u.finishThr.joinable() && u.finishDone.load(std::memory_order_acquire)) joinRecordingFinish();
    publishOverlayValues(false);   // (a session with overlays: fps, speed, title...)
    pollOverlayProblems(false);
    streamFrame();   // a stream that gave up (a paused game never reaches the Recorder, so the Recorder cannot say)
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
    if (recAutoStream_ && !host.isLoaded()) {
        // --stream in a window with no game yet: it starts when one shows a picture (the usage text says so); the wait counts from then
    } else if (recAutoStream_) {   // --stream in a window: when the game shows a picture
        if (recFlow_.phase() != rec::Phase::Idle || ++recAutoWait_ > 1800) {
            if (recAutoWait_ > 1800 && host.isLoaded()) toast("Could not start the stream: there was nothing to stream", 5.0, 2);
            recAutoStream_ = false;
        } else if (!u.job.running && video.hasFrame()) {
            recAutoStream_ = false;
            toggleStreaming();
        }
    }
    exportFrame();   // batch export (export_ui.cpp): the "finished" toast
    bool dialogPending;
    {
        std::lock_guard<std::mutex> lk(g_mailMu);
        dialogPending = g_dialogsOpen > 0 || g_mailFfmpegSet || g_mailFolderSet;
    }
    recordTick_ = exportBusy() || exportGlPending() || exportOpen_ || recAutoStart_ || recAutoStream_ || dialogPending || u.job.running || u.finishThr.joinable() || recFlow_.phase() != rec::Phase::Idle ||
                  u.revealUntil > now();
}

// ---- the indicator ---------------------------------------------------------------------------------------------------------------------

std::string App::recordIndicatorText() const
{
    if (streaming_ && recFlow_.phase() == rec::Phase::Recording) return streamIndicatorText();
    return rec::indicatorText(recFlow_.phase(), recorder.stats(), recorder.state() == rec::State::Paused);
}

void App::drawRecordingIndicator(ImDrawList* dl, float areaX, float areaY, float areaW)
{
    const rec::Phase ph = recFlow_.phase();
    if (ph != rec::Phase::Idle) {
        const bool paused = ph == rec::Phase::Recording && recorder.state() == rec::State::Paused;
        const bool reconnecting = streaming_ && streamStatus_ && streamStatus_->get() == rec::StreamState::Reconnecting;
        std::string text;
        if (ph == rec::Phase::Recording) text = streaming_ ? streamIndicatorText() : rec::indicatorTail(recorder.stats());   // the glyph is drawn, not typed: the font has neither
        else text = rec::indicatorText(ph, rec::Stats(), false);
        const float fs = ImGui::GetFontSize();
        const bool glyph = ph == rec::Phase::Recording;
        const float glyphW = glyph ? (paused ? fs * 0.75f : fs * 0.7f) : 0.0f;
        const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
        const float padX = 6.0f, padY = 3.0f, gap = glyph ? fs * 0.3f : 0.0f;
        const float w = padX * 2 + glyphW + gap + ts.x, h = ts.y + padY * 2;
        const ImVec2 p0(areaX + areaW - w - 8.0f, areaY + 6.0f), p1(p0.x + w, p0.y + h);
        dl->AddRectFilled(p0, p1, ui::u32(ui::overlay().fpsBg), 4.0f);
        const ImU32 col = ui::u32(paused || reconnecting ? ui::overlay().osdWarn : ui::overlay().toastRed);   // red recording, amber paused or reconnecting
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
    if (!tvMode.active() && !u.lastPath.empty() && u.revealUntil > now()) {   // (TV mode: the toast names the folder, and Settings > Recording shows the file with a focusable button)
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
#if VJ_RECORD_FFMPEG
    if (info && !info->path.empty()) choices = rec::encoderChoices(*info);
    else
#endif
    choices = {{"auto-h264", "Automatic (H.264)", false, true, false}, {"auto-hevc", "Automatic (HEVC)", false, true, false}};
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
    ImGui::TextWrapped("Record the game to a video file. %s starts and stops, %s pauses. The File menu does the same.",
                       rec::hotKeyLabel(recKeyToggle_).c_str(), rec::hotKeyLabel(recKeyPause_).c_str());
    const rec::BackendChoice choice = recordChoice();
    const bool osChosen = choice.decided && choice.kind == rec::BackendKind::Os;
    (void)osChosen;
#if !VJ_RECORD_FFMPEG
    ImGui::TextWrapped("Recording uses %s.", osEncoderName().c_str());
#else
    if (rec::osBackendAvailable())
        ImGui::TextWrapped("Recording uses %s. ffmpeg, a free program Virtual Jaguar does not include, adds more formats and encoders.", osEncoderName().c_str());
    else
        ImGui::TextWrapped("Recording needs ffmpeg, a free program. Virtual Jaguar does not include it.");
#endif
    ImGui::Spacing();

#if VJ_RECORD_FFMPEG
    // ---- ffmpeg: looked for the first time this tab is shown ------------------------------------------------------------------------------
    // Not at all when the setting is the OS encoder (nothing here needs ffmpeg); once for automatic (the choice needs the answer).
    const bool wantsFfmpegLook = rec::parseBackendSetting(effectiveBackendSetting()) != rec::BackendSetting::Os || !rec::osBackendAvailable();
    if (wantsFfmpegLook && !u.job.running && recFlow_.phase() == rec::Phase::Idle && recordBackend_ != "null") {
        if (!ffmpegChecked_) {
            recFlow_.beginBackgroundCheck();
            startRecordingJob(true);
        } else if (ffmpegProbed_ && !ffmpegInfo_.tooOld && !rec::untestedHardware(ffmpegInfo_).empty()) {
            recFlow_.beginBackgroundCheck();   // the hardware encoders are tested once, in the background
            startRecordingJob(true);
        }
    }
#endif
    const bool checking = u.job.running;
    (void)checking;

    ImGui::SeparatorText("Recording");
    // Backend (#1271)
#if VJ_RECORD_FFMPEG
    if (rec::osBackendAvailable()) {
        const char* labels[] = {"Automatic", "ffmpeg", rec::osCaps().name};
        const rec::BackendSetting cur = rec::parseBackendSetting(effectiveBackendSetting());
        int idx = cur == rec::BackendSetting::Ffmpeg ? 1 : cur == rec::BackendSetting::Os ? 2 : 0;
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        if (ImGui::Combo("Encoder program", &idx, labels, 3)) {
            recordBackend_ = recordBackend_ == "null" ? recordBackend_ : std::string();   // choosing here ends the command line's override
            setRecordingSetting("record.backend", idx == 1 ? "ffmpeg" : idx == 2 ? "os" : "auto");
        }
        ui::hint("Automatic uses ffmpeg when it is installed, and %s when it is not.", osEncoderName().c_str());
    }
#endif
    if (rec::osBackendAvailable() && VJ_RECORD_FFMPEG) {   // (elsewhere there is only one choice: nothing to say)
        if (!choice.decided) ImGui::TextUnformatted(rec::kIndicatorChecking);
        else if (!choice.why.empty()) ImGui::TextWrapped("%s", choice.why.c_str());
    }
    if (!choice.error.empty()) ui::coloredWrapped(ui::vec4(ui::pal().warning), choice.error.c_str());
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
        ui::hint("What you see keeps the shader and is recorded at the size it is drawn, up to 1440 lines high. The game's picture is as the game makes it.");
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
        if (ImGui::BeginCombo("Preset", rec::presetChoiceLabel(*cur, recEncoder_, choice.kind).c_str())) {
            for (const rec::Preset& p : all) {
#if !VJ_RECORD_FFMPEG
                // The built-ins this edition cannot write (needing ffmpeg) are not offered.
                if (p.builtin && p.name != cur->name && !rec::presetBlockReason(rec::withEncoderOverride(p, recEncoder_), choice.kind).empty()) continue;
#endif
                if (ImGui::Selectable(rec::presetChoiceLabel(p, recEncoder_, choice.kind).c_str(), p.name == cur->name)) {
                    recCliPreset_.clear();
                    setRecordingSetting("record.preset", p.name);
                }
            }
            ImGui::EndCombo();
        }
        if (!recCliPreset_.empty()) ui::hint("--record-preset sets this for now. It is not saved.");
        // A preset read from the user's file is held to the rules an edited one is: it stays here, and Edit opens it, but it cannot start
        // a recording until it is fixed.  (Judged as it will be used: the Encoder setting below replaces the preset's own.)
        {
            const rec::Preset used = rec::withEncoderOverride(*cur, recEncoder_);
            for (const std::string& m : rec::presetErrors(used, choice.kind)) ui::coloredWrapped(ui::vec4(ui::pal().error), m.c_str());
            if (choice.decided && choice.kind == rec::BackendKind::Os)
                for (const std::string& m : rec::osPresetNotes(used, rec::osCaps())) ui::hint("%s", m.c_str());
        }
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
        if (!user) ui::hint("Built-in presets cannot be changed. Duplicate one to make your own.");   // on its own wrapped line: beside the buttons it was clipped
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
    // Encoder (the Store edition's presets say H.264, HEVC or ProRes by themselves)
#if VJ_RECORD_FFMPEG
    {
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        std::string enc = recEncoder_;
        if (encoderCombo("Encoder", enc, ffmpegProbed_ ? &ffmpegInfo_ : nullptr, "The preset's own")) setRecordingSetting("record.encoder", enc);
        ui::hint(checking ? "Checking which hardware encoders work\xE2\x80\xA6" : "Hardware encoders are faster; software ones work everywhere.");
    }
#endif
    // Folder
    {
        const std::string eff = rec::recordingFolder(recFolder_, videosFolder(), paths.portable, paths.root);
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
        if (!tvMode.active() && ImGui::Button(kRevealFolderLabel)) {   // the file manager on the recordings (made first when it is not there yet)
            std::error_code ec;
            std::filesystem::create_directories(rec::pathFromUtf8(eff), ec);
            platform::openFolder(rec::folderToReveal(eff));
        }
        ui::hint("Files are named after the game and the time. The folder is made when the first recording starts.");
    }
    // Start / stop
    {
        const rec::Phase ph = recFlow_.phase();
        const char* label = ph == rec::Phase::Recording ? (streaming_ ? "Stop streaming" : "Stop recording") : "Start recording";
        const rec::Preset used = effectiveRecordPreset();
        const std::string blocked = ph == rec::Phase::Idle ? rec::presetBlockReason(used, choice.kind) : std::string();
#if VJ_RECORD_FFMPEG
        if (ImGui::Button("Export recordings\xE2\x80\xA6")) showExportRecordings();   // re-encode existing files: batch export (export_ui.cpp)
        ImGui::SameLine();
#endif
        ImGui::BeginDisabled(ph == rec::Phase::Finishing || (ph == rec::Phase::Idle && (!host.isLoaded() || !blocked.empty())));
        if (ImGui::Button(label)) {
            if (streaming_) toggleStreaming();
            else toggleRecording();
        }
        ImGui::EndDisabled();
        if (!blocked.empty()) ui::hint("The preset needs fixing first (see above).");
        const std::string t = recordIndicatorText();
        if (ph != rec::Phase::Idle) {
            ImGui::SameLine();
            ImGui::TextUnformatted(ph == rec::Phase::Recording && !streaming_ ? rec::indicatorTail(recorder.stats()).c_str() : t.c_str());
        } else if (!host.isLoaded()) {
            ImGui::SameLine();
            ImGui::TextDisabled("Load a game to record.");
        }
    }

    drawOverlaysSection();   // (overlay_ui.cpp)

    // ---- the keys, and (Linux) the VAAPI device ---------------------------------------------------------------------------------------------
    {
        const char* const waitLabel = "Press a key\xE2\x80\xA6 (Esc cancels)";
        auto keyRow = [&](const char* id, const char* what, const rec::HotKey& key, RecordUiState::KeyWait me) {
            const bool waiting = u.keyWait == me;
            if (waiting) u.keyWaitFrame = ImGui::GetFrameCount();
            ImGui::TextUnformatted(what);
            ImGui::SameLine(ui::em(12));
            const std::string label = (waiting ? std::string(waitLabel) : rec::hotKeyLabel(key)) + "###" + id;
            // While waiting, only a mouse click cancels: with keyboard navigation on (More settings from TV mode) an Enter or Space meant for
            // the capture would otherwise "press" this focused button and end the wait.
            const bool pressed = ImGui::Button(label.c_str(), ImVec2(ui::em(11), 0));
            if (pressed && (!waiting || ImGui::IsMouseReleased(ImGuiMouseButton_Left))) {
                u.keyWait = waiting ? RecordUiState::KeyWait::None : me;
                u.keyWaitFrame = ImGui::GetFrameCount();
                u.keyNote.clear();
            }
        };
        ImGui::Spacing();
        ImGui::SeparatorText("Keys");
        // A wait abandoned by closing Settings is dropped here, before a row stamps the frame and brings it back: otherwise the next key
        // pressed after the tab is opened again would become the recording key.
        if (u.keyWait != RecordUiState::KeyWait::None && rec::captureWaitExpired(ImGui::GetFrameCount(), u.keyWaitFrame)) {
            u.keyWait = RecordUiState::KeyWait::None;
            u.keyNote.clear();
        }
        keyRow("rectoggle", "Start / stop", recKeyToggle_, RecordUiState::KeyWait::Toggle);
        keyRow("recpause", "Pause / resume", recKeyPause_, RecordUiState::KeyWait::Pause);
#if VJ_RECORD_FFMPEG
        keyRow("recstream", "Start / stop streaming", recKeyStream_, RecordUiState::KeyWait::Stream);
        if (recKeyStream_.valid()) {   // there is no default to go back to: clearing is how a stream key is given up
            ImGui::SameLine();
            if (ImGui::SmallButton("Clear##streamkey")) {
                recKeyStream_ = rec::HotKey{};
                setRecordingSetting(rec::kRecordStreamKeySetting, "");
                u.keyWait = RecordUiState::KeyWait::None;
            }
        }
#endif
        if (!u.keyNote.empty() && u.keyWait != RecordUiState::KeyWait::None) ui::coloredWrapped(ui::vec4(ui::pal().error), u.keyNote.c_str());
        const bool isDefault = recKeyToggle_ == rec::defaultRecordToggleKey() && recKeyPause_ == rec::defaultRecordPauseKey();
        if (!isDefault) {
            if (ImGui::Button("Use F12 and Shift+F12")) {
                recKeyToggle_ = rec::defaultRecordToggleKey();
                recKeyPause_ = rec::defaultRecordPauseKey();
                setRecordingSetting(rec::kRecordToggleKeySetting, "");
                setRecordingSetting(rec::kRecordPauseKeySetting, "");
                u.keyWait = RecordUiState::KeyWait::None;
            }
        }
        ui::hint("Use a function key, or hold Ctrl, Alt or the system key with another key.");
#if VJ_RECORD_FFMPEG && !defined(_WIN32) && !defined(__APPLE__)
        {
            ImGui::Spacing();
            // What would be used with the box empty: found once (it lists /dev/dri), not every frame.
            static const std::string vaapiHint = rec::vaapiDeviceFor("");
            if (!u.vaapiEdited) std::snprintf(u.vaapiBuf, sizeof u.vaapiBuf, "%s", recVaapiDevice_.c_str());
            ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
            ImGui::InputTextWithHint("VAAPI device", vaapiHint.c_str(), u.vaapiBuf, sizeof u.vaapiBuf);
            if (ImGui::IsItemEdited()) u.vaapiEdited = true;
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                u.vaapiEdited = false;
                if (recVaapiDevice_ != u.vaapiBuf) {
                    setRecordingSetting("record.vaapi_device", u.vaapiBuf);
                    discardFfmpegCache();   // the hardware encoders are tested again on the new device
                }
            }
            ui::hint("The graphics device the h264_vaapi, hevc_vaapi and av1_vaapi encoders use. Blank: the first one you can open.");
        }
#endif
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
#if VJ_RECORD_FFMPEG
        ImGui::SetNextItemWidth(ui::fitWidth(1.0f, 14.0f, 60.0f));
        ImGui::InputText("Extra ffmpeg arguments", e.extra, sizeof e.extra);
#else
        if (e.extra[0]) {   // a preset made where ffmpeg is used: kept as it is, not used here, and the person may clear it
            ui::hint("This preset has extra ffmpeg arguments. They are kept in the preset and not used here.");
            if (ImGui::Button("Clear the extra arguments")) e.extra[0] = '\0';
        }
#endif
        for (const std::string& m : e.errors) ui::coloredWrapped(ui::vec4(ui::pal().error), m.c_str());
        if (ImGui::Button("Save")) {
            e.p.name = e.name;
            e.p.speed = e.speed;
            e.p.pixFmt = e.pixFmt;
            e.p.audioCodec = e.audioCodec;
            e.p.extraArgs = e.extra;
            e.p.builtin = false;
            // A preset is held to the rules of the edition, not of the backend chosen at the moment: one only ffmpeg can write is still a good
            // preset (batch export, and a Mac where ffmpeg is installed later); the tab labels it and blocks a start.
#if VJ_RECORD_FFMPEG
            e.errors = rec::presetErrors(e.p, rec::BackendKind::Ffmpeg);
#else
            e.errors = rec::presetErrors(e.p, rec::BackendKind::Os);
#endif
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

#if VJ_RECORD_FFMPEG
    drawStreamingSection();   // (stream_ui.cpp)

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
    } else if (ffmpegChecked_ && osChosen && effectiveBackendSetting() != "ffmpeg") {
        ImGui::TextWrapped("ffmpeg is not needed: recording uses %s. Install it only for the formats and encoders it adds.", osEncoderName().c_str());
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
#endif

    // ---- the last recording and what went wrong ------------------------------------------------------------------------------------------
    if (!u.lastPath.empty() || !u.failureDetail.empty()) {
        ImGui::Spacing();
        ImGui::SeparatorText("Last recording");
        if (!u.lastPath.empty()) {
            ImGui::TextWrapped("%s", pathLabel(u.lastPath).c_str());
            if (!tvMode.active() && ImGui::Button(kRevealLabel)) platform::revealFile(u.lastPath);
        }
        if (!u.failureDetail.empty() && ImGui::CollapsingHeader("Details", ImGuiTreeNodeFlags_DefaultOpen)) {
            std::string d = u.failureDetail;
            ImGui::InputTextMultiline("##details", d.data(), d.size() + 1, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 8.0f), ImGuiInputTextFlags_ReadOnly);
            if (ImGui::Button("Copy details")) ImGui::SetClipboardText(u.failureDetail.c_str());
        }
    }
}

}  // namespace vj
