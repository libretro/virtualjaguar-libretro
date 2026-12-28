// Virtual Jaguar -- standalone app entry point.
#include <SDL3/SDL_main.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "app.h"
#include "software_gl.h"
#include "platform/commands.h"
#include "platform/platform.h"
#ifndef VJ_MAC_APP_STORE
#include "record/export_cli.h"
#endif
#include "record/record_presets.h"
#include "record/stream_config.h"

static void usage(const char* argv0) {
    std::printf(
        "Virtual Jaguar %s -- Atari Jaguar emulator\n"
        "\n"
        "usage: %s [options] [game.j64 | disc.cue | disc.chd ...]\n"
        "\n"
        "  --fullscreen          start in fullscreen\n"
        "  --tv                  start with TV mode on (when the TV mode setting is not Off; not remembered)\n"
        "  --theme system|dark|light|custom:NAME   colour theme for this run (not saved; Settings > Interface > Appearance sets it)\n"
        "  --shader NAME|FILE|off  shader preset for this run (not saved): a name in the bundled shaders folder\n"
        "                        (vj-scanlines, slang-shaders/crt/crt-easymode), a .slangp file, or off\n"
        "  --no-content          boot the console with no cartridge: the CD BIOS (use --boot-bios cart for the boot ROM)\n"
        "  --boot-bios cart|cd   boot a BIOS on its own: the cartridge boot ROM with an empty slot, or the CD BIOS with no disc\n"
        "  --cart-bios FILE      run the console boot ROM from FILE for this run (128 KiB; wins over the saved choice)\n"
        "  --cd-bios FILE        run the Jaguar CD BIOS from FILE for this run (256 KiB)\n"
        "  --option KEY=VALUE    set a core option for this run (not saved)\n"
        "  --emu-thread on|off   the emulation on its own thread for this run (default: Settings > Interface; headless: off)\n"
        "  --late-latch on|off   dev: with the emulation thread and vsync, take each frame just before the vblank (default on)\n"
        "  --pace-steer on|off   dev: with the emulation thread and vsync, keep frame ends off the take point (default on)\n"
        "  --pacing jaguar|display  dev: Video > Frame pacing for this run (not saved; default: the setting)\n"
        "  --emu-wake precise|plain  dev: the emulation thread's frame wake-ups (default precise)\n"
        "  --emu-priority realtime|normal  dev: the emulation thread's scheduling class (default realtime; the [emu] log line says what it got)\n"
        "  --latch-wake timer|plain  dev: macOS, how the UI thread's timed event waits end (default timer; plain keeps the QoS raise)\n"
        "  --data-dir DIR        keep config, saves and states in DIR\n"
        "                        (a portable.txt next to the binary does this too)\n"
        "  --verbose             log the core's INFO messages\n"
        "  --alpine              boot without the BIOS for this run (older launchers, e.g. JagStudio's build.bat)\n"
#ifdef VJ_HAVE_NEURO
        "  --neuro URL           let Neuro-sama (or any Neuro API server) play, this run: ws://HOST:PORT (docs/neuro.md)\n"
#endif
        "  --version, --help\n"
        "\n"
        "netplay (the command-line twin of the Netplay window; link-cable play over the network):\n"
        "  --netplay ROLE        host | join | join-discovered | browse | loopback\n"
        "  --netplay-addr ADDR   join: the host's address (no port)\n"
        "  --netplay-port N      link port, 1-65535 (default 42171; the window offers 42171-42174 and a custom box)\n"
        "  --netplay-device D    jaglink (default) | voicemodem\n"
        "  --netplay-expect-link SECS       headless: run until the link is UP, FAIL after SECS\n"
        "  --netplay-expect-discovery SECS  headless: join-discovered / browse; exit 77 (skip) if no host appears\n"
        "\n"
        "debugger (Tools menu; docs/app-debug-tools.md, \"Homebrew workflow\"):\n"
        "  --break-at-boot       halt at the 68000's first instruction of every load and reset: set breakpoints, then Continue (F9)\n"
        "  --break WHERE         a breakpoint armed before the first instruction; repeatable.  WHERE is [68k:|gpu:|dsp:]ADDRESS|SYMBOL[+OFFSET]\n"
        "  --watch WHERE         the memory watchpoint: ADDRESS|SYMBOL[:LENGTH][:r|w|rw] (68000 accesses; default 1 byte, writes)\n"
        "  --symbols FILE        take symbol names from this .cof / .abs / .sym (default: the content, or a .cof or .sym beside it)\n"
        "  --listing FILE        show source lines from this rmac listing (rmac -l) in the CPU debugger (default: a .lst or .prn beside the content)\n"
        "  --reload-on-change    load the program again when its file is rewritten (a rebuild); breakpoints follow their symbols\n"
        "dev: --perf-frames N [--perf-gpu] [--perf-pause] [--perf-halt] [--perf-no-reuse] [--perf-shader-out WxH] [--perf-input]\n"
        "     print where a UI frame's time goes over N frames (and the shader chain's GPU cost), then exit\n"
        "dev: --dump-native-menu   print and check the real macOS menu bar and Dock menu, then exit (77 = none on this OS)\n"
        "dev: --screenshot PNG [--screenshot-frame N] [--screenshot-emu-frames M] [--ui-scale X] [--low-dpi] [--pixel-density N]\n"
        "     (the capture waits for N UI frames and, with M, for the core to have shown M frames: a picture, not the boot)\n"
        "     [--font retro|system|mono[:SIZE]|custom:FILE] [--font-then SPEC]   (this run only; --font-then switches live after 60 frames)\n"
        "     [--show-window settings[-video|-input|-audio|-bios|-storage|-interface|-recording]|states|about|cheats|library|login|achievements|keypad|netplay|controls|theme-editor]\n"
        "     [--show-window memory|bitmap|palette|scanner|cpu|objects|blitter|bustimeline|textures|scope|tools]   (Tools windows; needs a game; tools = all)\n"
        "\n"
        "headless (no window, no GL, SDL dummy audio/video drivers):\n"
        "  --headless            load each game as a drop event, run it, print a frame hash\n"
        "  --frames N            frames per game (default 300)\n"
        "  --expect-hash HEX     fail unless the first game's final frame hashes to HEX\n"
        "  --state-roundtrip     save a state, run 60 frames, load it, run 60 again: hashes must match\n"
        "  --disc-swap IMAGE     (CD content) add IMAGE as a second disc, swap to it, then back to the first\n"
        "  --disc-insert IMAGE   (--boot-bios cd) put IMAGE in the CD BIOS's empty tray with Add disc image...\n"
        "  --expect-discs N      fail unless the disc list holds N images (an .m3u's discs), then insert the last one\n"
        "  --allow-blank         a blank final frame is not a failure (synthetic test discs)\n"
        "  --expect-bios R:SRC   fail unless the core ran the cart|cd BIOS from builtin, system or file (the --cart-bios/--cd-bios file)\n"
        "  --print-controls      print Player 1's controls cheat sheet (the active bindings) after the load\n"
        "  --expect-controls-overlay shown|hidden   fail unless the controls overlay is (not) showing after the load\n"
        "  --dump-frame PATH     save each game's final frame as PATH.N.png\n"
        "  --record FILE         record the game's video and audio to FILE (each game of a headless run in turn; windowed: starts once the game shows a picture)\n"
        "  --record-preset NAME  the built-in encoder preset (default: Share (H.264 MP4))\n"
        "  --record-backend auto|ffmpeg|os|null   who writes the file (default: the record.backend setting, auto: ffmpeg if found, else the macOS encoder); null counts and hashes and writes nothing\n"
        "  --export FILE         re-encode an existing recording with --export-preset, no game and no visible window (repeatable; see docs/app-recording.md).\n"
        "                        Reads your data folder (your presets, the ffmpeg setting) and writes nothing in it; --data-dir names another folder to read\n"
        "  --export-preset NAME  an encoder preset to export with, built-in or your own (repeatable; default: Share (H.264 MP4))\n"
        "  --export-dir DIR      where the exports go (default: beside each input); one line per job, exit 1 if any failed\n"
        "  --export-shader NAME  instead of the plain re-encode, run each --export FILE through this shader preset (repeatable): one file per input\n"
        "                        and shader, named \"<input> <shader>\", made with the one --export-preset.  It needs a graphics context (a hidden\n"
        "                        window is made; not with --headless).  Like --export it reads your data folder (presets, ffmpeg setting)\n"
        "  --export-shader-size N   the shaded picture's size: a multiple of the input such as 4x (default), or a height such as 1080\n"
        "  --record-ui-test DIR  dev, headless: drive the window's start / pause / stop code into DIR, then check it (use with --record-backend)\n"
        "  --stream URL          stream the game (video + audio, H.264 + AAC) to an ingest address: rtmp://, rtmps://, srt:// or https:// (WHIP; windowed: starts once the game shows a picture).\n"
        "                        No key in the address: put it in Settings > Recording > Streaming, or in the VJ_STREAM_KEY environment variable\n"
        "  --record-source game|shader   record the core's picture or the shader chain's output (shader needs a window)\n"
        "  --record-overlay NAME|none   draw the overlay set NAME (text, stats, images from <data folder>/recording-overlays.ini) on the recording or the stream\n"
        "  --tv-test-script FILE replay FILE's key / pad / focus events against the TV menu (format: tests/tv_menu_headless.txt.in).\n"
        "                        --headless: instead of running content, --frames N = settle for N frame times at the end.\n"
        "                        Windowed: the lines run between frames, `expect` only prints a mismatch (for a --screenshot of the menu)\n"
        "\n"
        "cheats (the command-line twins of the Cheats window; also work headless):\n"
        "  --cheats-dir DIR      look for .cht files (libretro cheat database) in DIR too\n"
        "  --cheat-set NAME      use the cheat set NAME.cht for the loaded game (remembered)\n"
        "  --cheat-on CHEAT      turn on a database cheat by description, id or position (repeatable)\n"
        "  --cheat-once CODE     apply a RAM code once after loading (repeatable, not saved)\n"
        "  --cheat CODE          add a manual code, hex ADDRESS:VALUE e.g. 00007D3D:05 (repeatable)\n"
        "  --cheats-community-install  headless: fetch the community cheat store (cheats.community.url in config.ini,\n"
        "                        else the project site) and install the loaded cartridge's pack\n"
        "  --expect-ram A=VV     headless: fail unless main-RAM byte A (hex) is VV (hex) at the end\n"
        "\n"
        "RetroAchievements test hooks (headless only; the only server is a directory of canned\n"
        "<api>.json replies, so nothing here can reach or sign in to the real service):\n"
        "  --ra-mock DIR         answer rc_client's requests from DIR/<r>.json and sign in as a mock user\n"
        "  --ra-hardcore         run the mock session in hardcore mode\n"
        "  --ra-poke FRAME:CODE  switch the core cheat CODE on at FRAME (a known RAM write)\n"
        "  --ra-expect-unlock ID / --ra-expect-no-unlock ID / --ra-expect-request NAME / --ra-expect-hash HEX\n"
        "  --ra-step FRAME:ACTION  hardcore:on | hardcore:off | signout | poke:ADDR=VV | expect:ADDR=VV (hex, main RAM)\n"
        "  --ra-expect-notice TEXT  a player notice containing TEXT must have been shown\n"
        "  --ra-login-at FRAME   sign in only at FRAME (a late sign-in); --ra-expect-reset N: clean restarts\n  --ra-expect-load-error / --ra-expect-hardcore / --ra-expect-softcore / --ra-expect-blocked\n"
        "\n"
        "Drop a ROM or disc image on the window, or use File > Open.\n",
        VJ_APP_VERSION, argv0);
}

int main(int argc, char** argv) {
    vj::CliArgs a;
    for (int i = 1; i < argc; i++) {
        const char* s = argv[i];
        // Arguments a launcher adds (macOS "-psn_0_12345") are not ours and not an error.
        if (int skip = vj::platform::ignorableLauncherArgs(argc, argv, i)) {
            i += skip - 1;
            continue;
        }
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs an argument\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!std::strcmp(s, "--help") || !std::strcmp(s, "-h")) a.showHelp = true;
        else if (!std::strcmp(s, "--version")) a.showVersion = true;
        else if (!std::strcmp(s, "--headless")) a.headless = true;
        else if (!std::strcmp(s, "--fullscreen")) a.fullscreen = true;
        else if (!std::strcmp(s, "--tv")) a.tv = true;
        else if (!std::strcmp(s, "--shader")) a.shader = need(s);
        else if (!std::strcmp(s, "--theme")) {
            a.theme = need(s);
            if (a.theme != "system" && a.theme != "dark" && a.theme != "light" && a.theme.compare(0, 7, "custom:") != 0) {
                std::fprintf(stderr, "--theme wants system, dark, light or custom:NAME, got '%s'\n", a.theme.c_str());
                return 2;
            }
        }
        else if (!std::strcmp(s, "--no-content")) a.noContent = true;
        else if (!std::strcmp(s, "--boot-bios")) {
            a.bootBios = need(s);
            if (a.bootBios != "cart" && a.bootBios != "cd") {
                std::fprintf(stderr, "--boot-bios wants cart or cd, got '%s'\n", a.bootBios.c_str());
                return 2;
            }
            a.noContent = true;
        }
        else if (!std::strcmp(s, "--cart-bios")) a.cartBios = need(s);
        else if (!std::strcmp(s, "--cd-bios")) a.cdBios = need(s);
        else if (!std::strcmp(s, "--expect-bios")) {
            std::string v = need(s);
            size_t c = v.find(':');
            std::string role = c == std::string::npos ? "" : v.substr(0, c), src = c == std::string::npos ? "" : v.substr(c + 1);
            if ((role != "cart" && role != "cd") || (src != "builtin" && src != "system" && src != "file")) {
                std::fprintf(stderr, "--expect-bios wants cart|cd:builtin|system|file, got '%s'\n", v.c_str());
                return 2;
            }
            a.expectBios.push_back(v);
        }
        else if (!std::strcmp(s, "--verbose")) a.verbose = true;
        // The original Virtual Jaguar's Alpine-board mode, which JagStudio 1.11's build.bat passes after
        // the image (#1228): boot without the BIOS, as an Alpine board did.  Same as
        // --option virtualjaguar_bios=disabled (HLE) for this run; a later --option still wins.
        else if (!std::strcmp(s, "--alpine")) a.options.emplace_back("virtualjaguar_bios", "disabled");
        else if (!std::strcmp(s, "--dump-native-menu")) a.dumpNativeMenu = true;
        else if (!std::strcmp(s, "--ra-mock")) a.raMock = need(s);
        else if (!std::strcmp(s, "--ra-hardcore")) a.raHardcore = true;
        else if (!std::strcmp(s, "--ra-poke")) {
            std::string v = need(s);
            size_t c = v.find(':');
            if (c == std::string::npos || c == 0) {
                std::fprintf(stderr, "--ra-poke wants FRAME:CODE, got '%s'\n", v.c_str());
                return 2;
            }
            a.raPokes.emplace_back((unsigned)std::strtoul(v.c_str(), nullptr, 10), v.substr(c + 1));
        }
        else if (!std::strcmp(s, "--ra-expect-unlock")) a.raExpectUnlock.push_back((unsigned)std::strtoul(need(s), nullptr, 10));
        else if (!std::strcmp(s, "--ra-expect-no-unlock")) a.raExpectNoUnlock.push_back((unsigned)std::strtoul(need(s), nullptr, 10));
        else if (!std::strcmp(s, "--ra-expect-request")) a.raExpectRequests.emplace_back(need(s));
        else if (!std::strcmp(s, "--ra-expect-hash")) a.raExpectHash = need(s);
        else if (!std::strcmp(s, "--ra-expect-load-error")) a.raExpectLoadError = true;
        else if (!std::strcmp(s, "--ra-expect-hardcore")) a.raExpectHardcore = true;
        else if (!std::strcmp(s, "--ra-expect-softcore")) a.raExpectSoftcore = true;
        else if (!std::strcmp(s, "--ra-expect-blocked")) a.raExpectBlocked = true;
        else if (!std::strcmp(s, "--ra-step")) {
            std::string v = need(s);
            size_t c = v.find(':');
            if (c == std::string::npos || c == 0) {
                std::fprintf(stderr, "--ra-step wants FRAME:ACTION, got '%s'\n", v.c_str());
                return 2;
            }
            a.raSteps.emplace_back((unsigned)std::strtoul(v.c_str(), nullptr, 10), v.substr(c + 1));
        }
        else if (!std::strcmp(s, "--ra-expect-notice")) a.raExpectNotice.emplace_back(need(s));
        else if (!std::strcmp(s, "--ra-login-at")) a.raLoginAt = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--ra-expect-reset")) a.raExpectReset = (int)std::strtol(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--print-controls")) a.printControls = true;
        else if (!std::strcmp(s, "--expect-controls-overlay")) {
            std::string v = need(s);
            if (v != "shown" && v != "hidden") {
                std::fprintf(stderr, "--expect-controls-overlay wants shown or hidden, got '%s'\n", v.c_str());
                return 2;
            }
            a.expectControls = v == "shown" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--tv-test-script")) a.tvTestScript = need(s);
#ifdef VJ_HAVE_NEURO
        else if (!std::strcmp(s, "--neuro")) a.neuroUrl = need(s);
#endif
        else if (!std::strcmp(s, "--netplay")) a.netplay.role = need(s);
        else if (!std::strcmp(s, "--netplay-addr")) a.netplay.address = need(s);
        else if (!std::strcmp(s, "--netplay-device")) a.netplay.device = need(s);
        else if (!std::strcmp(s, "--netplay-port")) a.netplay.port = (int)std::strtol(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--netplay-expect-link")) a.netplay.expectLinkSec = std::strtod(need(s), nullptr);
        else if (!std::strcmp(s, "--netplay-expect-discovery")) a.netplay.expectDiscoverySec = std::strtod(need(s), nullptr);
        else if (!std::strcmp(s, "--frames")) a.frames = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--expect-hash")) a.expectHash = need(s);
        else if (!std::strcmp(s, "--perf-frames")) a.perfFrames = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--perf-gpu")) a.perfGpu = true;
        else if (!std::strcmp(s, "--perf-pause")) a.perfPause = true;
        else if (!std::strcmp(s, "--perf-halt")) a.perfHalt = true;
        else if (!std::strcmp(s, "--emu-thread")) {
            const std::string v = need(s);
            if (v != "on" && v != "off") {
                std::fprintf(stderr, "--emu-thread wants on or off, got '%s'\n", v.c_str());
                return 2;
            }
            a.emuThread = v == "on" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--perf-input")) a.perfInput = true;
        else if (!std::strcmp(s, "--late-latch")) {
            const std::string v = need(s);
            if (v != "on" && v != "off") {
                std::fprintf(stderr, "--late-latch wants on or off, got '%s'\n", v.c_str());
                return 2;
            }
            a.lateLatch = v == "on" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--pacing")) {
            const std::string v = need(s);
            if (v != "jaguar" && v != "display") {
                std::fprintf(stderr, "--pacing wants jaguar or display, got '%s'\n", v.c_str());
                return 2;
            }
            a.pacing = v == "display" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--pace-steer")) {
            const std::string v = need(s);
            if (v != "on" && v != "off") {
                std::fprintf(stderr, "--pace-steer wants on or off, got '%s'\n", v.c_str());
                return 2;
            }
            a.paceSteer = v == "on" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--emu-wake")) {
            const std::string v = need(s);
            if (v != "precise" && v != "plain") {
                std::fprintf(stderr, "--emu-wake wants precise or plain, got '%s'\n", v.c_str());
                return 2;
            }
            a.emuWake = v == "precise" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--emu-priority")) {
            const std::string v = need(s);
            if (v != "realtime" && v != "normal") {
                std::fprintf(stderr, "--emu-priority wants realtime or normal, got '%s'\n", v.c_str());
                return 2;
            }
            a.emuPriority = v == "realtime" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--latch-wake")) {
            const std::string v = need(s);
            if (v != "timer" && v != "plain") {
                std::fprintf(stderr, "--latch-wake wants timer or plain, got '%s'\n", v.c_str());
                return 2;
            }
            a.latchWake = v == "timer" ? 1 : 0;
        }
        else if (!std::strcmp(s, "--perf-no-reuse")) a.perfNoReuse = true;
        else if (!std::strcmp(s, "--perf-shader-out")) {
            unsigned w = 0, h = 0;
            if (std::sscanf(need(s), "%ux%u", &w, &h) != 2 || !w || !h) {
                std::fprintf(stderr, "--perf-shader-out wants WxH\n");
                return 2;
            }
            a.perfShaderW = w;
            a.perfShaderH = h;
        }
        else if (!std::strcmp(s, "--screenshot")) a.screenshot = need(s);
        else if (!std::strcmp(s, "--screenshot-frame")) a.screenshotFrame = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--screenshot-emu-frames")) a.screenshotEmuFrames = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--break-at-boot")) a.breakAtBoot = true;
        else if (!std::strcmp(s, "--reload-on-change")) a.reloadOnChange = true;
        else if (!std::strcmp(s, "--break")) a.breaks.emplace_back(need(s));
        else if (!std::strcmp(s, "--watch")) a.watch = need(s);
        else if (!std::strcmp(s, "--symbols")) a.symbols = need(s);
        else if (!std::strcmp(s, "--listing")) a.listing = need(s);
        else if (!std::strcmp(s, "--show-window")) a.showWindow = need(s);
        else if (!std::strcmp(s, "--ui-scale")) a.uiScale = (float)std::strtod(need(s), nullptr);
        else if (!std::strcmp(s, "--low-dpi")) a.lowDpi = true;
        else if (!std::strcmp(s, "--pixel-density")) a.pixelDensity = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--font")) a.font = need(s);
        else if (!std::strcmp(s, "--font-then")) a.fontThen = need(s);
        else if (!std::strcmp(s, "--state-roundtrip")) a.stateRoundtrip = true;
        else if (!std::strcmp(s, "--disc-swap")) a.discSwap = need(s);
        else if (!std::strcmp(s, "--disc-insert")) a.discInsert = need(s);
        else if (!std::strcmp(s, "--expect-discs")) a.expectDiscs = (unsigned)std::strtoul(need(s), nullptr, 10);
        else if (!std::strcmp(s, "--allow-blank")) a.allowBlank = true;
        else if (!std::strcmp(s, "--dump-frame")) a.dumpFrame = need(s);
#ifdef VJ_MAC_APP_STORE
        // The Store edition records with the macOS encoder; batch export runs ffmpeg, which its sandbox cannot.
        else if (!std::strcmp(s, "--stream")) {
            std::fprintf(stderr, "streaming is not available in the Mac App Store build\n");
            return 2;
        }
        else if (!std::strncmp(s, "--export", 8)) {
            std::fprintf(stderr, "exporting recordings is not available in the Mac App Store build\n");
            return 2;
        }
        else if (!std::strcmp(s, "--record-ui-test")) {
            std::fprintf(stderr, "--record-ui-test is not available in the Mac App Store build\n");
            return 2;
        }
#else
        else if (!std::strcmp(s, "--stream")) a.stream = need(s);   // the ingest address WITHOUT a key: the key is VJ_STREAM_KEY or the stored one
        else if (!std::strcmp(s, "--export")) a.exportFiles.emplace_back(need(s));
        else if (!std::strcmp(s, "--export-preset")) a.exportPresets.emplace_back(need(s));
        else if (!std::strcmp(s, "--export-dir")) a.exportDir = need(s);
        else if (!std::strcmp(s, "--export-shader")) a.exportShaders.emplace_back(need(s));
        else if (!std::strcmp(s, "--export-shader-size")) a.exportShaderSize = need(s);
        else if (!std::strcmp(s, "--record-ui-test")) a.recordUiTest = need(s);
#endif
        else if (!std::strcmp(s, "--record")) a.record = need(s);
        else if (!std::strcmp(s, "--record-preset")) { a.recordPreset = need(s); a.recordPresetGiven = true; }
        else if (!std::strcmp(s, "--record-backend")) {
            a.recordBackend = need(s);
#ifdef VJ_MAC_APP_STORE
            if (a.recordBackend == "ffmpeg") {
                std::fprintf(stderr, "--record-backend ffmpeg is not available in the Mac App Store build (it records with the macOS encoder)\n");
                return 2;
            }
#endif
            if (a.recordBackend != "auto" && a.recordBackend != "ffmpeg" && a.recordBackend != "os" && a.recordBackend != "null") {
                std::fprintf(stderr, "--record-backend wants auto, ffmpeg, os or null, got '%s'\n", a.recordBackend.c_str());
                return 2;
            }
        }
        else if (!std::strcmp(s, "--record-overlay")) { a.recordOverlay = need(s); a.recordOverlayGiven = true; }
        else if (!std::strcmp(s, "--record-source")) {
            a.recordSource = need(s);
            a.recordSourceGiven = true;
            if (a.recordSource != "game" && a.recordSource != "shader") {
                std::fprintf(stderr, "--record-source wants game or shader, got '%s'\n", a.recordSource.c_str());
                return 2;
            }
        }
        else if (!std::strcmp(s, "--data-dir")) a.dataDir = need(s);
        else if (!std::strcmp(s, "--cheats-dir")) a.cheatsDir = need(s);
        else if (!std::strcmp(s, "--cheat-set")) a.cheatSet = need(s);
        else if (!std::strcmp(s, "--cheat-on")) a.cheatOn.emplace_back(need(s));
        else if (!std::strcmp(s, "--cheat-once")) a.cheatOnceCodes.emplace_back(need(s));
        else if (!std::strcmp(s, "--cheat")) a.cheatCodes.emplace_back(need(s));
        else if (!std::strcmp(s, "--cheats-community-install")) a.cheatsCommunityInstall = true;
        else if (!std::strcmp(s, "--expect-ram")) {
            std::string kv = need(s);
            size_t eq = kv.find('=');
            char *e1 = nullptr, *e2 = nullptr;
            unsigned long addr = 0, val = 0;
            if (eq != std::string::npos) {
                addr = std::strtoul(kv.c_str(), &e1, 16);
                val = std::strtoul(kv.c_str() + eq + 1, &e2, 16);
            }
            if (eq == std::string::npos || e1 != kv.c_str() + eq || !*(kv.c_str() + eq + 1) || *e2 || val > 0xFF) {
                std::fprintf(stderr, "--expect-ram wants ADDR=VV (hex, one byte), got '%s'\n", kv.c_str());
                return 2;
            }
            a.expectRam.emplace_back((uint32_t)addr, (uint8_t)val);
        }
        else if (!std::strcmp(s, "--option")) {
            std::string kv = need(s);
            size_t eq = kv.find('=');
            if (eq == std::string::npos) {
                std::fprintf(stderr, "--option wants KEY=VALUE, got '%s'\n", kv.c_str());
                return 2;
            }
            a.options.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        } else if (s[0] == '-' && s[1]) {
            std::fprintf(stderr, "unknown option %s (try --help)\n", s);
            return 2;
        } else {
            a.content.emplace_back(s);
        }
    }
    if (!a.record.empty() || a.recordPresetGiven) {
        // The name of the file is checked against the preset the run will use.  A window uses --record-preset or else the preset
        // saved in Settings, which is not known here: it checks when the recording starts (record_ui.cpp).
        const bool checkName = a.headless || a.recordPresetGiven;
        bool known = false;
        for (const vj::rec::Preset& p : vj::rec::builtinPresets()) {
            if (p.name != a.recordPreset) continue;
            known = true;
            std::string err;   // the null backend writes nothing: any name will do
            if (checkName && !a.record.empty() && a.recordBackend != "null" && !vj::rec::applyContainerExtension(a.record, p, err)) {
                std::fprintf(stderr, "%s\n", err.c_str());
                return 2;
            }
        }
        if (!known) {
            std::fprintf(stderr, "unknown --record-preset '%s'\n", a.recordPreset.c_str());
            return 2;
        }
    }
#ifndef VJ_MAC_APP_STORE
    if (!a.stream.empty()) {
        // The address is checked here, and the message never repeats it (it may have been pasted with a key in it).
        const std::string why = vj::rec::serverProblem(a.stream);
        if (!why.empty()) {
            std::fprintf(stderr, "--stream: %s\n", why.c_str());
            return 2;
        }
        const std::string warn = vj::rec::serverWarning(a.stream);
        if (!warn.empty()) std::fprintf(stderr, "warning: --stream: %s\n", warn.c_str());   // (never repeats the address)
        if (!a.record.empty()) {
            std::fprintf(stderr, "--stream does not go with --record: one session at a time\n");
            return 2;
        }
    }
    if (a.exportFiles.empty() && (!a.exportPresets.empty() || !a.exportDir.empty())) {
        std::fprintf(stderr, "--export-preset and --export-dir need --export FILE\n");
        return 2;
    }
    if (a.exportFiles.empty() && (!a.exportShaders.empty() || !a.exportShaderSize.empty())) {
        std::fprintf(stderr, "--export-shader and --export-shader-size need --export FILE\n");
        return 2;
    }
    for (const std::string& f : a.exportFiles) {
        if (f.empty()) {
            std::fprintf(stderr, "--export wants a file name, and the one given is empty\n");
            return 2;
        }
    }
    if (!a.exportShaderSize.empty()) {
        vj::rec::ShaderOutputSize size;
        std::string serr;
        if (!vj::rec::parseShaderSizeText(a.exportShaderSize, size, serr)) {
            std::fprintf(stderr, "--export-shader-size: %s\n", serr.c_str());
            return 2;
        }
    }
    if (!a.exportShaders.empty() && a.headless) {
        std::fprintf(stderr, "--export-shader needs a window\n");
        return 2;
    }
    if (!a.exportFiles.empty()) {
        if (!a.record.empty() || !a.stream.empty() || a.recordPresetGiven || a.recordSourceGiven || a.recordOverlayGiven || !a.recordUiTest.empty() || !a.content.empty() || a.noContent) {
            std::fprintf(stderr, "--export runs on its own: give it no game and no --record or --stream flags\n");
            return 2;
        }
        // The flags of a game run would be dropped without a word: say so instead.
        if (!a.screenshot.empty() || !a.dumpFrame.empty() || a.stateRoundtrip || !a.discSwap.empty() || !a.discInsert.empty() ||
            !a.expectHash.empty() || !a.expectBios.empty() || !a.tvTestScript.empty() || a.printControls || a.perfFrames || !a.cheatSet.empty() ||
            !a.cheatOn.empty() || !a.cheatCodes.empty() || !a.cheatOnceCodes.empty() || !a.showWindow.empty() || !a.breaks.empty() || a.dumpNativeMenu) {
            std::fprintf(stderr, "--export runs on its own: the flags of a game run (--screenshot, --dump-frame, --expect-*, --tv-test-script, --cheat*, --break, ...) do nothing with it\n");
            return 2;
        }
        if (a.exportShaders.empty()) a.headless = true;   // no window: exporting needs none (a shader needs a graphics context: runExport makes a hidden one)
    }
#endif
    if (!a.recordUiTest.empty() && (!a.headless || !a.record.empty())) {
        std::fprintf(stderr, "--record-ui-test is a headless check and does not go with --record\n");
        return 2;
    }
    if (a.recordOverlayGiven && a.recordOverlay.empty()) {
        std::fprintf(stderr, "--record-overlay needs the name of an overlay set, or none\n");
        return 2;
    }
    if (a.recordOverlayGiven && a.record.empty() && a.stream.empty()) {
        std::fprintf(stderr, "--record-overlay goes with --record or --stream\n");
        return 2;
    }
    if (a.recordSource == "shader" && a.headless) {
        std::fprintf(stderr, "--record-source shader needs a window\n");
        return 2;
    }
    if (a.showHelp) {
        usage(argv[0]);
        return 0;
    }
    if (a.showVersion) {
        std::printf("Virtual Jaguar %s\n", VJ_APP_VERSION);
        return 0;
    }
    if (a.dumpNativeMenu) return vj::platform::dumpNativeMenu();
    int result = 1;
    std::string graphicsError, dataDir;
    {
        vj::App app;
        result = app.run(a);
        graphicsError = app.graphicsStartupError;
        dataDir = app.paths.root;
    } // Release workers, streams and the instance lock before the software retry.
    if (!graphicsError.empty()) {
        const bool exportRun = !a.exportFiles.empty();
        const bool retried = vj::retrySoftwareOpenGL(argc, argv, dataDir, result);
        if (retried) return result;
        // A command line job reports on stderr (already done) and exits; a dialog would wait for a person who is not there.
        if (!exportRun) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Virtual Jaguar graphics initialization", graphicsError.c_str(), nullptr);
    }
    return result;
}
