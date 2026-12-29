// The application object: owns the window, GL context, ImGui, the libretro
// host and the audio/video/input services, and runs the main loop.  The same
// object runs headless (no window, no GL, no ImGui) for the smoke tests.
#pragma once

#include "ips.h"
#include <SDL3/SDL.h>

#include <cstdint>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "achievements.h"
#include "audio.h"
#include "busy_overlay.h"
#include "busy_status.h"
#include "bios.h"
#include "cheat_store.h"
#include "cheats.h"
#include "config.h"
#include "content_server_browser.h"
#include "core_host.h"
#include "debug/debug_session.h"
#include "debug/file_watch.h"
#include "display_lock.h"
#include "desktop_nav_app.h"
#include "fonts.h"
#include "fullscreen_menu.h"
#include "discord_presence.h"
#ifdef VJ_HAVE_NEURO
#include "neuro/neuro_agent.h"
#include "neuro/neuro_watch.h"
#endif
#include "emu_thread.h"
#include "frame_exchange.h"
#include "input_snapshot.h"
#include "input.h"
#include "instance.h"
#include "late_latch.h"
#include "latch_waker.h"
#include "library_service.h"
#include "netplay.h"
#include "pacing.h"
#include "paths.h"
#include "perf.h"
#include "perf_trace.h"
#include "stall_probe.h"
#include "swap_guard.h"
#include "platform/commands.h"
#include <set>
#include "record/backend_select.h"
#include "record/ffmpeg_probe.h"    // (types only: the Store edition links none of ffmpeg's code)
#include "record/record_edition.h"
#include "record/overlay_engine.h"
#include "record/overlay_store.h"
#include "record/record_flow.h"
#include "record/record_hotkeys.h"
#include "record/record_presets.h"
#include "record/recorder.h"
#include "record/shader_capture.h"
#include "record/stream_config.h"
#include "record/stream_status.h"
#include "theme_custom.h"
#include "tv/tv_mode.h"
#include "video.h"

struct ImDrawList;   // (imgui.h)

namespace vj {

struct RecordUiState;   // record/record_ui.cpp
#if VJ_RECORD_FFMPEG
struct ExportUi;        // record/export_ui.cpp
#endif

namespace tv {
class AppHost;
class Shell;
}  // namespace tv

struct CliArgs {
    std::vector<std::string> content;
    std::string dataDir;
    std::vector<std::pair<std::string, std::string>> options;
    bool headless = false;
    bool fullscreen = false;
    bool noContent = false;         // boot the console with no cartridge: the CD BIOS (or --boot-bios)
    std::string bootBios;           // --boot-bios cart|cd: which BIOS a no-content boot enters ("" = cd)
    std::string cartBios, cdBios;   // --cart-bios / --cd-bios FILE: use this BIOS file for this run (not saved)
    std::vector<std::string> expectBios;   // headless: "cart:builtin|system|file" / "cd:..." must be what the core staged
    bool verbose = false;
    std::string screenshot;         // dev: save the window's pixels to this PNG after --screenshot-frame frames, then exit
    unsigned screenshotFrame = 120;
    unsigned screenshotEmuFrames = 0;   // dev: ... and not before the core has shown this many frames (--screenshot-emu-frames; 0 = UI frames only)
    // ---- the debugger from the command line (docs/app-debug-tools.md, "Homebrew workflow") ----
    bool breakAtBoot = false;       // --break-at-boot: halt at the 68000's first instruction (this run; the setting is Tools > Break at start)
    bool reloadOnChange = false;    // --reload-on-change: load the program again whenever its file is rewritten (this run)
    std::vector<std::string> breaks;   // --break [68k:|gpu:|dsp:]ADDRESS|SYMBOL[+OFFSET], repeatable: set before the first instruction
    std::string watch;              // --watch ADDRESS|SYMBOL[:LENGTH][:r|w|rw]: the memory watchpoint
    std::string symbols;            // --symbols FILE: a .cof / .abs / .sym to take names from (instead of the content or its sidecar)
    std::string listing;            // --listing FILE: an rmac listing (rmac -l) for source lines in the CPU debugger
    std::string showWindow;         // dev: open a window at start: settings[-video|-input|-audio|-storage|-interface][:FILTER], states, about, cheats, library, login, achievements, keypad
    std::string theme;              // --theme system|dark|light: the colour theme for this run (not saved); "" = the saved choice
    std::string shader;             // --shader NAME|FILE|off: the shader preset for this run (not saved); "" = the setting (#1154)
    float uiScale = 0;              // dev: force the UI scale (0 = the display's); stands in for a HiDPI display
    std::string font, fontThen;     // dev: --font SPEC (override ui.font.* for this run), --font-then SPEC (switch to it live after 60 frames)
    unsigned pixelDensity = 0;      // dev: --pixel-density N: lay out in points but render N pixels per point (a Retina display on a 1x or offscreen window), for screenshots
    bool lowDpi = false;            // dev: no high-pixel-density window (a 1x framebuffer even on a Retina Mac): screenshots of a 1x display
#ifdef VJ_HAVE_NEURO
    std::string neuroUrl;           // --neuro URL: connect to this Neuro API server for this run (not saved)
#endif
    bool stateRoundtrip = false;    // headless: save a state, run on, load it, run on again; both runs must hash alike
    std::string discSwap;           // headless: add this CD image to the loaded disc's list, swap to it and back (File > Disc)
    std::string discInsert;         // headless: put this CD image in the empty tray of a no-content CD BIOS boot (#646)
    unsigned expectDiscs = 0;       // headless: the disc list must hold N images (an .m3u's discs); the last is then inserted
    bool allowBlank = false;        // headless: a blank final frame is not a failure (synthetic discs)
    unsigned frames = 300;          // headless frames per content
    std::string expectHash;         // headless: expected hash of the FIRST content
    std::string dumpFrame;          // headless: write the final frame of each game as PNG (<path>.N.png)
    // video recording (#1261)
    std::string record;                                // --record FILE: record each game to FILE ("" = off)
    std::string recordPreset = "Share (H.264 MP4)";    // --record-preset NAME: a built-in preset
    std::string recordBackend;                         // --record-backend auto|ffmpeg|os|null ("" = the record.backend setting)
    std::string recordSource = "game";                 // --record-source game|shader
    std::string recordOverlay;                         // --record-overlay NAME|none: an overlay set from recording-overlays.ini (#1272; streaming uses it too)
    std::string stream;                                // --stream URL: stream each game to URL (no key in it; VJ_STREAM_KEY or the stored key)
    std::string recordUiTest;                          // dev, headless: --record-ui-test DIR drives the windowed recording path (menu / F12 code) into DIR
    bool recordPresetGiven = false, recordSourceGiven = false, recordOverlayGiven = false;   // the flag was on the command line: it overrides the setting for this run
    // batch export (#1273): --export FILE re-encodes existing recordings with presets, headless, no game
    std::vector<std::string> exportFiles, exportPresets;   // --export FILE / --export-preset NAME (repeatable)
    std::string exportDir;                                   // --export-dir DIR ("" = beside each input)
    std::vector<std::string> exportShaders;                  // --export-shader NAME (repeatable, #1274): needs a window, which --export otherwise does without
    std::string exportShaderSize;                            // --export-shader-size N: "4x" or "1080" ("" = 4x)
    // cheats (#835): the command-line twins of the Cheats window, used by the headless tests
    std::string cheatsDir;                    // extra folder of .cht files
    std::string cheatSet;                     // select this cheat set (file stem) for the game
    std::vector<std::string> cheatOn;         // turn on these database cheats (description, id or position)
    std::vector<std::string> cheatOnceCodes;  // one-shot RAM writes, never persisted
    std::vector<std::string> cheatCodes;      // add these manual codes
    bool cheatsCommunityInstall = false;      // headless: fetch the community cheat store and install the loaded cartridge's pack (#1071)
    std::vector<std::pair<uint32_t, uint8_t>> expectRam;   // headless: main-RAM bytes that must hold at the end
    bool dumpNativeMenu = false;    // dev: print and check the real macOS menu tree, then exit (77 = no native menu here)
    bool printControls = false;     // headless: print Player 1's controls cheat sheet (devices_ui.h)
    int expectControls = -1;        // headless: 1 = the controls overlay must be showing after load, 0 = hidden
    bool tv = false;                // --tv: start with TV mode on (a no-op when the setting is Off; not remembered)
    std::string tvTestScript;       // replay this script of key / pad / focus events against the TV menu (tv_script.cpp); headless it replaces the run, windowed it runs between frames
    bool showHelp = false;
    bool showVersion = false;
    unsigned perfFrames = 0;        // dev: profile this many UI frames (after a warm-up), print the phase costs, exit
    bool perfGpu = false;           // dev: glFinish around the shader chain / UI so the numbers include GPU time
    unsigned perfShaderW = 0, perfShaderH = 0;   // dev: run the shader chain at this output size (4K cost on a 1080p display)
    bool perfNoReuse = false;       // dev: disable the shader output reuse (before/after comparison)
    bool perfPause = false;         // dev: pause after loading (idle-cost profile)
    bool perfHalt = false;          // dev: with --perf-frames, F9's break at UI iteration warmup+120, tools re-opened at +240, continue at +420 (G1 gate)
    int emuThread = -1;             // --emu-thread on|off: the emulation on its own thread for this run (-1 = the setting; headless: off)
    bool perfInput = false;         // dev: with --perf-frames, inject a key event every 30 iterations (input-latency column)
    int lateLatch = -1;             // dev: --late-latch on|off, threaded + vsync only (default on; #967 measurement)
    int paceSteer = -1;             // dev: --pace-steer on|off, threaded + vsync only (default on; #967 evenness)
    int pacing = -1;                // dev: --pacing jaguar|display, Video > Frame pacing for this run (not saved; #1038)
    int emuWake = -1;               // dev: --emu-wake precise|plain, the emulation thread's wake-ups (default precise)
    int emuPriority = -1;           // dev: --emu-priority realtime|normal, the emulation thread's scheduling class (-1 = platform default)
    int latchWake = -1;             // dev: --latch-wake timer|plain, how the UI thread's timed event waits end (default timer; #1026)
    // RetroAchievements (#836): the headless test hooks.  There is no way to sign in
    // headless; the only server is the canned-JSON mock, so a test can never reach
    // (or authenticate against) the real service.
    std::string raMock;                              // directory of <api>.json canned replies
    bool raHardcore = false;                         // run the mock session in hardcore
    std::vector<std::pair<unsigned, std::string>> raPokes;   // FRAME:CODE -> core cheat switched on at FRAME
    std::vector<unsigned> raExpectUnlock;            // achievement ids that must fire
    std::vector<unsigned> raExpectNoUnlock;          // ... and ids that must not
    std::vector<std::string> raExpectRequests;       // API names ("awardachievement") that must have been sent
    std::string raExpectHash;                        // the game hash the client must have asked about
    bool raExpectLoadError = false;                  // the game must NOT be identified
    bool raExpectHardcore = false;                   // hardcore active + state load refused
    bool raExpectSoftcore = false;                   // softcore: save + load state work, progress sidecar written
    unsigned raLoginAt = 0;                          // delay the mock sign-in to this frame (a late sign-in)
    std::vector<std::pair<unsigned, std::string>> raSteps;   // FRAME:ACTION (hardcore:on|off, signout, poke:A=V, expect:A=V)
    std::vector<std::string> raExpectNotice;         // a player-facing notice containing this text must have been shown
    int raExpectReset = -1;                          // exact number of clean-start restarts (-1 = don't check)
    bool raExpectBlocked = false;                    // hardcore wanted, but a disallowed core option must keep it off
    NetplayCli netplay;                              // --netplay*: the command-line twin of the Netplay window
};

struct Osd {
    std::string text;
    double born = 0;
    double life = 3;
    int level = 1;
};

struct SlotThumb {
    unsigned tex = 0;
    int w = 0, h = 0;
    SDL_Time mtime = 0;
};

// Set by the SIGINT / SIGTERM handlers (App::initSdl, headless runs only): the headless loops and the halt pump read it
// through App::quitRequested() / abortHalt, so a signal ends a run that a gdb client still holds halted.  Defined in app.cpp.
extern std::atomic<bool> g_signalQuit;

class App {
public:
    App();
    ~App();
    int run(const CliArgs& args);   // returns the process exit code

    // ---- services (public: the UI drives them) -------------------------------
    std::string graphicsStartupError; // nonempty only when window/context/UI initialization fails
    Paths paths;
    Config cfg;
    CoreHost& host;
    AudioOut audio;
    VideoOut video;
    InputManager input;
    // Which Jaguar ports hold the Pro Controller (applyPortDevices, UI thread); host.optionLock turns it into
    // virtualjaguar_pN_device = pad_pro (devices.h lockedCoreOptionFor) on the emulation thread: atomic.
    std::array<std::atomic<bool>, 2> proPorts{{false, false}};
    LibraryService library;   // optional game library (#838); idle until start()ed
    ContentServerBrowser contentServers;
    Achievements ach;   // RetroAchievements (#836)
    Perf perf;          // dev: --perf-frames
    Netplay netplay{host};   // link-cable play over the network
    DebugSession debug;      // the core's debug interface: Tools menu, halt pump, breakpoints (debug/debug_session.h)
    // ---- the emulation thread (#967; docs/app-emulation-thread-design.md) ------------------------------------
    // What a slow open / close / switch / save is doing right now (the busy frame shows it; the log keeps the timings).
    BusyStatus busy;
    EmuThread emu;              // inline (no thread) unless this run turned it on (emuThreadThisRun)
    FrameExchange frames;       // finished frames, emulation thread -> UI thread
    InputSnapshot inputSnap;    // the newest input, UI thread -> the core's poll
    bool threaded() const { return emu.threaded(); }
    // The aspect to draw the picture with: the frame on screen's own when threaded (a frame and its aspect travel
    // together through FrameExchange), the core's current one inline.
    float pictureAspect() const { return threaded() ? shownAspect_ : host.aspect(); }
    // The core is parked at a debugger breakpoint (it then runs the UI from inside retro_run; inline mode only).  This
    // is what every "may the UI re-enter the core?" check asks: CoreHost::inFrame() is the core's own view, and when
    // threaded it is true for the whole of every frame.
    bool haltedNow() const { return debug.halted(); }
    // ---- calling into the emulation thread from the UI (#967 phase 3b) ---------------------------------------
    // A frame-lane call waits for a frame boundary, and a halted core never reaches one.  Every UI-thread call passes a
    // give-up (EmuThread::call): "not now", R(), as soon as the core is halted.  `emuCall` is the default; open / close /
    // reset / disc swaps release the halt first (`releaseForCall`: CONTINUE, host and breakpoint list kept, the list
    // re-armed after -- docs/app-debug-tools.md "One rule for leaving a halt") and proceed; save / load state and boot refuse.
    // RetroAchievements replies ride the debug lane instead (Achievements::coreCall).
    static constexpr const char* kHaltedToast = "The debugger has the game halted - resume it first (F9)";
    std::function<bool()> haltGiveUp() const {
        return [this] { return debug.core().halt().halted; };
    }
    // Threaded and halted: releases the halt (DebugSession::releaseHalt) and returns a predicate that turns true only if
    // the core halts AGAIN after that release (DebugCore::releaseSerial), so the call that follows waits out the resume
    // -- and the release of a step's re-halt (#1081 M5).  Otherwise haltGiveUp().
    std::function<bool()> releaseForCall();
    // releaseForCall(), then `fn` on the emulation thread at the frame boundary, then the breakpoint list re-armed --
    // inside the call, before the first frame after it (a breakpoint on boot code fires after a Reset), or from here when
    // the call gave up.  Returns whether fn ran (false: the core halted again first; gdb holds it).  Reset and the disc commands.
    template <class F>
    bool callReleased(F&& fn) {
        const std::function<bool()> giveUp = releaseForCall();
        bool ran = false;
        emu.call(
            [&] {
                ran = true;
                fn();
                debug.rearmBreakpoints();
            },
            giveUp);
        debug.rearmBreakpoints();   // a no-op when the lambda did it (and inline, where nothing was disarmed)
        return ran;
    }
    template <class F>
    auto emuCall(F&& fn) -> decltype(fn()) {
        return emu.call(std::forward<F>(fn), haltGiveUp());
    }
    // ---- the GDB stub (#967 phase 3b) --------------------------------------------------------------------------
    // Whenever virtualjaguar_gdb_stub is enabled the app keeps a silent debugger host attached on the emulation thread
    // (at the end of every load, and again after any frame it is missing -- a user Detach drops it), so a gdb halt is
    // always seen: the halt bar shows it, calls give up, quitting resumes the core (the host stays attached).  RetroAchievements hardcore locks the stub
    // to "disabled" at the next load (syncHardcoreLock, UI thread); a hardcore flip with the stub open reloads the game.
    void attachGdbHostOnCore();      // emulation thread (inline: the UI thread between frames)
    // ---- the developer loop (dev_workflow.cpp; docs/app-debug-tools.md, "Homebrew workflow") ---------------------
    // Break at start: every load and every Reset halts at the 68000's first instruction, with the breakpoints already
    // armed -- set them, then Continue.  Reload when the file changes: a rebuild of the loaded program is picked up by
    // itself.  Both are off in RetroAchievements hardcore (the tools are).  Saved as debug.break_at_boot /
    // debug.reload_on_change; the command line switches them on for one run without saving.
    bool breakAtBoot = false;
    bool reloadOnChange = false;
    void setBreakAtBoot(bool on);      // the Tools menu: sets and saves
    void setReloadOnChange(bool on);
    // What the debugger wants from a load.  Planned on the UI thread before the load call (planDebugBoot), armed on the
    // emulation thread inside it, after the new core is up and before its first frame (armDebugBootOnCore), and adopted
    // on the UI thread after it (finishDebugBoot).
    struct DebugBoot {
        bool active = false;           // there is something to arm
        bool haltAtBoot = false;
        bool sameProgram = false;      // a reload of what is loaded: the list is kept and the tool windows stay open
        bool armed = false;            // armDebugBootOnCore attached and armed it
        bool reportListing = false;    // --listing: say what it holds once this game has loaded
        DebugCarry carry;              // the breakpoints and the watchpoint, already moved to the new build's symbols
        int moved = 0;                 // entries that followed their symbol to a new address
        std::vector<std::string> notes;   // command-line requests that could not be honoured
    };
    DebugBoot planDebugBoot(const std::string& path);
    void armDebugBootOnCore(DebugBoot& b);
    void finishDebugBoot(const DebugBoot& b, bool ok, const std::string& path);
    bool toolsAllowedNextGame() const;   // UI thread: not hardcore, now or at the next load
    void pollContentChange();          // UI thread, once per UI frame: the reload-on-change watch
    FileWatch contentWatch_;
    double nextWatchPoll_ = 0;
    bool reloadPending_ = false;       // the file changed while a reload was not possible (halted inline): do it when it is
    std::vector<std::string> devBreaks_;   // --break / --watch / --symbols, honoured at the first load
    std::string devWatch_;
    bool devSpecsPending_ = false;
    bool devListingPending_ = false;      // --listing: read and report it at the first load
    void syncHardcoreLock();         // UI thread: gdbLockedByHardcore_ = ach.hardcoreNextGame()
    bool gdbStubOpen() const { return gdbStubOn_.load(); }   // the stub was enabled and unlocked at the last load
    discord::Presence discordPresence;   // Discord Rich Presence (discord_app.cpp); idle without an application ID
    struct DiscordState {        // what discordTick() remembers between calls
        double lastTick = -1;
        long long appStartUnix = 0, gameStartUnix = 0;
        std::string artKey, artUrl;
        double artAt = 0;
    } discordState;
#ifdef VJ_HAVE_NEURO
    neuro::Agent neuro;              // the Neuro API client (neuro/neuro_app.cpp): an AI plays as Player 1
    std::string neuroCliUrl;         // --neuro URL: on for this run, whatever the config says
    neuro::AgentSettings neuroCfg;   // the config as of neuroCfgAt (re-read 4 times a second, not every UI frame)
    neuro::AgentPlayer agentPlayer_;   // the replica of Neuro's queue: emulation thread only (the input poll)
    neuro::WatchFeed neuroWatch;     // the profile's RAM watches as one DebugViews request (UI thread)
    double neuroCfgAt = -1e9;
    bool neuroCliOn() const { return !neuroCliUrl.empty(); }
#else
    bool neuroCliOn() const { return false; }   // a VJ_APP_NEURO=OFF build has no --neuro
#endif

    // ---- state ----------------------------------------------------------------
    bool paused = false;
    bool fastForward = false;
    bool quit = false;
    std::atomic<bool> gdbStubOn_{false};            // emulation thread at load: the core opened the GDB stub (enabled, not locked)
    std::atomic<bool> gdbLockedByHardcore_{false};  // wireHost's optionLock forces virtualjaguar_gdb_stub=disabled while set
    std::atomic<bool> quitting_{false};   // what DebugCore::abortHalt reads (the pump answers CONTINUE on its next iteration); `quit` stays the UI's flag
    bool fullscreen = false;
    bool menuPinned = true;
    bool fullscreenAutoHideMenu = false;   // ui.fullscreen_autohide_menu; preserves existing behavior by default
    ui::FullscreenMenu fullscreenMenu;
    bool menuBarDrawn = false;             // actual visibility this frame, for toast placement
    bool showInWindowMenu = false;    // macOS: also show the in-window menu bar under the native one (ui.menubar_in_window; F1 toggles)
    bool inWindowMenuBar() const;     // is an ImGui menu bar being drawn at all
    bool showSettings = false;
    bool showStates = false;
    bool showAbout = false;
    bool showCheats = false;
    fonts::Settings fontSettings;     // Settings > Interface > Font (ui.font.*); applied live through fonts_imgui.h
    bool homeLibrary = true;          // no game loaded: the game library is the home screen (ui.home_library)
    bool showNetplay = false;
    CheatManager cheats;
    Worker cheatNet;                  // the community cheat store's one background request at a time (cheats_core.cpp)
    CheatStore cheatStore;            // declared after cheatNet and cheats: stopped in shutdown() before either goes
    std::string devSelectTab;         // dev: --show-window settings-video etc. opens Settings on that tab ("Video", "Input", ...)
    float uiScaleOverride = 0;        // dev: --ui-scale
    unsigned simDensity_ = 0;         // dev: --pixel-density (0 / 1 = off)
    void simulateDensity();
    void logDensity();
    bool densityLogged_ = false;
    unsigned densityFrames_ = 0;
    bool lowDpi_ = false;             // dev: --low-dpi
    int stateSlot = 0;
    int resumeMode = 1;               // lib::ResumeMode: Off / Ask / Always, "Resume where I left off" (saves.resume)
    struct ResumeOffer {              // "Resume from <time>?" asked after a game booted (resumeMode == Ask)
        bool active = false;
        SDL_Time savedAt = 0;
        std::string game;
    } resumeOffer;
    void answerResume(bool resume, bool always);   // the prompt's buttons
    char optionFilter[64] = "";   // core-options search box
    std::vector<std::string> recents;

    // Video settings (persisted)
    PresentOptions present;
    bool vsync = true;
    // Video > Frame pacing (video.pacing): Match display = mode B (#1038, display_lock.h), emulation thread only.  Off =
    // Jaguar rate (mode A), the default.  Read live after every swap: no restart.
    bool pacingDisplay = false;
    std::string pacingStatus() const;   // Settings: what Frame pacing is doing right now
    int pacingFromCli_ = -1;            // --pacing: the value this run started with, never saved over the setting
    float volume = 1.0f;
    bool mute = false;
    float audioTargetMs = 64.0f;
    bool showFps = false;
    float uiScale_ = 1.0f;            // the scale the style was set up at (the display's content scale times ui.scale)
    std::string themeBeforePreview_;  // the choice to keep/restore while the theme editor previews an unsaved theme
    bool themePreviewing_ = false;
    bool tvHintShownThisRun_ = false; // the one-time TV mode hint (ui.tv_hint_shown) was shown, or tried, in this run
    unsigned toastCount_ = 0;         // toast() calls since start (the TV script counts them: osd_ is capped)
    bool tvFromCli_ = false;          // --tv was given: this run's TV state is not remembered (ui.tv_manual_on)
    std::string shaderCli_;           // --shader, resolved: "off" or a .slangp path; this run's choice, never written to config.ini
    std::string shaderCliErr_;        // --shader named a file that is not a usable preset: run() exits 2 with this
    bool shaderHintShownThisRun_ = false;   // the one-time build-default filter hint (shader.hint_shown) was shown in this run
    bool themeFromCli_ = false;       // --theme was given: this run's choice is not read from / written to config.ini (ui.theme)
    bool autosaveSram = true;
    bool closeToTray = false;  // ui.close_to_tray: hide the main window when a tray is active
    bool trayIcon = false;     // ui.tray: a tray / menu-bar icon (Settings > Interface)
    bool windowsOutside = false;   // ui.viewports: Settings / tool windows may become their own OS windows (viewports.h)
    bool keepAwake = true;     // ui.keep_awake: no screensaver / display sleep while a game runs
    // Settings > Interface > Emulation thread (ui.emu_thread, #967): -1 = never chosen, 0 off, 1 on.  Never chosen follows the
    // build channel (build_channel.h: nightly on; release and dev off); a stored choice always wins.
    int emuThreadPref = -1;
    bool emuThreadWanted() const;                                 // the choice, or the channel default when never chosen
    bool emuThreadThisRun() const { return emuThreadThisRun_; }   // decided once at start-up

    // ---- actions ----------------------------------------------------------------
    bool openContent(const std::string& path);
    // ---- video recording (#1261) ----
    rec::Recorder recorder{std::chrono::milliseconds(rec::kRecorderStopTimeoutMs)};
    void configureRecording(const CliArgs& a);   // --record*: remember the file, backend and preset for this run
    // Starts a session for the loaded game.  On the thread that runs the core, or while it cannot be inside a frame.
    bool startRecording(std::string& err);
    // The entry point for a recording of the shader's output (Source::Shader).  UI thread, windowed, a picture on screen,
    // `recordPath_` and the preset set.  Sizes the recording to the present rectangle, makes the GL objects, and starts
    // the Recorder on the core's thread.  False + err when it cannot.  The first picture reaches the Recorder within a
    // frame or two of the next present (record_app.cpp, "Where the first capture is guaranteed").
    bool startShaderRecording(std::string& err);
    void stopRecording();                        // UI thread; a no-op without a session.  Headless: prints "record: <detail>"
    void toggleRecordingPause();                 // UI thread; only while recording (the toggle key's twin: Shift+F12 unless rebound)
    const rec::HotKey& recordToggleKey() const { return recKeyToggle_; }   // F12 unless rebound (Settings > Recording)
    const rec::HotKey& recordPauseKey() const { return recKeyPause_; }     // Shift+F12 unless rebound
    bool recordingPauseShown() const;            // the Pause / Resume menu item says Resume: the pause was asked for (before the core applies it)
    bool recordingKeyHandled(const SDL_KeyboardEvent& k);   // handleHotkey: true when k is a recording key and was acted on
    // ---- streaming (#1275; src/record/stream_app.cpp, stream_ui.cpp): one session at a time, recording or streaming ----
    void toggleStreaming();                      // Start / Stop Streaming (File menu, the stream key): UI thread
    bool streamingLive() const;                  // the session now running is a stream
    const rec::HotKey& recordStreamKey() const { return recKeyStream_; }   // none unless the user chose one (Settings > Recording > Streaming)
    std::string streamIndicatorText() const;     // "LIVE 01:42", "RECONNECTING... 2/5"; "" when not streaming
    bool streamHeadlessStart(std::string& err);  // --stream: the core's thread starts the session (headless)
    bool streamHeadlessPace(unsigned framesDone, uint64_t t0);   // --stream, headless: holds the loop to real time; false = the stream has failed, stop the loop
    bool streamRequested() const { return !streamCliUrl_.empty(); }
    // ---- the windowed side (record_ui.cpp): menu, hotkeys, indicator, Settings > Recording ----
    // The state machine and which thread performs each transition are written at the top of record_ui.cpp.
    bool recordingAvailable() const;             // false in the Mac App Store build and in a headless run (except --record-ui-test)
    bool recordUiSelfTest(const CliArgs& a);     // --record-ui-test (headless): the windowed start / pause / stop paths, minus ImGui and GL
    void toggleRecording();                      // Start / Stop (F12, File menu): UI thread
    void showRecordingSettings(bool installPanel = false);   // Settings, Recording tab; installPanel scrolls to the ffmpeg help
    void recordingFrame();                       // once per UI frame while recordTick_: jobs, failures, the pending start, the finish
    bool recordTick_ = false;                    // anything for recordingFrame() to do (one predictable branch per frame when not)
    rec::Phase recordPhase() const { return recFlow_.phase(); }
    std::string recordIndicatorText() const;     // "" when nothing is going on
    void drawRecordingIndicator(ImDrawList* dl, float areaX, float areaY, float areaW);   // top right of the game area (the background list, like the FPS chip)
    void drawRecordingTab();                     // Settings > Recording
    void recordingShutdown();                    // app exit: cancel and join the helper threads (idempotent)
#if VJ_RECORD_FFMPEG
    // ---- batch export (#1273; export_ui.cpp, export_app.cpp): re-encode existing recordings, apart from the Recorder ----
    void showExportRecordings();                 // File > Export recordings...: open the window (UI thread)
    void drawExportWindow();                     // the ImGui window, while exportWindowOpen() (called from drawUi)
    bool exportWindowOpen() const { return exportOpen_; }
    bool exportBusy() const;                     // a job is queued or running (the window may be closed meanwhile)
    bool exportGlPending() const;                // a shader job's graphics objects are still to be let go of (exportFrame does it)
    void exportFrame();                          // once per UI frame while exportBusy() or just ended: the "finished" toast
    bool exportAcceptDrop(const std::string& path, float x, float y, SDL_WindowID window = 0);   // a file dropped on the window becomes an input; false = not ours
    void exportShutdown();                       // app exit: cancel every job, join (idempotent)
    int runExport(const CliArgs& a);             // --export: headless, runs the queue to completion; the exit status
    bool exportOpen_ = false;
    std::shared_ptr<ExportUi> exportUi_;   // made on first use (export_ui.cpp)
#else
    void showExportRecordings() {}               // (no ffmpeg in this edition: the menu item is hidden)
    bool exportBusy() const { return false; }
    bool exportGlPending() const { return false; }
    bool exportWindowOpen() const { return false; }
    void drawExportWindow() {}
    void exportFrame() {}
    bool exportOpen_ = false;
#endif
    bool bootServerPatch(const ContentServerTab::PatchLaunch& launch, std::string& error);
    void drawIpsPatch();
    // Write this game's auto-save when the policy allows (lib::shouldAutoSave).  `giveUp`: releaseForCall()'s predicate when
    // the caller has just released a halt -- the save then waits out the resume instead of refusing.
    bool autoSave(const std::function<bool()>& giveUp = {});
    void offerResume();               // a game booted: load / ask / nothing, by the policy and the option
    void openAndLoadState(const std::string& path, int slot, const std::string& stateDisc = "");   // the library: open `path`, then load its state `slot`
    bool openNoContent();             // boots the console with no cartridge, through the BIOS bootBios() last chose
    // Boots a BIOS on its own (BIOS & system tab, File > Boot BIOS): a cartridge boot ROM runs against an empty
    // slot, the CD BIOS comes up with no disc.  `file` is used for this boot only ("" = the saved choice).
    bool bootBios(bios::Role role, const std::string& file = std::string());
    // The saved BIOS choice (config.ini bios.cart / bios.cd); "" = Auto.  Takes effect at the next load.
    bios::Selection biosChoice;
    void setBiosChoice(bios::Role role, const std::string& path);
    bool importBios(const std::string& path, bool trustSize = false);   // copy into <system>/bios/, choose it, rescan
    bool reloadContent();
    void closeContent();
    void showOpenDialog();
    void showDiscDialog();            // File > Add disc image...: the picked image joins the disc list and goes in
    bool addDisc(const std::string& path);   // the picked image: appended, then selected (a closed tray swaps at once)
    void showImportBiosDialog();      // a file picker that imports the BIOS picked (BIOS & boot)
    bool homeVisible() const { return homeLibrary && !host.isLoaded() && !tvMode.active(); }   // is the desktop library standing in for the game? (TV mode's screens stand in instead)
    bool desktopWindowOpen() const;   // Settings, States, Cheats, About, the library window, the keypad overlay or any popup / menu is open (devices_ui.cpp)
    void newWindow();                 // File > New Window (Ctrl/Cmd+N): another copy of the app (instance.h)
    void toggleLibrary();             // the desktop library window, or focus the home screen's search box (TV mode off)
    void openLibrary();               // Ctrl/Cmd+L, File > Game library, Cmd::Library: the TV Library while TV mode is on (over the paused game, from the in-game menu, with one), else toggleLibrary() (#991)
    bool reset();   // false: nothing reset (no game, halted, or the core halted again before the call ran)
    void togglePause();
    // The TV in-game menu's pause (tv/tv_app_host.cpp): like togglePause() but silent, and it remembers whether the
    // game was already paused, so closing the menu gives back exactly that.  False = refused (hardcore rations pausing;
    // `why` says so).  Under netplay it returns true without pausing: the link keeps running.
    bool menuPause(std::string& why);   // always true: hardcore's refusal (or netplay) opens the menu over a game that keeps running
    bool menuRunsOn() const { return menuRunsOn_; }   // ... because hardcore would not let the menu pause it (the banner says so)
    void menuResume();
    tv::Shell& tvShell();
    tv::TvMode tvMode;                           // TV mode (#991): when it is on
    bool tvMoreSettings_ = false;                // the Settings window was opened by "More settings..." in TV mode (tv_more_settings.h)
    DesktopPad deskPad;                          // pad navigation of the desktop library (#1021, desktop_nav_app.h)
    tv::TvSetting tvSetting = tv::TvSetting::Auto;     // ui.tv_mode as stored, else the build default (tv::defaultSetting); TvMode acts on it as is
    void openBiosSettings();                     // the desktop Settings on the BIOS tab; with TV mode on, the pad-driven "More settings" hand-off (the menu first with a game)
    void openSettings();                         // Settings: the TV Settings screen while TV mode is on (the in-game menu with a game), else the desktop window (#991)
    void toggleTvMode() { tvMode.toggle(); }     // View > TV Mode, F4 with no game; a no-op when the setting is Off
    void configureTvMode();                      // tvMode.configure() from tvSetting + the config (also when Settings changes it)
    // The one way to change the TV-mode settings (Settings > Interface, the TV Settings rows): each writes its key, reconfigures,
    // and keeps TV mode on if it was on.  Neither saves the config; the caller does.
    void setTvSetting(tv::TvSetting s);          // ui.tv_mode, written on change only (saveConfig never writes it); Off clears ui.tv_manual_on
    void setTvAuto(bool fullscreenTrigger, bool on);   // ui.tv_auto_fullscreen (true) / ui.tv_auto_controller (false)
    bool tvAutoPadPress(const SDL_Event& e);     // the Auto controller trigger: true = this press turned TV mode on and is consumed
    void tvFullscreenEdge();                     // tells TvMode `fullscreen` when it differs from tvNoteFsSeen_ (edges only)
    bool tvSeenOn_ = false;                      // tvMode.active() as tvInputFrame last saw it (the on edge closes the desktop library window)
    bool tvNoteFsSeen_ = false;                  // the fullscreen state TvMode was last told
    void setFullscreen(bool fs);
    void applyVsync();
    void syncSwapInterval();
    // #1081: the swap interval may be 1 only while the display is awake (swap_guard.h).  Every UI swap is preceded by
    // guardSwap() (swapWindow() = both), which looks at the display (every 250 ms) and drops/restores the interval on a change.
    SwapGuard swapGuard_;
    uint64_t nextDisplayPollNs_ = 0;
    bool wantSync() const { return swapGuard_.syncAllowed(vsync); }
    void guardSwap();
    void swapWindow();
    void applyTheme();                // the Dear ImGui style for the theme in force (theme.h); a no-op before the UI exists
    void setThemeChoice(const std::string& key);   // Settings > Interface > Appearance: system | dark | light | custom:<name>; remembered
    bool applyThemeChoice(const std::string& key); // the same without remembering; false when a custom theme is missing (System is used)
    void themePreview(const theme::Custom& c);     // the theme editor's live preview: shown, not remembered until saved
    void themePreviewEnd(bool keep);               // the editor closed (keep: its theme was saved and chosen); otherwise the previous choice returns
    theme::Store themeStore() const;               // <data>/themes/, read-only in a secondary copy (#902)
    bool showThemeEditor = false;
    void applyAudioSettings();

    std::string statePath(int slot) const;
    std::string thumbPath(int slot) const;
    // slot lib::kAutoSlot = the auto-save.  Refused while the debugger has the game halted (quiet: silent) unless `giveUp`
    // is given (see autoSave).
    bool saveState(int slot, bool quiet = false, const std::function<bool()>& giveUp = {});
    bool loadState(int slot);
    bool slotExists(int slot) const;
    SDL_Time slotTime(int slot) const;
    const SlotThumb* slotThumb(int slot);   // lazily loaded GL texture, or null
    void invalidateThumbs();

    void toast(const std::string& text, double seconds = 3.0, int level = 1);
    void addRecent(const std::string& path);
    void saveConfig();
    void applySettingsFromConfig();   // re-read the member settings from cfg (defaults for erased keys); Settings > Reset
    void applyBios();                 // hands the BIOS choice (and a one-off boot's file) to the core host

    // ---- native-OS integration (desktop.cpp; platform/platform.h) -------------------------
    void runNativeCommand(platform::Cmd cmd, int arg);   // a native menu / tray click, from the event loop
    void presentViewports();                             // draws + presents the extra OS windows (after the main draw data)
    bool canHideToTray() const;
    void closeMainWindow();
    bool fromExtraWindow(const SDL_Event& e) const;
    void applyViewports();                               // ImGui multi-viewport mode to match windowsOutside + the situation (per frame)
    bool viewportsActive() const { return viewportsOn_; }
    const char* viewportsNote() const;                   // why windowsOutside is ignored right now ("" = not)
    bool applyTray();                                    // makes the tray match trayIcon; false = not available here

    double now() const;
    SDL_Window* window() const { return window_; }
    float fpsMeasured() const { return fpsShown_; }
    std::vector<Osd>& osd() { return osd_; }

private:
    bool initSdl(const CliArgs& a);
    bool initWindow();
    bool initImGui();
    bool startupFrame(const char* status);
    const char* startupStatus_ = nullptr; // non-null only before the interactive frame loop
    double startupStarted_ = 0.0;
    unsigned startupFrames_ = 0;
    bool startupFailed_ = false;
    void shutdown();
    void loadConfig();
    void wireHost();

    int runInteractive(const CliArgs& a);
    int runHeadless(const CliArgs& a);
    // tv_script.cpp: --tv-test-script.  Headless it is the whole run (runTvScript); windowed, runInteractive steps it between frames.
    int runTvScript(const CliArgs& a);
    struct TvScriptRun;
    std::shared_ptr<TvScriptRun> tvScript_;
    bool tvScriptBegin(const CliArgs& a, bool windowed);
    int tvScriptStep();
    void tvScriptDrain();
    void tvScriptEnd();
    void tvScriptFrameEnd();   // windowed: a pending `shot`, after the UI is drawn
    void saveWindowScreenshot(const std::string& path);

    void desktopInit();       // after the window exists: native menus, tray, dark title bar
    void desktopFrame();      // every frame: refresh the native menus from the app state
    void desktopShutdown();
    platform::MenuState menuState();
    void handleEvent(const SDL_Event& e, bool headless);
    void ipsDialogResult(int action, const std::string& path);
    void handleDrop(const std::string& path);
    void handleHotkey(const SDL_KeyboardEvent& k);
    void stepEmulation();
#ifdef VJ_HAVE_NEURO
    void headlessNeuroFrame(uint64_t t0, unsigned i);
#endif
    void threadedFrame();             // UI thread, threaded: input out, frames / counters / messages in
    void haltedFrame();               // one UI frame WITHOUT stepping the emulation: the debugger's halt pump runs it
    void syncDebug();                 // content loaded / hardcore -> the debug session
    void haltWait();                  // emulation thread, inside retro_run() parked in the halt: serve the debug lane (<= kPumpWait), refill pending views
    void beginQuit();                 // UI thread, idempotent: quitting_ = true; threaded: wake the pump and wait <= 200 ms for the halt to end; syncHalt
    bool quitRequested() const { return quit || g_signalQuit.load(); }   // the UI loop's test; SIGINT / SIGTERM (headless) set the flag too
    void fillDebugViews();            // emulation thread (inline: the UI thread): debug.fillViews(), after each frame
    void frameUi();
    void updateTitle();
    uint32_t frameHash(const Frame& f) const;

    static constexpr int kNoPendingSlot = -1000;
    int pendingStateSlot_ = kNoPendingSlot;       // openAndLoadState: load this slot after the new game has run a few frames
    int pendingStateFrames_ = 0;
    std::atomic<uint64_t> runFrames_{0};   // emulated frames of the loaded game (auto-save needs a few seconds)
    double runSeconds() const;
    bool reloading_ = false;          // reloadContent: a restart, not a new game
    bool suppressResume_ = false;     // the library opened a game to load a chosen state: no auto-save offer
    bool headless_ = false;
    bool badOverride_ = false;   // a --option key/value the loaded core does not accept
    bool sdlUp_ = false;
    int exitCode_ = 1;                // run()'s result, for the bundled-Mesa child's early exit in shutdown() (#1167)
    SDL_Window* window_ = nullptr;
    uint64_t displayPeriodNs();                  // the window's display refresh period, cached; 0 when unknown
    uint64_t displayPeriodNs_ = 0;
    bool displayPeriodValid_ = false;            // cleared when the window moves to another display
    uint64_t nextPresentNs_ = 0;                 // threaded, vsync off: when the next iteration is due (a deadline grid)
    SDL_GLContext gl_ = nullptr;
    bool imguiUp_ = false;
    float dropX_ = 0.0f, dropY_ = 0.0f;   // last SDL_EVENT_DROP_POSITION (window coordinates)
    SDL_WindowID dropWin_ = 0;            // ...and the window it was over (an extra OS window of ImGui's, or the main one)
    uint32_t openDialogEvent_ = 0;
    bool viewportsOn_ = false;         // ImGuiConfigFlags_ViewportsEnable is set right now
    uint64_t menuStateTick_ = 0;       // desktopFrame throttle
    bool inputCaptured_ = false;
    bool emuThreadThisRun_ = false;   // run(): --emu-thread, else the setting (headless: off unless asked)
    // VJ_PERF_CSV input latency and underruns (#967 measurement)
    uint64_t pendingEventNs_ = 0;             // UI thread: SDL timestamp of the oldest input event not yet polled
    std::atomic<uint64_t> latSumNs_{0}, latCount_{0};   // written where the core polls, read per UI iteration
    uint64_t underrunsSeen_ = 0;
    void noteInputLatency(uint64_t eventNs);
    void perfSample();
    // VJ_PERF_CSV event -> present (#967: the late latch's measurement).  The swap's return stands in for the photon.
    uint64_t presentEventNs_ = 0;   // inline: the oldest input event the frames of this iteration polled
    uint64_t shownSeq_ = 0;         // threaded: the InputSnapshot publish the frame on screen polled
    std::deque<std::pair<uint64_t, uint64_t>> presentQueue_;   // threaded: (publish seq, oldest event ns), oldest first
    uint64_t presSumNs_ = 0, presCount_ = 0;
    uint64_t emuInputSeq_ = 0;      // emulation thread: the publish the last core poll took
    unsigned perfInputK_ = 0;       // --perf-input: the next injected key's delay step
    void publishInput();
    void notePresented(uint64_t swapEndNs);
    // The late latch (#967, late_latch.h): threaded + vsync, wait until shortly before the next vblank, handing input
    // to the emulation thread as it arrives, then take the newest frame.
    LateLatch latch_;
    bool lateLatchOn_ = true;
    // PacingClock's steering (#967 evenness): the UI publishes where it takes frames; the emulation thread keeps frame
    // ends off those take points.  Period 0 = no take grid (vsync off, swaps not on a tracked vblank grid, steering off).
    bool paceSteerOn_ = true;
    std::atomic<uint64_t> takeNs_{0}, takePeriodNs_{0};
    void publishTakeGrid(uint64_t takeNs);
    // Mode B (#1038, display_lock.h): the lock verdict, after every threaded swap, and the grid it hands the emulation
    // thread (EmuThread::Client::displayGrid).  The grid is one snapshot under gridMu_: the emulation thread must never
    // see mode B with another verdict's k or base ratio.
    struct ModeBGrid {
        bool on = false;
        uint64_t tick = 0;       // the vblank this swap returned on (counted, never reset)
        uint64_t tickNs = 0;     // when (SDL_GetTicksNS)
        uint64_t periodNs = 0;   // LateLatch::measuredPeriodNs()
        unsigned k = 1;
        double baseRatio = 1.0;
    };
    static constexpr uint64_t kGridStaleNs = 250000000;   // a grid not refreshed this long (the UI stopped swapping): mode A
    DisplayLock displayLock_;
    DisplayLockVerdict lockVerdict_;            // UI thread: the last verdict
    std::mutex gridMu_;
    ModeBGrid grid_;                            // (under gridMu_)
    uint64_t tickSeq_ = 0, tickNs_ = 0;         // UI thread: the last tick published (tickNs_ 0 = not ticking)
    double gridBase_ = 1.0;                     // UI thread: the base ratio published (moved only past kBaseStep)
    static constexpr double kBaseStep = 0.0002;  // (AudioOut::setBaseRatio restarts the trim: not on every re-measure)
    LockReason noticeReason_ = LockReason::Setting, heldReason_ = LockReason::Setting;   // UI thread: displayLockNotice()
    unsigned heldSwaps_ = 0;
    LockReason loggedReason_ = LockReason::Setting;   // UI thread: the last reason logged
    std::atomic<uint64_t> publishedTick_{0};    // emulation thread: the tick of the newest frame it finished (wake on publish)
    std::atomic<int> lockReasonCode_{0};        // UI -> emulation thread (VJ_PERF_TRACE lock_reason)
    uint64_t frameTick_ = 0;                    // emulation thread: the tick the frame about to run started on (0 = mode A)
    bool audioModeB_ = false;                   // emulation thread: the audio controller in charge (mode B: AudioOut's)
    double frameBase_ = 1.0;                    // emulation thread: the base ratio of the grid the frame started on
    static constexpr Sint32 kFrameReadyCode = 0x564A4652;   // 'VJFR': the emulation thread finished a tick's frame
    static bool isFrameReady(const SDL_Event& e) { return e.type == SDL_EVENT_USER && e.user.code == kFrameReadyCode; }
    void displayLockAfterSwap(uint64_t swap0, uint64_t swap1);
    void displayLockNotice();
    void displayChanged();                      // the window moved display, its mode changed, fullscreen: measure again
    static const char* lockReasonText(LockReason r);
    uint64_t latchedAtNs_ = 0;   // when this iteration's wait ended: its UI work starts there
    unsigned latchChecks_ = 0;
    bool latchLogged_ = false;
    void latchWait();
    void presentNap();
    bool waitEventUntil(SDL_Event& e, uint64_t dueNs, Sint32 ms);
    void latchLog();
    void latchUpdatePeriod();
    uint64_t displayModePeriodNs();   // the display mode's refresh period (numerator / denominator), 0 = unknown
    bool menuRunsOn_ = false;         // the menu is open over a running game because allowPause() refused (netplay is its own case)
    bool pauseAllowed(std::string& why);   // ach.allowPause(), or the test seam
    bool testDenyPause = false;       // tv_script `hardcore-pause deny` (App::tvScriptStep): allowPause() refuses, as hardcore does between pauses
    bool menuHeldPause_ = false;      // menuPause() took the game's pause (menuResume gives it back)
    bool pausedBeforeMenu_ = false;   // ... and the game was already paused by the user
    std::unique_ptr<tv::AppHost> tvHost_;   // the TV module's view of this App
    std::unique_ptr<tv::Shell> tvShell_;

    // pacing
    double lastTick_ = 0;
    Pacer pacer_;
    SwapGrid swapGrid_;            // inline + swap interval 1: steps booked at their swaps' vblanks (#1141)
    uint64_t gridPeriodNs_ = 0;    // ... on this refresh period, re-read every 60 swaps
    unsigned gridChecks_ = 0;
    bool gridLogged_ = false;
    uint64_t perfFreq_ = 1;

    // the emulation thread (#967)
    struct EmuClient;                          // EmuThread::Client -> App (app.cpp)
    std::unique_ptr<EmuClient> emuClient_;
    void startEmuThread();                     // after the window and the audio device; stays inline if it cannot
    void busyFrame(double waited, unsigned tick);   // EmuThread::call's wait hook (>= 250 ms): the spinner frame
    void dropBusyInput();                           // flush the queued click / Esc that answered the busy frame
    void busyDone(const BusyStatus::Report& r);     // an operation ended: log it when slow, say so when very slow
    std::function<bool()> orCancelled(std::function<bool()> giveUp);   // giveUp, or the user cancelled the operation
    BusyOverlay busyOverlay_;                  // the busy frame's words and buttons (its own ImGui context)
    bool busyAteInput_ = false;                // a click / Esc chose something on the busy frame: not for the UI under it
    double busyLogAt_ = 0;                     // the next "still waiting" log line (seconds waited)
    std::string testBusyShot_;                 // VJ_TEST_BUSY_SHOT: where the busy frame saves a picture of itself
    int testBusyShots_ = 0;
    std::string testPress_;                    // VJ_TEST_BUSY_PRESS=cancel|esc|quit@ms: queues that click or key for the busy frame
    unsigned testPressAtMs_ = 0;
    int testPresses_ = 0;
    unsigned testCancelAfterMs_ = 0;           // VJ_TEST_BUSY_CANCEL_MS: the busy frame asks for a cancel after this long
    Uint64 slowUiLoggedNs_ = 0;                // the last "[ui] slow frame" line (at most one a second)
    void stopEmuThread();                      // exits the process if the thread is stuck in the core
    void emuRunOneFrame();                     // emulation thread: one frame, then publish it
    double emuAudioQueuedMs() const;           // mode A's audio clock, or -1 for none
    void syncEmuFlags();                       // UI thread: pause / fast-forward / mute / audio target -> emulation side
    const Frame& shownFrame();                 // the newest finished frame (FrameExchange when threaded)
    void runHeadlessFrames(unsigned n);
    void headlessAfterFrame();                 // headless inline, after host.runFrame(): frameEnded() + syncHalt() (a gdb halt ended inside the frame)
    // Threaded: n frames through EmuThread::advance, polled in 10 ms slices while a halt holds the core.  False only when
    // a quit was requested while a halt held it.
    bool headlessAdvance(unsigned n);
    bool discSwapHeadlessCheck(const std::string& path);   // --disc-swap
    bool discInsertHeadlessCheck(const std::string& path);   // --disc-insert
    void followDiscSwap();                     // UI thread: a disc swap moved host.contentPath(); catch up with it
    unsigned seenDiscSwaps_ = 0;               // host.discSwaps() the app has caught up with
    bool discListHeadlessCheck(unsigned want);             // --expect-discs
    bool openContentImpl(const std::string& path, const std::shared_ptr<const ips::Cartridge>& transient);
    // ---- video recording (#1261; src/record/record_app.cpp) ----
    rec::Preset recordPreset_;                 // the Recorder keeps a pointer to it: it outlives every session
    std::string recordPath_, recordBackend_;   // --record FILE, --record-backend ("" = the record.backend setting; "null" = the test backend)
    bool recordSession_ = false;               // UI thread: a session was started and its result not yet reported
    rec::CloseResult recordLast_;              // the last stopped session's result (ok = false: it failed)
    rec::FfmpegInfo ffmpegInfo_;               // the probed ffmpeg, kept for the next content on the command line (and its hardware-encoder tests)
    bool ffmpegProbed_ = false;                // ffmpegInfo_ describes a usable ffmpeg
    std::string recordOutPath_;                // where the current/last session writes
    std::set<std::string> recordUsedPaths_;    // outputs of this run: a later content never overwrites an earlier one
    bool startRecordingImpl(rec::Source source, unsigned shaderW, unsigned shaderH, std::string& err);
    // The windowed side's own state (record_ui.cpp).  Settings come from config.ini (record.*); a --record* flag overrides
    // the setting for this run only and is never written back.
    rec::Flow recFlow_;                        // UI thread
    std::shared_ptr<RecordUiState> recUi_;   // threads, preset store, editor: made on first use (record_ui.cpp)
    RecordUiState& recUi();
    std::string recSource_ = "game", recPresetName_, recEncoder_, recFolder_, recFfmpegUser_;   // record.source / .preset / .encoder / .folder / .ffmpeg
    std::string recBackendSetting_ = "auto";   // record.backend: auto | ffmpeg | os (#1271)
    std::string recVaapiDevice_;               // record.vaapi_device: the VAAPI render node ("" = the first one this user can open)
    rec::HotKey recKeyToggle_ = rec::defaultRecordToggleKey(), recKeyPause_ = rec::defaultRecordPauseKey();   // record.key.toggle / .pause
    rec::ConsumedKeys recConsumed_;            // the recording keys held down: hidden from the game (record_hotkeys.h)
    bool recordingKeyWaiting() const;          // Settings > Recording waits for a new recording key (and its tab is still drawn)
    bool recordingKeyCaptured(const SDL_KeyboardEvent& k);   // a key pressed while Settings waits for a new recording key: true when taken
    // Streaming (stream_app.cpp).  streamIntent_: the start now in progress (the ffmpeg check may take a moment) is a stream; streamNext_:
    // the next toggleRecording() call comes from toggleStreaming(); streaming_: the live session is a stream.
    rec::StreamSettings streamSettings_;
    rec::HotKey recKeyStream_;                 // record.key.stream; key 0 = none (no default: no key is known to be free)
    bool streaming_ = false, streamIntent_ = false, streamNext_ = false;
    std::shared_ptr<rec::StreamStatus> streamStatus_;
    std::string streamCliUrl_;                 // --stream URL ("" = not given)
    std::unique_ptr<rec::KeyStore> streamKeyStore_;
    double streamPaceFps_ = 60.0;              // headless pacing: the core's frame rate, read on the core's thread at the start
    bool recAutoStream_ = false;               // --stream in a window: start streaming once the game shows a picture
    rec::KeyStore& streamKeys();               // <data folder>/stream.key (user-only)
    void loadStreamSettings();                 // loadConfig
    void saveStreamSettings();                 // the Settings changed streamSettings_: config.ini (never the key)
    bool startStreamImpl(std::string& err);    // the core's thread: ffmpeg, the stream backend, the Recorder
    bool beginStreamingNow();                  // UI thread, phase Idle and ffmpeg ready: the settings, the key, then the session
    void streamFrame();                        // recordingFrame(): the stream gave up?
    void reportStreaming(const rec::CloseResult& r);
    rec::StreamSettings effectiveStreamSettings() const;   // the settings with --stream's address, if given
    std::string wantedEncoder();               // the encoder the next start needs (the stream's or the preset's)
    void drawStreamingSection();               // Settings > Recording > Streaming (stream_ui.cpp)
    std::string recCliSource_, recCliPreset_, recCliPath_;   // --record-source / --record-preset / --record FILE ("" = not given)
    // Overlays (#1272; src/record/overlay_app.cpp, overlay_ui.cpp): a set from <data folder>/recording-overlays.ini drawn on the recording or the stream.
    std::string recOverlayName_, recCliOverlay_;   // record.overlay / --record-overlay ("" = none; the flag may say "none" to override the setting)
    std::shared_ptr<rec::OverlayValues> overlayValues_;   // the live session's values: the app publishes into them about ten times a second
    std::vector<std::string> overlayNotes_;        // what the last start had to say about its set (shown or printed once)
    double overlayPublishedAt_ = 0, overlayPolledAt_ = 0;
    std::shared_ptr<rec::OverlayEngine> overlayEngine_;   // the live session's engine (its problems are read while recording)
    std::vector<std::string> overlayReported_;     // problems already shown for this session
    void pollOverlayProblems(bool finalSweep);     // UI thread: new problems of the live overlay -> a toast (windowed) or stderr (headless)
    void reportOverlayNotes(const std::vector<std::string>& notes);   // a toast (windowed) or stderr lines (headless); marks them reported
    std::string effectiveOverlayName() const;
    rec::OverlayStore& overlayStore();             // the store, re-read from the file (UI or core thread; one at a time)
    // The overlay for the next session, or null for none.  false + err: --record-overlay named a set that is not there.
    bool makeOverlay(bool forStream, unsigned baseW, unsigned baseH, std::shared_ptr<rec::FrameOverlay>& out, std::string& err);
    void publishOverlayValues(bool force);         // UI thread (or headless start): fps, speed, title, crc, debugger state
    void drawOverlaysSection();                    // Settings > Recording > Overlays (overlay_ui.cpp)
    bool recUiTest_ = false;                   // --record-ui-test: headless, but the windowed rules (cached ffmpeg, async stop, toasts)
    bool windowedRecording() const { return !headless_ || recUiTest_; }
    bool recAutoStart_ = false;                // --record in a window: start once the game shows a picture
    int recAutoWait_ = 0;                      // UI frames the pending start has waited
    bool ffmpegChecked_ = false;               // a find + probe finished since the cache was last discarded (ffmpegProbed_: it found one)
    uint64_t ffmpegGen_ = 1;                   // bumped when the cache is discarded: an older job's answer is dropped
    void loadRecordingSettings();              // loadConfig
    void setRecordingSetting(const char* key, const std::string& value);
    std::string effectiveRecordSource() const;
    std::string effectiveRecordPresetName() const;
    rec::Preset effectiveRecordPreset();       // the chosen preset with record.encoder applied; a copy
    enum class RecReady { NeedCheck, NoFfmpeg, TooOld, NoEncoder, Ready };
    RecReady recordReadiness();
    rec::BackendChoice recordChoice();
    rec::BackendChoice recordChoice(const rec::Preset& preset);   // ... for this preset (a headless run's own, not the Settings one)         // which backend a start would use now, and why (#1271)
    std::string effectiveBackendSetting() const;   // --record-backend, else record.backend
    void startRecordingFromUi();               // phase Idle: check the cache, then start (or open the install panel)
    bool beginRecordingNow();                  // phase Idle, ffmpeg ready: folder, file name, preset, then the session
    void startRecordingJob(bool sweep);        // background find + probe + encoder test
    void finishRecordingJob();                 // the job's answer, on the UI thread
    void discardFfmpegCache();                 // Check again, Choose ffmpeg
    void stopRecordingAsync();                 // UI thread: flush, then Recorder::stop() on a helper thread
    void joinRecordingFinish();                // UI thread: wait for the helper, then report
    void endRecordingSession(const rec::CloseResult& r);   // after Recorder::stop(): shader objects, report
    void reportRecording(const rec::CloseResult& r);
    // Source::Shader (UI thread; the GL context is current wherever these run)
    rec::ShaderCapture shaderCap_;
    bool shaderRec_ = false;                   // a shader-source session is live: the present path calls shaderRecordFrame()
    bool shaderNothingDrawn_ = false;          // the session ended because no picture ever reached the capture
    std::atomic<uint64_t> recNumbered_{0};     // the newest recording number the core's thread handed out (reset at session start)
    int64_t shaderNoTexStartNs_ = -1;          // emulated time numbered when the picture went missing (-1 = a picture is there)
    void shaderRecordFrame();                  // once per present while shaderRec_: poll finished reads, capture this frame
    uint64_t shownRecFrame_ = 0;               // the recording number of the slot the UI last took (0 = not recorded)
    bool openContentOnCore(const std::string& path, std::string& err, std::vector<std::string>& overrideErrors,
                           const ips::Bytes* cartridge, const std::string& identity);
    void openIpsPatch(const std::string& path, const std::string& base = {});
    void prepareIpsBase(const std::string& path);
    std::shared_ptr<const ips::Cartridge> transientCart_;
    ips::Cartridge ipsCart_;
    std::string ipsPath_, ipsError_;
    char ipsExpectedBase_[128] = {}, ipsExpectedOutput_[128] = {};
    bool ipsPopupRequested_ = false, ipsDialogPending_ = false, ipsConfirmReplace_ = false, ipsReplaceAvailable_ = false;
    bool openNoContentOnCore(std::string& err);
    std::atomic<bool> emuFastForward_{false}, emuMute_{false};   // the UI's fastForward / mute, for the emulation side
    std::atomic<uint64_t> retroTicks_{0};      // performance-counter ticks inside retro_run, since the UI last read them
    CoreInput emuInput_;                       // emulation thread: what the core reads this frame
    uint64_t lastSentSerial_ = 0;              // emulation thread: the last frame handed to FrameExchange
    uint64_t emuRecFrame_ = 0;                 // emulation thread: the recording number onFrameEnd gave the frame just run (0 = none)
    // VJ_PERF_TRACE (perf_trace.h, #967 evenness)
    PerfTrace trace_;
    LatchWaker latchWaker_;                    // ends the latch's event wait on time (latch_waker.h, #1026)
    StallProbe stall_;                         // VJ_PERF_TRACE: the late latch's blocking calls that overran (#1026)
    PerfTrace::Emu tracePaced_{};              // emulation thread: the pacing of the frame about to run
    bool tracePacedSet_ = false;
    uint64_t traceWakeNs_ = 0, traceTargetNs_ = 0;   // UI thread: the late latch's last wait (0 = none)
    unsigned traceWaitEvents_ = 0;                    // ... the input events it handled
    uint64_t traceWaitOverNs_ = 0;                    // ... its largest overshoot of one blocking call
    unsigned char traceWaitOverBy_ = 0;               // ... and which call that was (1 wait-event, 2 precise delay)
    void tracePaced(double lateSec, const PacingClock& clock);
    void traceUi(uint64_t takeNs, uint64_t serial, uint64_t swap0, uint64_t swap1);
    uint64_t emuFramesSeen_ = 0;               // UI thread: EmuThread::framesRun() at the previous iteration
    uint64_t pendingStateAt_ = 0;              // threaded: run the pending state load once framesRun() reaches this
    uint64_t shownEpoch_ = 0;                  // UI thread: FrameExchange::epoch() the picture on screen belongs to
    float shownAspect_ = 4.0f / 3.0f;          // UI thread: the aspect of the frame on screen (FrameExchange::Slot::aspect)
    void adoptFrameEpoch();                    // UI thread: a content switch drops the previous game's picture

    // measured fps
    double fpsWindowStart_ = 0;
    uint64_t fpsWindowFrames_ = 0;
    float fpsShown_ = 0;
    double lastSramFlush_ = 0;
    std::atomic<bool> sramPosted_{false};   // threaded: one SRAM autosave post in flight at most (#1081 M2: a halt holds the lane)
    double lastTitle_ = 0;

    std::vector<Osd> osd_;
    std::map<int, SlotThumb> thumbs_;
    InstanceLock instanceLock_;       // held for the whole run; the number lives in paths.instance
    std::string dataDirArg_;          // --data-dir as given (forwarded to a New Window copy)
    std::string headlessTmp_;
    unsigned headlessLoads_ = 0;
    int testRestartGiveUps_ = -1;     // VJ_TEST_RESTART_GIVEUPS=N: the first N restarts (reset / reload) give up as a re-halt makes them (-1 = env not read yet)
    bool testRestartGiveUp();
    unsigned testSlowCallMs_ = 0;     // VJ_TEST_SLOW_CALL_MS: the load call() sleeps this long (smoke_busy_threaded)
    std::string biosOnce_[3];         // a one-off BIOS boot's file per role (bootBios): beats everything, until the next load
    std::string biosCli_[3];          // --cart-bios / --cd-bios: beats the saved choice for the whole run
    unsigned bootTarget_ = 0;         // what a no-content boot enters (VJ_BOOT_*)

    // headless results, one per loaded content
    struct HeadlessResult {
        std::string path;
        uint32_t hash = 0;
        unsigned w = 0, h = 0;
        size_t audioFrames = 0;
        bool uniform = true;
        unsigned optVisible = 0, optTotal = 0;
    };
    std::vector<HeadlessResult> results_;
    std::atomic<size_t> audioFramesSeen_{0};
};

// ImGui frame builder (ui.cpp).
void drawUi(App& app, bool& wantCaptureKeyboard);

// Cheats (cheats_core.cpp / cheats_ui.cpp).
void cheatsInit(App& app, const CliArgs& a);        // wire the core sinks, find the library
void cheatsAfterLoad(App& app);                     // a game was (re)loaded: its cheats go back in
void cheatsAfterStateLoad(App& app);                // a state was restored
void cheatsOnClose(App& app);                       // no game any more
void cheatsPump(App& app);                          // once per UI frame: finished community store requests, pack messages
void cheatsShutdown(App& app);                      // stop the community store's worker (before the cheat manager goes)
bool cheatsHeadlessCommunity(App& app, const CliArgs& a);   // --cheats-community-install
void cheatsSetUserDir(App& app, const std::string& dir);
bool cheatsHeadlessCheck(App& app, const CliArgs& a);   // --expect-ram and rejected cheat options
void drawCheats(App& app);
// Desktop integration settings (desktop.cpp): the tray / menu-bar icon and "keep the display awake".
void drawDesktopSettings(App& app);
// Game library home screen (library_ui.cpp): drawn into the area below the menu bar while no game is loaded.
void drawLibraryHome(App& app, float x, float y, float w, float h);
// Debug tools (debug/debug_ui.cpp): the Tools menu, the "halted" bar, and every tool window's draw hook.
void drawToolsMenu(App& app);
std::string debugHaltText(DebugSession& d);   // the halt bar's line (debug_ui.cpp)
void drawDebugOverlay(App& app, float areaX, float areaY);   // the "halted" bar
void drawDebugWindows(App& app);                            // every registered provider's and tool's draw hook
void addDebugTools(App& app);                               // plug every tool window into app.debug (DebugSession::addProvider)
void shutdownDebugTools();                                  // before the GL context goes: frees the windows' textures
// Dev (--show-window): opens a Tools window by name -- memory, palette|clut, scanner, objects, blitter, textures,
// scope -- once the session can use it (retried each frame until then).  False if the name is not a debug tool.
bool openDebugWindow(DebugSession& session, const std::string& name);
// Netplay (netplay_ui.cpp): the window, the menu, and the headless/CLI glue.
bool netplayInit(App& app, const CliArgs& a);               // log tap + --netplay*; false = bad arguments
int netplayHeadlessCheck(App& app, const CliArgs& a);       // 0 ok, 1 fail, 77 skip (nobody discovered)
void drawNetplayMenu(App& app);
void drawNetplay(App& app);
// Discord Rich Presence (discord_app.cpp).
void discordTick(App& app);                          // UI loop, every iteration: cheap, rate-limits itself
void discordNoteGameStarted(App& app);               // a game booted: the "elapsed" timer restarts
void discordShutdown(App& app);                      // clears the status and stops the worker
std::string discordConfiguredAppId(const Config& cfg);   // config discord.app_id, else the compile-time default ("" = none)
#ifdef VJ_HAVE_NEURO
// Neuro API (neuro/neuro_app.cpp, CMake option VJ_APP_NEURO): let Neuro-sama, or any Neuro API backend, play (docs/neuro.md).
void neuroInit(App& app, const CliArgs& a);          // config, profiles; connects when enabled
void neuroTick(App& app);                            // UI loop, every iteration: the socket, the game, the next force
void neuroShutdown(App& app);                        // closes the connection
void neuroHeadlessReport(App& app);                  // --neuro --headless, end of the run: "[neuro] headless: N frames of input played"
void drawNeuroMarker(App& app, ImDrawList* bg, float areaX, float areaY, float areaW);   // the "AI plays P1" chip, top right of the picture area (background list)
void drawNeuroTab(App& app);                         // Settings > Neuro
#endif
// Themes (theme_ui.cpp): Settings > Interface > Appearance, the theme editor window and its file-dialog mailbox.
void drawAppearanceSettings(App& app);
void drawThemeEditor(App& app);
void themeFrameHook(App& app);
// BIOS & boot (bios_ui.cpp): the BIOS choice and boot controls, shown in Settings and above the library's BIOS tab.
void drawBiosPanel(App& app);
// Controller remapping UI and helpers (remap_ui.cpp).
void drawControlsTab(App& app);
void drawKeypadOverlay(App& app);

}  // namespace vj
