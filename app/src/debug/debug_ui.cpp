// The Tools menu, the "halted" bar and the hook every debug tool window draws through.  The logic lives
// in DebugSession (debug_session.*), which has no ImGui and is unit-tested against the mock core.
#include "platform/file_access.h"

#include "app.h"
#include "blitter_ui.h"
#include "bus_timeline_ui.h"
#include "cpu_ui.h"
#include "memory_ui.h"
#include "op_ui.h"
#include "scanner_ui.h"
#include "scope_ui.h"
#include "symbols_ui.h"
#include "texture_ui.h"
#include "ui_util.h"
#include "imgui.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

namespace vj {

namespace {

// Tools > Dump hardware state: the core's hw_dump as JSON, taken on the debug lane (at the next frame boundary, or
// inside a halt), written to <data>/debug/<game>_hw_frame<N>.json.  Read-only in the core: the game runs on unchanged.
void dumpHardwareState(App& app) {
    DebugSession& d = app.debug;
    std::string json;
    unsigned frame = 0;
    bool ok = false;
    d.callCore([&] {
        ok = d.core().hwDump(VJ_DBG_HWDUMP_JSON, json);
        frame = d.core().frameNumber();
    });
    if (!ok) {
        app.toast("Hardware dump: no game loaded", 3.0, 2);
        return;
    }
    const std::string dir = app.paths.root + "debug/";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string game = app.host.contentName().empty() ? "vj" : app.host.contentName();
    char tail[48];
    std::snprintf(tail, sizeof tail, "_hw_frame%u.json", frame);
    const std::string path = dir + game + tail;
    if (writeFileAtomic(path, json.data(), json.size()))
        app.toast("Hardware state saved to " + path, 4.0);
    else
        app.toast("Hardware dump: could not write " + path, 4.0, 2);
}

// The dialog's userdata is the Symbols window's ticket: an answer that arrives after another game came in is dropped.
void SDLCALL symbolFilePicked(void* ticket, const char* const* files, int) {
    if (files && files[0]) symbolsToolFilePicked(files[0], reinterpret_cast<uintptr_t>(ticket));
}

void SDLCALL listingFilePicked(void* ticket, const char* const* files, int) {
    if (files && files[0]) symbolsToolListingPicked(files[0], reinterpret_cast<uintptr_t>(ticket));
}

}  // namespace

void drawToolsMenu(App& app) {
    DebugSession& d = app.debug;
    const bool halted = d.halted();
    // "###tools" keeps the menu's identity (and its open state) when the label changes while halted.
    if (!ImGui::BeginMenu(halted ? "Tools - HALTED###tools" : "Tools###tools")) return;
    const bool on = d.enabled();
    if (!on) {
        ImGui::TextDisabled("%s", d.disabledReason().c_str());
        ImGui::Separator();
    }
    for (const DebugTool& t : d.tools()) {
        const bool avail = d.toolAvailable(t);
        const bool open = t.isOpen && t.isOpen();
        if (ImGui::MenuItem(t.label.c_str(), t.shortcut.empty() ? nullptr : t.shortcut.c_str(), open, avail) && t.toggle)
            t.toggle();
        if (on && !t.toggle && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Not available yet");
        else if (on && t.toggle && t.needsHalt && !halted && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Break into the game first (F9)");
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Dump hardware state", nullptr, false, on && d.core().hwDumpSupported())) dumpHardwareState(app);
    if (on && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Writes TOM, the display list, blitter, JERRY, interrupts, GPU, DSP and 68000 state\n"
                          "as JSON to the debug folder (docs/hw-state-dump.md)");
    ImGui::Separator();
    if (halted) {
        if (ImGui::MenuItem("Continue", "F9")) d.resume();
        if (ImGui::MenuItem("Step", "F10")) d.step();
    } else {
        const bool canBreak = on;
        if (ImGui::MenuItem("Break", "F9", false, canBreak)) d.breakNow();
    }
    if (ImGui::MenuItem("Detach debugger", nullptr, false, d.attached())) d.detach();
    // The developer loop (dev_workflow.cpp).  Settings, not actions: they can be chosen before any game is loaded.
    ImGui::Separator();
    const bool hardcore = d.hardcore();
    if (ImGui::MenuItem("Break at start", nullptr, app.breakAtBoot, !hardcore)) app.setBreakAtBoot(!app.breakAtBoot);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", hardcore ? "Off while RetroAchievements hardcore mode is on"
                                         : "Every game starts halted at its first instruction (a Reset too):\nset breakpoints, then Continue (F9)");
    if (ImGui::MenuItem("Reload when the file changes", nullptr, app.reloadOnChange)) app.setReloadOnChange(!app.reloadOnChange);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Loads the program again when its file is rewritten (a rebuild).\nBreakpoints follow their symbols to the new build");
    ImGui::EndMenu();
}

// "68000 at $802000  main+$12", or for a watchpoint "68000 touched $004000  score" (that halt's address is the watched
// one; the CPU debugger has the program counter).  The name comes from the symbols, when some are loaded.
std::string debugHaltText(DebugSession& d) {
    char buf[96];
    const bool watch = d.haltReason() == VJ_DBG_STOP_WATCHPOINT;
    std::snprintf(buf, sizeof buf, watch ? "%s touched $%06X" : "%s at $%06X", dbgTargetName(d.haltedTarget()), d.haltedPc());
    std::string text = buf;
    if (!d.symbols().stale() && !d.symbols().empty()) {   // never read a file from here: only what a window already loaded
        const std::string name = d.symbols().describe(d.haltedPc());
        if (!name.empty()) text += "  " + name;
    }
    return text;
}

void drawDebugOverlay(App& app, float areaX, float areaY) {
    DebugSession& d = app.debug;
    if (!d.halted()) return;
    ImGui::SetNextWindowPos(ImVec2(areaX + 10, areaY + 10), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.85f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##debug_halt_bar", nullptr, flags)) {
        ImGui::TextColored(ui::vec4(ui::pal().warning), d.haltByGdb() ? "HALTED by gdb" : "HALTED");
        ImGui::SameLine();
        ImGui::TextUnformatted(debugHaltText(d).c_str());
        const char* why = dbgReasonName(d.haltReason());
        if (*why && d.haltReason() != VJ_DBG_STOP_WATCHPOINT) {   // (the watchpoint's text says so itself)
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", why);
        }
        if (ImGui::Button("Continue  F9")) d.resume();
        ImGui::SameLine();
        if (ImGui::Button("Step  F10")) d.step();
        ImGui::SameLine();
        if (ImGui::Button("Detach")) d.detach();
        ImGui::TextDisabled("Settings and cheats apply after Continue");   // frame-lane commands wait for the core to run
    }
    ImGui::End();
}

void drawDebugWindows(App& app) { app.debug.drawTools(); }

// One provider per tool file: `registerTools` puts the Tools-menu entry in place of the greyed placeholder (and
// hooks the forced-close path), `draw` runs once per UI frame -- also during a halt -- and the window checks its
// own open state.  Nothing else in the app calls a tool's draw function.
void addDebugTools(App& app) {
    DebugSession& d = app.debug;
    d.addProvider({[](DebugSession& s) { registerMemoryTools(s); },     // Memory viewer + Palette (CLUT)
                   [&app](DebugSession& s) {
                       BitmapUiContext ctx;
                       ctx.createTexture = &VideoOut::createTextureRGBA;
                       ctx.destroyTexture = &VideoOut::destroyTexture;
                       ctx.openObject = [&s](const OpObject& obj, const OpRenderOptions& opt) {
                           showObjectPreview(s, obj, opt);
                       };
                       ctx.exportDir = app.paths.root + "debug/";
                       drawMemoryTools(s, &app.cheats, ctx);
                   }});
    d.addProvider({[](DebugSession& s) { registerScannerTool(s); },
                   [&app](DebugSession& s) { drawScanner(s, app.cheats, app.host); }});
    d.addProvider({[](DebugSession& s) { registerObjectsTool(s); },
                   [&app](DebugSession&) { drawObjectsTool(app); }});
    d.addProvider({[](DebugSession& s) { blitterToolInit(s); },
                   [](DebugSession&) { blitterToolDraw(); }});
    d.addProvider({[](DebugSession& s) { busTimelineToolInit(s); },
                   [&app](DebugSession&) { busTimelineToolDraw(app.host); }});
    // The Textures window reads paths.instance (settled by now) and opens file dialogs on the main window.
    d.addProvider({[&app](DebugSession& s) { textureToolInit(s, app.host, app.paths, [&app] { return app.window(); }); },
                   [](DebugSession&) { textureToolDraw(); }});
    // The scope chains onto host.onAudio, so App must have wired that callback before this call.
    d.addProvider({[&app](DebugSession& s) { scopeToolInit(s, app.host); },
                   [](DebugSession&) { scopeToolDraw(); }});
    d.addProvider({registerCpuTools, drawCpuTools});                    // CPU debugger: 68000 / GPU / DSP
    d.addProvider({[&app](DebugSession& s) {
                       SymbolsUiContext ctx;
                       ctx.contentPath = [&app] { return app.host.contentPath(); };
                       ctx.pickFile = [&app](uintptr_t ticket) {
                           static const SDL_DialogFileFilter flt[3] = {
                               {"Jaguar executables", "cof;abs"}, {"Symbol lists", "sym;txt"}, {"All files", "*"}};
                           vj::files::openFile(symbolFilePicked, reinterpret_cast<void*>(ticket), app.window(), flt, 3,
                                               nullptr, false);
                       };
                       ctx.pickListing = [&app](uintptr_t ticket) {
                           static const SDL_DialogFileFilter flt[2] = {{"rmac listings", "prn;lst"}, {"All files", "*"}};
                           vj::files::openFile(listingFilePicked, reinterpret_cast<void*>(ticket), app.window(), flt, 2,
                                               nullptr, false);
                       };
                       ctx.showCpu = [&s](int target, unsigned addr) { showCpuAt(s, target, addr); };
                       ctx.showMemory = [&s](unsigned addr) { showMemoryAt(s, addr); };
                       registerSymbolsTool(s, ctx);
                   },
                   drawSymbolsTool});
}

void shutdownDebugTools() {
    textureToolShutdown();
    releaseObjectsTextures();
    releaseBitmap();
}

bool openDebugWindow(DebugSession& session, const std::string& name) {
    if (name == "bitmap") { showMemoryBitmapAt(session, 0); return true; }
    const std::string id = name == "palette" ? "clut" : name;
    DebugTool* t = session.findTool(id);
    if (!t || !t->toggle) return false;
    if (!(t->isOpen && t->isOpen())) t->toggle();
    return true;
}

}  // namespace vj
