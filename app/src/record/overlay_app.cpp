// Overlays in the app (#1272): which set a recording or a stream uses, the engine made for it, and the values the app feeds it.
// Compiled only outside the Mac App Store edition (record/ is not in that executable).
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

bool App::makeOverlay(bool forStream, std::shared_ptr<rec::FrameOverlay>& out, std::string& err)
{
    out.reset();
    overlayValues_.reset();
    overlayNotes_.clear();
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
        return true;
    }
    rec::EngineConfig cfg;
    cfg.set = *set;
    cfg.values = std::make_shared<rec::OverlayValues>();
    // The whole-step upscale the encoder would have applied to this picture: the writer does it now, so the overlay is drawn at output size.
    if (forStream) {
        const rec::StreamSettings s = effectiveStreamSettings();
        cfg.scaleRule = [s](unsigned w, unsigned h) {
            rec::Format f;
            f.width = w;
            f.height = h;
            return rec::streamScale(s, f);
        };
    } else {
        const rec::Preset p = recordPreset_;
        cfg.scaleRule = [p](unsigned, unsigned h) { return rec::presetScale(p, h); };
    }
    overlayValues_ = cfg.values;
    publishOverlayValues(true);
    auto eng = std::make_shared<rec::OverlayEngine>(std::move(cfg));
    for (const std::string& n : eng->prepare()) overlayNotes_.push_back(n);
    for (const std::string& w : rec::overlayWarnings(eng->set())) overlayNotes_.push_back(w);
    if (headless_)
        for (const std::string& n : overlayNotes_) std::fprintf(stderr, "overlay: %s\n", n.c_str());
    out = eng;
    return true;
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
