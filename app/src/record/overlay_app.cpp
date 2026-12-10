// Overlays in the app (#1272): which set a recording or a stream uses, the engine made for it, and the values the app feeds it.
// Compiled only outside the Mac App Store edition (record/ is not in that executable).
#include <algorithm>
#include <new>
#include <cstdio>
#include <cstdlib>

#include "app.h"
#include "debug/debug_core.h"
#include "record/ffmpeg_args.h"
#include "record/overlay_engine.h"
#include "record/record_ui_state.h"
#include "record/stream_args.h"

namespace vj {

std::string App::effectiveOverlayName() const
{
    const std::string n = recCliOverlay_.empty() ? recOverlayName_ : recCliOverlay_;
    return n == "none" ? std::string() : n;
}

rec::OverlayStore& App::overlayStore()
{
    RecordUiState& u = recUi();
    if (!u.overlays) u.overlays = std::make_unique<rec::OverlayStore>(paths.root + "recording-overlays.ini");
    else u.overlays->reload();   // another copy of the app, or a text editor, may have changed it
    return *u.overlays;
}

bool App::makeOverlay(bool forStream, unsigned baseW, unsigned baseH, std::shared_ptr<rec::FrameOverlay>& out, std::string& err)
{
    out.reset();
    overlayValues_.reset();
    overlayEngine_.reset();
    overlayNotes_.clear();
    overlayReported_.clear();
    const std::string name = effectiveOverlayName();
    if (name.empty()) return true;
    const bool fromFlag = !recCliOverlay_.empty();
    rec::OverlayStore& st = overlayStore();
    const rec::OverlaySet* set = st.find(name);
    if (!set) {
        const std::string what = "There is no overlay set named \"" + name + "\" in " + paths.root + "recording-overlays.ini.";
        if (fromFlag) {
            err = what;   // asked for by name on the command line: say so rather than record without it
            return false;
        }
        overlayNotes_.push_back(what + " Recording without overlays.");
        overlayReported_ = overlayNotes_;
        if (headless_ && !windowedRecording()) reportOverlayNotes(overlayNotes_);
        return true;
    }
    rec::EngineConfig cfg;
    cfg.set = *set;
    cfg.values = std::make_shared<rec::OverlayValues>();
    // The whole-step upscale the encoder would have applied to this picture: the writer does it now, so the overlay is drawn at output size.
    // (A preset that scales smoothly keeps its nearest-neighbour step while an overlay is on: the note below says so.)
    unsigned k = 1;
#if VJ_RECORD_FFMPEG
    if (forStream) {
        const rec::StreamSettings s = effectiveStreamSettings();
        cfg.scaleRule = [s](unsigned w, unsigned h) {
            rec::Format f;
            f.width = w;
            f.height = h;
            return rec::streamScale(s, f);
        };
    } else
#endif
    {
        // (neutralScale is presetScale's rule without ffmpeg's code: the same number for the ffmpeg and the OS backend, in every edition)
        const rec::Preset p = recordPreset_;
        const rec::NeutralPreset n = rec::describePreset(p);
        cfg.scaleRule = [n](unsigned, unsigned h) { return rec::neutralScale(n, h); };
        if (p.scaleSmooth && rec::neutralScale(n, 240) > 1)
            overlayNotes_.push_back(rec::overlaySmoothNote(p.name));
    }
    overlayValues_ = cfg.values;
    publishOverlayValues(true);
    std::shared_ptr<rec::OverlayEngine> eng;
    try {
        eng = std::make_shared<rec::OverlayEngine>(std::move(cfg));
        for (const std::string& n : eng->prepare()) overlayNotes_.push_back(n);
        for (const std::string& w : rec::overlayWarnings(eng->set())) overlayNotes_.push_back(w);
        // Everything the first picture needs is made now, on this thread, not on the writer's.
        {
            const unsigned w0 = baseW ? baseW : 352, h0 = baseH ? baseH : 240;
            k = std::max(1u, eng->scaleFor(w0, h0));   // (the writer scales a shader picture by the same whole step before compositing)
            eng->warm(w0 * k, h0 * k);
        }
    } catch (const std::bad_alloc&) {
        // Loading the images and fonts took more memory than there is: the recording or stream starts without the overlay, and says so.
        eng.reset();
        overlayValues_.reset();
        overlayNotes_.push_back("Not enough memory to prepare the overlay. Recording without it.");
        overlayReported_ = overlayNotes_;
        if (headless_ && !windowedRecording()) reportOverlayNotes(overlayNotes_);
        return true;
    }
    for (const std::string& n : eng->problems())
        if (std::find(overlayNotes_.begin(), overlayNotes_.end(), n) == overlayNotes_.end()) overlayNotes_.push_back(n);
    overlayReported_ = overlayNotes_;
    if (headless_ && !windowedRecording()) reportOverlayNotes(overlayNotes_);
    overlayEngine_ = eng;
    out = eng;
    return true;
}

void App::reportOverlayNotes(const std::vector<std::string>& notes)
{
    if (notes.empty()) return;
    if (headless_) {
        for (const std::string& n : notes) std::fprintf(stderr, "overlay: %s\n", n.c_str());
    } else {
        toast(rec::overlayToastText(notes), 7.0, 2);
    }
}

// New problems of the live overlay: what failed while drawing, the watched file's state, an overlay the writer had to drop.
void App::pollOverlayProblems(bool finalSweep)
{
    if (!overlayEngine_) return;
    const double t = now();
    if (!finalSweep && t - overlayPolledAt_ < 0.5) return;
    overlayPolledAt_ = t;
    std::vector<std::string> cur = overlayEngine_->problems();
    const std::string ws = overlayEngine_->watcherStatus();
    if (!ws.empty()) cur.push_back("The watched file: " + ws);
    if (recorder.overlayDropped()) cur.push_back("The overlay stopped (not enough memory) and was dropped; the recording goes on without it.");
    std::vector<std::string> fresh;
    for (const std::string& n : cur)
        if (std::find(overlayReported_.begin(), overlayReported_.end(), n) == overlayReported_.end()) {
            overlayReported_.push_back(n);
            fresh.push_back(n);
        }
    reportOverlayNotes(fresh);
}

void App::publishOverlayValues(bool force)
{
    if (!overlayValues_) return;
    const double t = now();
    if (!force && t - overlayPublishedAt_ < 0.1) return;
    overlayPublishedAt_ = t;
    rec::OverlayValues& v = *overlayValues_;
    char buf[64];
    const double nominal = host.fps() > 1.0 ? host.fps() : 60.0;
    const double fps = fpsShown_ > 0 ? double(fpsShown_) : nominal;
    std::snprintf(buf, sizeof buf, "%.1f", fps);
    v.setApp("fps", buf);
    std::snprintf(buf, sizeof buf, "%d", int(fps / nominal * 100.0 + 0.5));
    v.setApp("speed", buf);
    const GameIdentity& g = cheats.game();
    v.setApp("title", !g.title.empty() ? g.title : !host.contentName().empty() ? host.contentName() : g.fileStem);
    if (g.crc) {
        std::snprintf(buf, sizeof buf, "%08X", (unsigned)g.crc);
        v.setApp("crc", buf);
    } else {
        v.setApp("crc", "");
    }
    if (debug.halted()) {
        v.setApp("debug.state", "halted");
        v.setApp("debug.target", dbgTargetName(debug.haltedTarget()));
        std::snprintf(buf, sizeof buf, "$%06X", debug.haltedPc());
        v.setApp("debug.pc", buf);
    } else {
        v.setApp("debug.state", "running");
        v.setApp("debug.target", "");
        v.setApp("debug.pc", "");
    }
}

}  // namespace vj
