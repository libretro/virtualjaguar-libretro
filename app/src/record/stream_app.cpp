// The App's side of live streaming (#1275): the settings, the key file, starting and stopping a stream for the loaded game, the
// indicator, and the headless run.  A stream is a Recorder session with a different backend (record/backend_stream.cpp), so the start /
// stop / pause state machine, the threads and the ffmpeg check are the recording's (record_ui.cpp); this file only adds what differs.
//
// One session at a time: recording or streaming.  toggleRecording() refuses a Start Recording while a stream runs (and the other way round),
// with a toast.  Pause (the recording's pause key) holds the picture and sends silence; the stream goes on.
#include <SDL3/SDL.h>

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app.h"
#include "paths.h"
#include "record/backend_stream.h"
#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/record_flow.h"
#include "record/record_hotkeys.h"
#include "record/record_presets.h"
#include "record/record_ui_state.h"
#include "record/shader_capture_plan.h"
#include "record/stream_args.h"
#include "record/stream_config.h"
#include "record/stream_redact.h"
#include "record/vaapi_device.h"

namespace vj {

rec::KeyStore& App::streamKeys()
{
    if (!streamKeyStore_) streamKeyStore_.reset(new rec::KeyStore(paths.root + "stream.key"));
    return *streamKeyStore_;
}

void App::loadStreamSettings()
{
    streamSettings_ = rec::streamSettingsFromConfig(cfg);
    recKeyStream_ = rec::streamKeyFromSetting(cfg.get(rec::kRecordStreamKeySetting, ""), recKeyToggle_, recKeyPause_);
}

void App::saveStreamSettings()
{
    rec::streamSettingsToConfig(streamSettings_, cfg);
    cfg.save();
}

// The settings this run uses: --stream URL replaces the address (for this run only; never saved).
rec::StreamSettings App::effectiveStreamSettings() const
{
    rec::StreamSettings s = streamSettings_;
    if (!streamCliUrl_.empty()) s.server = streamCliUrl_;
    return s;
}

bool App::streamingLive() const { return streaming_ && recFlow_.phase() == rec::Phase::Recording; }

std::string App::wantedEncoder()
{
    return streamIntent_ ? effectiveStreamSettings().encoder : rec::videoEncoderFor(effectiveRecordPreset());
}

// ---- windowed ------------------------------------------------------------------------------------------------------------------------

void App::toggleStreaming()
{
    if (!recordingAvailable()) return;
    const rec::Phase ph = recFlow_.phase();
    if (ph == rec::Phase::Finishing) return;
    if (ph == rec::Phase::Recording && streaming_) {   // Stop
        streamNext_ = true;
        toggleRecording();
        return;
    }
    if (ph == rec::Phase::Checking && recFlow_.wantStart()) {
        if (recFlow_.stream()) {   // asked again while ffmpeg is being checked: cancels the start
            streamNext_ = true;
            toggleRecording();
            return;
        }
        toast("Stop the recording before you start streaming", 3.5, 2);   // a recording waits for the check
        return;
    }
    if (ph != rec::Phase::Idle && ph != rec::Phase::Checking) {
        toast("Stop the recording before you start streaming", 3.5, 2);
        return;
    }
    if (!host.isLoaded()) {
        toast("Load a game to stream", 3.0, 2);
        return;
    }
    const std::string why = rec::streamSettingsProblem(effectiveStreamSettings());
    if (!why.empty()) {
        toast(why, 6.0, 2);
        showRecordingSettings();
        return;
    }
    streamNext_ = true;
    toggleRecording();
}

// Idle, ffmpeg ready (record_ui.cpp: beginRecordingNow).
bool App::beginStreamingNow()
{
    streamIntent_ = false;
    RecordUiState& u = recUi();
    u.useCliPath = false;
    const rec::StreamSettings s = effectiveStreamSettings();
    std::string why = rec::streamSettingsProblem(s);
    if (why.empty() && ffmpegInfo_.streamCapsKnown) why = rec::streamProtoUnavailable(rec::streamProtoOf(s.server), ffmpegInfo_.outputProtocols, ffmpegInfo_.muxers);
    if (!why.empty()) {
        toast(why, 7.0, 2);
        u.failureDetail = why;
        showRecordingSettings();
        return false;
    }
    recordPreset_ = effectiveRecordPreset();   // the Recorder keeps a pointer to it (the stream backend does not use it)
    u.failureToasted = false;
    u.sizeNoticed = false;
    recordLast_ = rec::CloseResult();
    streaming_ = true;
    std::string err;
    bool ok = emuCall([&] { return startRecordingImpl(rec::Source::Game, 0, 0, err); });
    if (!ok && err.empty()) err = haltedNow() ? std::string(kHaltedToast) : std::string("the emulation thread is busy");
    if (!ok) {
        streaming_ = false;
        toast("Could not start streaming: " + err, 7.0, 2);
        u.failureDetail = err;
    } else if (windowedRecording()) {
        reportOverlayNotes(overlayNotes_);
    }
    return ok;
}

// recordingFrame(): the stream gave up (the network stayed down past the reconnect limit, ffmpeg refused the address, the pause timed
// out).  A paused game never calls the Recorder, so this is the only place that learns of it then.
void App::streamFrame()
{
    if (!streaming_ || !streamStatus_ || !streamStatus_->failed() || recFlow_.phase() != rec::Phase::Recording) return;
    RecordUiState& u = recUi();
    const std::string why = streamStatus_->failure();
    u.failureToasted = true;
    toast(why, 9.0, 2);
    u.failureDetail = why;
    stopRecordingAsync();
}

void App::reportStreaming(const rec::CloseResult& r)
{
    RecordUiState& u = recUi();
    if (!r.ok) {
        u.failureDetail = r.error + (r.detail.empty() ? std::string() : "\n" + r.detail);
        if (!u.failureToasted) toast(r.error, 9.0, 2);
    } else {
        u.failureDetail.clear();
        toast("Streaming ended" + (r.detail.empty() ? std::string() : " (" + r.detail + ")"), 3.5);
    }
    u.failureToasted = false;
    recordTick_ = true;
}

std::string App::streamIndicatorText() const
{
    if (!streaming_ || !streamStatus_ || recFlow_.phase() != rec::Phase::Recording) return {};
    const rec::StreamStatus& st = *streamStatus_;
    return rec::streamIndicatorText(st.get(), st.streamNs.load(), st.reconnectAttempt.load(), effectiveStreamSettings().maxReconnects, st.dropped());
}

// ---- the session (the core's thread, or the UI's while the core cannot be inside a frame) --------------------------------------------

bool App::startStreamImpl(std::string& err)
{
    if (recorder.active() || recordSession_) {
        err = "already recording";
        return false;
    }
    const rec::StreamSettings s = effectiveStreamSettings();
    err = rec::streamSettingsProblem(s);
    if (!err.empty()) return false;
    if (!windowedRecording()) {
        if (!ffmpegProbed_) {   // headless: the first content probes (a few short child processes)
            const char* base = SDL_GetBasePath();
            const std::string found = rec::findFfmpeg(recFfmpegUser_, base ? base : "", rec::ffmpegSearchDirs());
            rec::FfmpegInfo info;
            if (found.empty() || !rec::probeFfmpeg(found, info)) {
                err = "ffmpeg not found";
                return false;
            }
            ffmpegInfo_ = std::move(info);
            rec::chooseVaapiDevice(ffmpegInfo_, recVaapiDevice_);
            ffmpegProbed_ = true;
        }
        if (ffmpegInfo_.tooOld) {
            err = "ffmpeg " + ffmpegInfo_.version.text + " is too old (5.1 or newer is needed)";
            return false;
        }
        if (!ffmpegInfo_.streamCapsKnown && !rec::probeStreamCaps(ffmpegInfo_)) {
            err = "Could not ask ffmpeg which streaming protocols it has";
            return false;
        }
        if (rec::chooseEncoder(s.encoder, ffmpegInfo_).empty()) {
            err = "No usable encoder for " + s.encoder;
            return false;
        }
    } else {
        if (!ffmpegProbed_) {   // the UI found and probed ffmpeg on a background thread first (record_ui.cpp)
            err = "ffmpeg not found";
            return false;
        }
        if (ffmpegInfo_.tooOld) {
            err = "ffmpeg " + ffmpegInfo_.version.text + " is too old (5.1 or newer is needed)";
            return false;
        }
        if (!ffmpegInfo_.streamCapsKnown) {   // (recordReadiness sends a stream back to the background check until it knows: ffmpeg is never run from the window's start call)
            err = "Could not ask ffmpeg which streaming protocols it has. Check ffmpeg again in Settings > Recording.";
            return false;
        }
        const std::string e = rec::resolveEncoder(s.encoder, ffmpegInfo_);
        if (e.empty() || (rec::isHardwareEncoder(e) && !ffmpegInfo_.hw.count(e))) {
            err = "No usable encoder for " + s.encoder;
            return false;
        }
    }
    rec::StreamBackendConfig bc;
    bc.info = ffmpegInfo_;
    bc.settings = s;
    bc.key = rec::effectiveStreamKey(streamKeys());
    bc.status = std::make_shared<rec::StreamStatus>();
    bc.printArgs = headless_;   // the redacted command line, to stderr: how a headless run shows what ffmpeg was told
    streamStatus_ = bc.status;
    rec::StartParams sp;
    sp.source = rec::Source::Game;
    sp.fps = host.fps();
    sp.sampleRate = (unsigned)std::llround(host.sampleRate());
    sp.displayAspect = rec::recordingDisplayAspect(rec::Source::Game, host.aspect(), 0, 0);
    sp.blockWhenFull = false;   // a stream never makes the game wait: a late picture is dropped instead
    sp.path = "stream";
    streamPaceFps_ = sp.fps > 1.0 ? sp.fps : 60.0;
    if (!makeOverlay(true, 0, 0, sp.overlay, err)) return false;
    if (!recorder.start(rec::makeStreamBackend(bc), recordPreset_, sp, err)) {
        overlayValues_.reset();
        overlayEngine_.reset();
        return false;
    }
    recordSession_ = true;
    return true;
}

// ---- headless ------------------------------------------------------------------------------------------------------------------------

bool App::streamHeadlessStart(std::string& err)
{
    recordPreset_ = rec::builtinPresets().front();
    streaming_ = true;
    if (!startRecordingImpl(rec::Source::Game, 0, 0, err)) {
        streaming_ = false;
        return false;
    }
    return true;
}

// The headless loop runs as fast as the host allows; a stream needs the game at its own speed (the ingest does not buffer minutes of video).
// `framesDone` frames have run since `t0` (SDL_GetPerformanceCounter): wait until they are due.
bool App::streamHeadlessPace(unsigned framesDone, uint64_t t0)
{
    if (!streaming_ || !streamStatus_) return true;
    if (streamStatus_->failed()) return false;
    const double due = double(framesDone) / streamPaceFps_;
    const double have = double(SDL_GetPerformanceCounter() - t0) / double(perfFreq_);
    if (due > have) SDL_DelayNS((Uint64)((due - have) * 1e9));
    return !streamStatus_->failed();
}

}  // namespace vj
