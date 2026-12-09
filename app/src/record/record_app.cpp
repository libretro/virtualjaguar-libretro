// The App's side of video recording (#1261): starting and stopping a session for the loaded game, and the headless report.
// The per-frame hooks live in App::wireHost (audio) and CoreHost::onVideo; this file never runs on the per-frame path.
#include <SDL3/SDL.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "app.h"
#include "record/ffmpeg_probe.h"
#include "record/record_backend.h"
#include "record/record_presets.h"
#include "record/shader_capture.h"
#include "record/shader_capture_plan.h"

namespace vj {

namespace {

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x(suffix);
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}

// An encoder that drives hardware (and so may be listed by ffmpeg yet unusable on this machine).
bool isHardwareEncoder(const std::string& e)
{
    for (const char* sfx : {"_videotoolbox", "_nvenc", "_qsv", "_amf", "_vaapi", "_mf"})
        if (endsWith(e, sfx)) return true;
    return false;
}

// The encoder the preset will use, with every hardware candidate on the way tested once (the probe's one-frame
// encode) and the result kept in `info`.  "" = nothing usable.
std::string chooseEncoder(const std::string& wanted, rec::FfmpegInfo& info)
{
    for (;;) {
        const std::string e = rec::resolveEncoder(wanted, info);
        if (e.empty() || !isHardwareEncoder(e) || info.hw.count(e)) return e;
        rec::testHardwareEncoder(info, e);   // records Usable / Unusable: the next resolve either keeps e or moves on
    }
}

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
    recordPath_ = a.record;
    recordBackend_ = a.recordBackend;
    for (const rec::Preset& p : rec::builtinPresets())
        if (p.name == a.recordPreset) recordPreset_ = p;
}

// Called where the core cannot be inside onAudio / onFrameEnd: headless, on the core's thread after a load and before
// the first frame (the emulation thread only runs frames when advance() asks).
bool App::startRecording(std::string& err) {
    return startRecordingImpl(rec::Source::Game, 0, 0, err);
}

bool App::startRecordingImpl(rec::Source source, unsigned shaderW, unsigned shaderH, std::string& err) {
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
        if (!ffmpegProbed_) {   // the first content probes (two short child processes); later ones reuse it
            const char* base = SDL_GetBasePath();
            const std::string found = rec::findFfmpeg({}, base ? base : "", rec::ffmpegSearchDirs());
            rec::FfmpegInfo info;
            if (found.empty() || !rec::probeFfmpeg(found, info)) {
                err = "ffmpeg not found";
                return false;
            }
            ffmpegInfo_ = std::move(info);
            ffmpegProbed_ = true;
        }
        if (ffmpegInfo_.tooOld) {
            err = "ffmpeg " + ffmpegInfo_.version.text + " is too old (5.1 or newer is needed)";
            return false;
        }
        if (chooseEncoder(recordPreset_.videoEncoder, ffmpegInfo_).empty()) {
            err = "No usable encoder for " + recordPreset_.videoEncoder;
            return false;
        }
        recordOutPath_ = uniqueOutput(recordPath_, recordPreset_.container == "images", recordUsedPaths_);
        backend = rec::makeFfmpegBackend(ffmpegInfo_);
    }
    rec::StartParams sp;
    sp.source = source;
    sp.shaderWidth = shaderW;
    sp.shaderHeight = shaderH;
    sp.fps = host.fps();
    shaderRecFps_ = sp.fps;
    sp.sampleRate = (unsigned)std::llround(host.sampleRate());
    sp.displayAspect = host.aspect();
    sp.blockWhenFull = headless_;
    sp.path = recordOutPath_;
    if (!recorder.start(std::move(backend), recordPreset_, sp, err)) return false;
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
    if (!recorder.active()) {   // the Recorder failed: its own error text is kept
        stopRecording();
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
        shaderCap_.capture(tex, w, h, out.frame, &recorder);
    }
    video.forgetDrawn();   // the next UI frame sees a texture only if draw() ran in it
    if (out.act == rec::ShaderPlanAct::Fail) {
        shaderNothingDrawn_ = true;
        stopRecording();
    }
}

// Once per session, wherever it ends (content close, content switch, exit); headless runs report it on stdout.
void App::stopRecording() {
    if (!recordSession_) return;
    recordSession_ = false;
    if (shaderRec_) shaderCap_.flush(recorder);   // the reads in flight, while the Recorder still takes frames (UI thread, GL current)
    recordLast_ = recorder.stop();   // may block up to the Recorder's stop timeout
    if (shaderRec_) {
        shaderCap_.shutdown();       // the GL objects go while the context is alive: every caller runs before it is destroyed
        shaderRec_ = false;
        if (shaderNothingDrawn_) {
            shaderNothingDrawn_ = false;
            recordLast_.ok = false;
            recordLast_.error = "Nothing was drawn to record";
            recordLast_.detail.clear();
        }
        if (!recordLast_.ok) std::fprintf(stderr, "record: FAIL %s\n", recordLast_.error.c_str());
    }
    if (!headless_) return;
    if (!recordLast_.ok) std::fprintf(stderr, "record: FAIL %s\n", recordLast_.error.c_str());
    else if (recordBackend_ == "null") std::printf("record: %s\n", recordLast_.detail.c_str());
    else std::printf("record: OK %s %s\n", recordOutPath_.c_str(), recordLast_.detail.c_str());
    std::fflush(stdout);
}

void App::toggleRecordingPause() {
    recorder.requestPause(recorder.state() != rec::State::Paused);
}

}  // namespace vj
