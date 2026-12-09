// The App's side of video recording (#1261): starting and stopping a session for the loaded game, and the headless report.
// The per-frame hooks live in App::wireHost (audio) and CoreHost::onVideo; this file never runs on the per-frame path.
#include <cmath>
#include <cstdio>
#include <string>

#include "app.h"
#include "record/record_presets.h"

namespace vj {

void App::configureRecording(const CliArgs& a) {
    recordPath_ = a.record;
    recordBackend_ = a.recordBackend;
    for (const rec::Preset& p : rec::builtinPresets())
        if (p.name == a.recordPreset) recordPreset_ = p;
}

// Called where the core cannot be inside onAudio / onFrameEnd: headless, on the core's thread after a load and before
// the first frame (the emulation thread only runs frames when advance() asks).
bool App::startRecording(std::string& err) {
    if (recordPath_.empty()) {
        err = "no --record file";
        return false;
    }
    if (recorder.active() || recordSession_) {
        err = "already recording";
        return false;
    }
    std::unique_ptr<rec::RecordBackend> backend;
    if (recordBackend_ == "null") backend = rec::makeNullBackend();
    else {
        err = "the ffmpeg recording backend is not available in this build yet";
        return false;
    }
    rec::StartParams sp;
    sp.source = rec::Source::Game;
    sp.fps = host.fps();
    sp.sampleRate = (unsigned)std::llround(host.sampleRate());
    sp.displayAspect = host.aspect();
    sp.blockWhenFull = headless_;
    sp.path = recordPath_;
    if (!recorder.start(std::move(backend), recordPreset_, sp, err)) return false;
    recordSession_ = true;
    return true;
}

// Once per session, wherever it ends (content close, content switch, exit); headless runs report it on stdout.
void App::stopRecording() {
    if (!recordSession_) return;
    recordSession_ = false;
    recordLast_ = recorder.stop();   // may block up to the Recorder's stop timeout
    if (!headless_) return;
    if (recordLast_.ok) std::printf("record: %s\n", recordLast_.detail.c_str());
    else std::fprintf(stderr, "headless: FAIL recording: %s\n", recordLast_.error.c_str());
    std::fflush(stdout);
}

void App::toggleRecordingPause() {
    recorder.requestPause(recorder.state() != rec::State::Paused);
}

}  // namespace vj
