// The App's side of video recording (#1261): starting and stopping a session for the loaded game, and the headless report.
// The per-frame hooks live in App::wireHost (audio) and CoreHost::onVideo; this file never runs on the per-frame path.
#include <SDL3/SDL.h>

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "app.h"
#include "record/record_backend.h"
#include "record/record_edition.h"
#include "record/record_flow.h"
#include "record/record_presets.h"
#include "record/shader_capture.h"
#include "record/shader_capture_plan.h"
#if VJ_RECORD_FFMPEG
#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"
#include "record/vaapi_device.h"
#endif

namespace vj {

namespace {

// `path` for the first recording of a run; "<stem> (2).<ext>", "(3)", ... for later ones.  An image sequence's output
// is a folder, so it has no extension to keep.
std::string uniqueOutput(const std::string& path, bool folder, const std::set<std::string>& used)
{
    if (!used.count(path)) return path;
    std::string stem = path, ext;
    const size_t dot = path.find_last_of('.');
    const size_t sep = path.find_last_of("/\\");
    if (!folder && dot != std::string::npos && dot > 0 && (sep == std::string::npos || dot > sep + 1)) {
        stem = path.substr(0, dot);
        ext = path.substr(dot);
    }
    for (int n = 2;; ++n) {
        const std::string cand = stem + " (" + std::to_string(n) + ")" + ext;
        if (!used.count(cand)) return cand;
    }
}

}  // namespace

void App::configureRecording(const CliArgs& a) {
    rec::setFfmpegAlternative(VJ_RECORD_FFMPEG != 0);
    recordPath_ = a.record;
    recordBackend_ = a.recordBackend;
    for (const rec::Preset& p : rec::builtinPresets())
        if (p.name == a.recordPreset) recordPreset_ = p;
    // A window: these flags win over Settings > Recording for this run and are never saved (record_ui.cpp).
    recCliPath_ = a.record;
    recCliPreset_ = a.recordPresetGiven ? a.recordPreset : std::string();
    recCliSource_ = a.recordSourceGiven ? a.recordSource : std::string();
    streamCliUrl_ = a.stream;
    recCliOverlay_ = a.recordOverlayGiven ? a.recordOverlay : std::string();
}

// Called where the core cannot be inside onAudio / onFrameEnd: headless, on the core's thread after a load and before
// the first frame (the emulation thread only runs frames when advance() asks).
bool App::startRecording(std::string& err) {
    return startRecordingImpl(rec::Source::Game, 0, 0, err);
}

bool App::startRecordingImpl(rec::Source source, unsigned shaderW, unsigned shaderH, std::string& err) {
    if (streaming_) return startStreamImpl(err);   // a stream is this Recorder session with another backend (stream_app.cpp)
    if (recordPath_.empty()) {
        err = "no --record file";
        return false;
    }
    if (recorder.active() || recordSession_) {
        err = "already recording";
        return false;
    }
    std::unique_ptr<rec::RecordBackend> backend;
    recordOutPath_ = recordPath_;
    if (recordBackend_ == "null") {
        backend = rec::makeNullBackend();
    } else {
        // Which backend (#1271): the setting (--record-backend wins), and for auto what a look for ffmpeg finds.  A window has looked
        // already (the UI's background job); a headless run looks here, once, and only when the setting needs the answer.
        const rec::BackendSetting setting = rec::parseBackendSetting(effectiveBackendSetting());
#if VJ_RECORD_FFMPEG
        // The saved "os" of a system without an OS encoder means "auto" (backend_select.cpp), so it needs the look too.
        const bool osUsed = setting == rec::BackendSetting::Os && (rec::osBackendAvailable() || !recordBackend_.empty());
        if (!windowedRecording() && !ffmpegProbed_ && !ffmpegChecked_ && !osUsed) {
            const char* base = SDL_GetBasePath();
            const std::string found = rec::findFfmpeg(recFfmpegUser_, base ? base : "", rec::ffmpegSearchDirs());
            rec::FfmpegInfo info;
            if (!found.empty() && rec::probeFfmpeg(found, info)) {
                ffmpegInfo_ = std::move(info);
                rec::chooseVaapiDevice(ffmpegInfo_, recVaapiDevice_);
                ffmpegProbed_ = true;
            }
            ffmpegChecked_ = true;   // a headless run that found none does not look again for the next content
        }
#else
        (void)setting;
#endif
        const rec::BackendChoice choice = recordChoice(recordPreset_);
        if (!choice.decided) {
            err = "ffmpeg not found";   // a window that never checked (the UI never lets this through)
            return false;
        }
        if (!choice.error.empty()) {
            err = choice.error;
            return false;
        }
        if (choice.kind == rec::BackendKind::Os) {
            // No ffmpeg anywhere on this path: the preset as the OS encoder will really use it.
            const std::vector<std::string> bad = rec::presetErrors(recordPreset_, rec::BackendKind::Os);
            if (!bad.empty()) {
                err = "Cannot record with the preset \"" + recordPreset_.name + "\": " + bad.front();
                return false;
            }
            for (const std::string& note : rec::osPresetNotes(recordPreset_, rec::osCaps())) std::fprintf(stderr, "record: note: %s\n", note.c_str());
            backend = rec::makeOsBackend();
            if (!backend) {
                err = "This build has no operating-system encoder";
                return false;
            }
        } else {
#if !VJ_RECORD_FFMPEG
            err = "This build has no operating-system encoder";   // (the Store edition's choice is always the OS one)
            return false;
#else
            if (!ffmpegProbed_) {
                err = "ffmpeg not found";
                return false;
            }
            if (!windowedRecording()) {
                // The preset as it will really be used, held to the rules the window holds it to: a speed the encoder refuses or an argument
                // list on two lines is said now, not after ffmpeg has failed to start.
                const std::vector<std::string> bad = rec::presetErrors(recordPreset_);
                if (!bad.empty()) {
                    err = "Cannot record with the preset \"" + recordPreset_.name + "\": " + bad.front();
                    return false;
                }
            }
            if (ffmpegInfo_.tooOld) {
                err = "ffmpeg " + ffmpegInfo_.version.text + " is too old (5.1 or newer is needed)";
                return false;
            }
            if (!windowedRecording()) {
                if (rec::chooseEncoder(rec::videoEncoderFor(recordPreset_), ffmpegInfo_).empty()) {
                    err = "No usable encoder for " + rec::videoEncoderFor(recordPreset_);
                    return false;
                }
            } else {
                const std::string e = rec::resolveEncoder(rec::videoEncoderFor(recordPreset_), ffmpegInfo_);
                if (e.empty() || (rec::isHardwareEncoder(e) && !ffmpegInfo_.hw.count(e))) {   // (the second: not tested yet, which the UI never lets through)
                    err = "No usable encoder for " + rec::videoEncoderFor(recordPreset_);
                    return false;
                }
            }
            backend = rec::makeFfmpegBackend(ffmpegInfo_);
#endif
        }
        recordOutPath_ = uniqueOutput(recordPath_, recordPreset_.container == "images", recordUsedPaths_);
    }
    rec::StartParams sp;
    sp.source = source;
    sp.shaderWidth = shaderW;
    sp.shaderHeight = shaderH;
    sp.fps = host.fps();
    sp.sampleRate = (unsigned)std::llround(host.sampleRate());
    sp.displayAspect = rec::recordingDisplayAspect(source, host.aspect(), shaderW, shaderH);
    sp.blockWhenFull = headless_;
    sp.path = recordOutPath_;
    if (!makeOverlay(false, source == rec::Source::Shader ? shaderW : 0, source == rec::Source::Shader ? shaderH : 0, sp.overlay, err)) return false;
    if (!recorder.start(std::move(backend), recordPreset_, sp, err)) {
        overlayValues_.reset();
        overlayEngine_.reset();
        return false;
    }
    recordSession_ = true;
    recordUsedPaths_.insert(recordOutPath_);
    return true;
}

// Source::Shader: what the player sees after the shader chain.
//
// Threads: startShaderRecording / shaderRecordFrame / stopRecording run on the UI thread (the GL context is current
// there); the Recorder is started on the core's thread through emuCall, so its start() never overlaps a hook.
//
// Where the first capture is guaranteed: shaderRecordFrame() runs once per UI present.  As soon as the core's thread has
// numbered a frame (recNumbered_) and a picture is on screen, the first present captures that picture under the newest
// number, whether or not a new slot was published (a static picture publishes none); a duplicate arriving later under the
// same number is skipped.  The Recorder opens its backend when the first picture arrives and holds the session's audio
// meanwhile in a one-second queue.  When no picture is on screen at all (minimised, nothing drawn) for 0.5 s of emulated
// time (rec::planShaderFrame), the session ends with "Nothing was drawn to record"; that is under the queue's second, so
// the Recorder's own errors are never relabelled.  Emulated time, not the wall clock: fast-forward fills the queue sooner.
bool App::startShaderRecording(std::string& err) {
    if (headless_ || !gl_ || !window_) {
        err = "recording the shader's output needs a window";
        return false;
    }
    if (recorder.active() || recordSession_ || shaderRec_) {
        err = "already recording";
        return false;
    }
    unsigned pw = 0, ph = 0, w = 0, h = 0;
    video.lastPresentSize(pw, ph);
    if (!host.isLoaded() || !video.lastDrawnTexture() || !rec::ShaderCapture::fitSize(pw, ph, w, h)) {
        err = "Nothing is on screen to record";
        return false;
    }
    if (!shaderCap_.init(w, h)) {
        err = "The graphics driver cannot read the picture back";
        return false;
    }
    recNumbered_.store(0, std::memory_order_relaxed);
    shaderNoTexStartNs_ = -1;
    shownRecFrame_ = 0;   // a number from an earlier session must not be mistaken for this one's
    shaderNothingDrawn_ = false;
    err.clear();
    if (!emuCall([&] { return startRecordingImpl(rec::Source::Shader, w, h, err); })) {
        if (err.empty()) err = "the emulation thread is busy";
        shaderCap_.shutdown();
        return false;
    }
    shaderRec_ = true;
    return true;
}

// Once per present while a shader session is live.  UI thread, GL context current.
void App::shaderRecordFrame() {
    if (recFlow_.phase() == rec::Phase::Finishing) return;   // the helper thread is stopping the Recorder: nothing more is captured
    if (!recorder.active()) {   // the Recorder failed: its own error text is kept
        stopRecordingAsync();   // (a window never blocks on ffmpeg closing the file)
        return;
    }
    shaderCap_.poll(recorder);
    const rec::Stats st = recorder.stats();
    const unsigned tex = video.lastDrawnTexture();
    rec::ShaderPlanIn in;
    in.lastCaptured = shaderCap_.lastCaptured();
    in.numbered = recNumbered_.load(std::memory_order_relaxed);
    // Threaded: the number of the slot the UI shows.  Inline: this thread numbered the last frame itself.
    in.slotNumber = threaded() ? shownRecFrame_ : emuRecFrame_;
    in.haveTexture = tex != 0;
    if (tex) {
        shaderNoTexStartNs_ = -1;
    } else {
        if (shaderNoTexStartNs_ < 0) shaderNoTexStartNs_ = st.durationNs;
        in.noTextureNs = st.durationNs - shaderNoTexStartNs_;
    }
    const rec::ShaderPlanOut out = rec::planShaderFrame(in);
    if (out.act == rec::ShaderPlanAct::Capture) {
        unsigned w = 0, h = 0;
        video.lastDrawnSize(w, h);
        shaderCap_.capture(tex, w, h, out.frame, &recorder, video.lastDrawnNearest());
    }
    video.forgetDrawn();   // the next UI frame sees a texture only if draw() ran in it
    if (out.act == rec::ShaderPlanAct::Fail) {
        shaderNothingDrawn_ = true;
        stopRecordingAsync();
    }
}

// Once per session, wherever it ends (content close, content switch, BIOS boot, exit); headless runs report it on stdout.
// Synchronous: it waits for ffmpeg to finish (the Recorder's stop timeout at the most) and first for a helper-thread stop
// that is already in flight (a user stop, or a failure), whose result it then reports.  The UI's own Stop takes
// stopRecordingAsync() instead.
void App::stopRecording() {
    recFlow_.contentChanged();   // a start waiting for the ffmpeg check belonged to the content that is going away
    joinRecordingFinish();
    if (!recordSession_) return;
    recordSession_ = false;
    if (shaderRec_) shaderCap_.flush(recorder);   // the reads in flight, while the Recorder still takes frames (UI thread, GL current)
    endRecordingSession(recorder.stop());          // may block up to the Recorder's stop timeout
    recFlow_.reset();
}

// After Recorder::stop() returned `r`, on the UI thread: the shader capture's GL objects (the context is alive: every caller
// runs before it is destroyed), the result kept, and reported.
void App::endRecordingSession(const rec::CloseResult& r) {
    recordLast_ = r;
    pollOverlayProblems(true);   // what went wrong while drawing, once more, before the engine goes
    overlayValues_.reset();
    overlayEngine_.reset();
    const bool wasStream = streaming_;
    streaming_ = false;
    // The Recorder's own "no frames" result is a success for a file (nothing to write).  A stream that no picture ever reached was never
    // started: the backend closes with "streamed ..." only when it was opened.
    if (wasStream && recordLast_.ok && recordLast_.detail.rfind("streamed ", 0) != 0) {
        recordLast_.ok = false;
        recordLast_.error = "The stream never started: no picture reached it (the game ran no frames).";
        recordLast_.detail.clear();
    }
    if (shaderRec_) {
        shaderCap_.shutdown();
        shaderRec_ = false;
        if (shaderNothingDrawn_) {
            shaderNothingDrawn_ = false;
            recordLast_.ok = false;
            recordLast_.error = "Nothing was drawn to record";
            recordLast_.detail.clear();
        }
        if (!recordLast_.ok) std::fprintf(stderr, "record: FAIL %s\n", recordLast_.error.c_str());
    }
    if (windowedRecording()) {
        if (wasStream) reportStreaming(recordLast_);
        else reportRecording(recordLast_);
        return;
    }
    if (wasStream) {   // headless (#1275): the failure text is already redacted by the backend
        if (!recordLast_.ok) std::fprintf(stderr, "stream: FAIL %s\n", recordLast_.error.c_str());
        else std::printf("stream: OK %s\n", recordLast_.detail.c_str());
        std::fflush(stdout);
        return;
    }
    if (!recordLast_.ok) std::fprintf(stderr, "record: FAIL %s\n", recordLast_.error.c_str());
    else if (recordBackend_ == "null") std::printf("record: %s\n", recordLast_.detail.c_str());
    else std::printf("record: OK %s %s\n", recordOutPath_.c_str(), recordLast_.detail.c_str());
    std::fflush(stdout);
}

void App::toggleRecordingPause() {
    if (!recFlow_.canPause()) return;   // not recording, or being finished
    recorder.togglePause();   // the requested state, not the applied one: two quick presses are a pause and a resume
}

}  // namespace vj
