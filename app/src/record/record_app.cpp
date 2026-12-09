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
    sp.source = rec::Source::Game;
    sp.fps = host.fps();
    sp.sampleRate = (unsigned)std::llround(host.sampleRate());
    sp.displayAspect = host.aspect();
    sp.blockWhenFull = headless_;
    sp.path = recordOutPath_;
    if (!recorder.start(std::move(backend), recordPreset_, sp, err)) return false;
    recordSession_ = true;
    recordUsedPaths_.insert(recordOutPath_);
    return true;
}

// Once per session, wherever it ends (content close, content switch, exit); headless runs report it on stdout.
void App::stopRecording() {
    if (!recordSession_) return;
    recordSession_ = false;
    recordLast_ = recorder.stop();   // may block up to the Recorder's stop timeout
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
