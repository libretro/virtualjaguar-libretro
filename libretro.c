#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libretro.h>

#include <libretro_core_options.h>
#include <streams/file_stream.h>
#include <compat/posix_string.h>
#include <compat/strl.h>

/* Forward declarations for file stream functions used in CD BIOS loading.
 * These come from libretro-common/streams/file_stream.c. */
RFILE* rfopen(const char *path, const char *mode);
int rfclose(RFILE* stream);
int64_t rfseek(RFILE* stream, int64_t offset, int origin);
int64_t rftell(RFILE* stream);
int64_t rfread(void* buffer, size_t elem_size, size_t elem_count, RFILE* stream);

#include "cheat.h"
#include "crash_detect.h"
#include "vj_frontend_ext.h"
#include "perf_iface.h"
#include "vjtrace.h"
#include "crc32.h"
#include "biosdb.h"
#include "bus_arbiter.h"
#include "bus_timeline.h"
#include "bus_profile.h"
#include "hotspot.h"
#include "bus_trace.h"
#include "perf_advisor.h"
#include "op.h"
#include "file.h"
#include "jagbios.h"
#include "jagbios_m.h"
#include "budboot/budboot.h"
#include "jagcdbios.h"
#include "jagdevcdbios.h"
#include "jaguar.h"
#include "cdintf.h"
#include "instr_trace.h"
#include "cdrom.h"
#include "jagcd_boot.h"
#include "jagcd_hle.h"
#include "dac.h"
#include "dsp.h"
#include "jlink.h"
#include "jlink_discover.h"
#include "jlink_netpacket.h"
#include "voicechat.h"
#include "uart.h"
#include "joystick.h"
#include "inputdev.h"
#include "paddle.h"
#include "settings.h"
#include "shadowfb.h"
#include "blit_memo.h"
#include "texdump.h"
#include "texreplace.h"
#include "tom.h"
#include "blitter.h"
#include "gpu.h"
#include "eeprom.h"
#include "memtrack.h"
#include "jaggd.h"
#include "nvmbios.h"
#include "vjag_memory.h"
#include "state.h"
#include "titledb.h"
#include "jaggd_fs.h"
#include "titlehook.h"
#include "gdbstub.h"
#include "vjdebug.h"
#include "log.h"
/* CORE_VERSION.  scripts/gen-version-h.sh writes src/core/version.h with
 * the short git rev in it; the Makefile and jni/Android.mk both run it at
 * parse time, so for them the generated header exists and wins.  Build
 * systems that cannot run a script before compiling (the Provenance
 * SwiftPM manifest) have no version.h and used to fail on this include --
 * they fall back to the committed defaults instead.
 *
 * Nested rather than `#if defined(__has_include) && __has_include(...)`:
 * the standard says #if short-circuits, but older preprocessors that lack
 * __has_include can still choke parsing the call in the right-hand
 * operand.  Every compiler without __has_include here is Makefile-driven,
 * so it takes the #else and finds the generated header. */
#if defined(__has_include)
#  if __has_include("version.h")
#    define VJ_HAVE_GENERATED_VERSION_H 1
#  endif
#else
#  define VJ_HAVE_GENERATED_VERSION_H 1
#endif

#ifdef VJ_HAVE_GENERATED_VERSION_H
#include "version.h"          /* generated; defines CORE_VERSION */
#else
#include "version_fallback.h" /* committed defaults; same macros */
#endif

/* Samples (not pairs) handed to the frontend once per field.  These are
 * also the numerator of the advertised sample rate -- see
 * retro_get_system_av_info(). */
#define BUFPAL  1920
#define BUFNTSC 1600
#define BUFMAX 2048

/* File extensions accepted by the core for retro_load_game.
 * Cart types mirror what src/core/file.c::ParseFileType() can identify
 * by sniffing header bytes (sizes/magic), regardless of extension:
 *   j64, jag, rom : standard cart images / JST_ROM / JST_ALPINE
 *   abs           : Removers/aln output, JST_ABS_TYPE1 / TYPE2
 *   cof           : COFF binaries (also routes through JST_ABS_TYPE1)
 *   bin, prg      : conservative headerless raw-homebrew with valid
 *                   68k bootstrap (JST_RAW_BINARY)
 * CD images are path-loaded (need_fullpath); file.c does not sniff them:
 *   cue, cdi, chd : Jaguar CD (CUE/BIN, CDI, CHD).  Bare `iso` is not
 *                   bootable -- see docs/cd-known-issues.md.  CHD needs
 *                   CHSE session tags from a post-2026-08 chdman; see
 *                   docs/jagcd-chd.md. */
#define JAGUAR_VALID_EXTENSIONS "j64|jag|rom|abs|cof|bin|prg|cue|cdi|chd"

/* Framebuffer allocation, in pixels.  Sized for the widest / tallest video
 * mode TOM can be programmed into (TOMWriteWord clamps tomWidth to 1024 and
 * tomHeight to 512), so the buffer never has to be reallocated when the game
 * changes resolution mid-run. */
#define VIDEO_BUFFER_WIDTH   1024
#define VIDEO_BUFFER_HEIGHT  512
#define VIDEO_BUFFER_PIXELS  (VIDEO_BUFFER_WIDTH * VIDEO_BUFFER_HEIGHT)

/* Bounds on what counts as a stale TAIL worth blanking, rather than a sign
 * that TOM and the presented geometry disagree about the video mode.  Both
 * must hold; see the use site in retro_run() for the measurements these are
 * drawn from.  MAX_BLANK_TAIL_ROWS caps the shortfall in absolute rows;
 * MIN_BLANK_COVERAGE_{NUM,DEN} additionally require the frame to be
 * essentially fully rendered, which is the clause that catches the same
 * situation in a short video mode (where a small absolute shortfall can
 * still be most of the screen). */
#define MAX_BLANK_TAIL_ROWS      32
#define MIN_BLANK_COVERAGE_NUM   3
#define MIN_BLANK_COVERAGE_DEN   4

int videoWidth               = 0;
int videoHeight              = 0;
uint32_t *videoBuffer        = NULL;
int game_width               = 0;
int game_height              = 0;

/* Actual videoBuffer allocation in pixels.  VIDEO_BUFFER_PIXELS scaled by
 * N*N when the internal-resolution option is active (N fixed at load; see
 * shadowfb.h).  video_buffer_blank() must cover the real allocation. */
static int video_buffer_alloc_pixels = VIDEO_BUFFER_PIXELS;
/* One-shot latch for the "restart required" notice when the
 * internal-resolution option changes mid-game. */
static int hires_restart_notice_logged = 0;
/* Load-time latches for the boot ROM and PAL options (#858): the option
 * value seen at load, and a one-shot "takes effect on restart" notice. */
static bool bios_option_at_load        = false;
static bool ntsc_option_at_load        = true;
static int  bios_restart_notice_logged = 0;
static int  pal_restart_notice_logged  = 0;
/* Same one-shot latch for the enhancement-hooks gate (issue #370).  Hooks
 * are applied once at content load; toggling mid-session cannot un-patch
 * (reverting would need a saved original the design deliberately does not
 * keep, and would desync anything running), so the change is reported and
 * takes effect on restart. */
static int hook_restart_notice_logged = 0;
/* Widescreen aspect override (#530): presentation metadata only, the
 * emulated framebuffer is untouched, so unlike the resolution/hooks
 * options above this can apply live -- no restart notice needed, just a
 * one-shot SET_GEOMETRY the next retro_run() sees this flag pending. */
static bool widescreen_enabled          = false;
static bool widescreen_geometry_pending = false;

/* Title-scoped, so it has to be re-armed per load exactly like the
 * titledb warning latches -- iOS cannot dlclose the core (#605). */
static void widescreen_reset(void)
{
   widescreen_enabled          = false;
   widescreen_geometry_pending = false;
}

/* GDB remote debug stub (issue #652).  Developer-facing, off by default,
 * latched once at content load exactly like the enhancement-hook gate
 * above -- a "Restart" option must not be settable by a per-title DB
 * row, so it is read raw via environ_cb, never through
 * get_variable_pertitle().  File-scope statics, not retro_run()-local:
 * iOS cannot dlclose the core, so a resident process must not carry a
 * previous title's stub state into the next load -- reset alongside
 * everything else in retro_unload_game() and retro_deinit().
 *
 * Phase 2 moved the session, receive buffer, breakpoint tables and the
 * blocking halt loop into src/debug/gdbtarget.c (GDBTargetOpen/Close/
 * ServicePoll/ResetState) -- this file now owns only what genuinely
 * needs environ_cb: option parsing, the socket lifecycle, and the two
 * OSD banners the design calls out ("shown when the stub is enabled and
 * again when a client attaches -- both are moments we can still reach
 * the frontend"). */
static bool gdb_stub_enabled     = false;
static bool gdb_stub_socket_open = false;
static int  gdb_stub_port        = 2345;
static bool gdb_stub_wait_at_boot = false;

/* Defined further down, right after environ_cb itself is declared --
 * forward-declared here so gdb_stub_service() below can call it. */
static void gdb_stub_show_banner(const char *text);

/* Re-armed on every load/unload exactly like widescreen_reset() above:
 * a fresh title must not inherit a previous session's socket or armed
 * breakpoints. Does NOT call GDBTargetClose() itself -- callers that
 * need the Jaguar-side state disarmed too (unload/deinit) call that
 * explicitly, since a bind-failure path needs only the option flags
 * reset, not a full target-state wipe of a target that was never
 * opened. */
static void gdb_stub_reset(void)
{
   gdb_stub_enabled      = false;
   gdb_stub_socket_open  = false;
   gdb_stub_port         = 2345;
   gdb_stub_wait_at_boot = false;
}

/* Serviced once per frame from the top of retro_run(), and only when the
 * stub is enabled -- with no client attached this is one poll() and a
 * handful of cheap comparisons, bounded and non-blocking, per the
 * design's "near-zero cost when disabled/idle" requirement. Firing a
 * breakpoint does NOT return through here: GDBHalt() (src/debug/
 * gdbtarget.c) blocks in place, deep inside JaguarExecuteNew(), and this
 * function is simply never reached for the remainder of that retro_run()
 * call. The "client attached" banner is fired here, on the edge
 * GDBTargetServicePoll() reports, because this is the only place in the
 * whole stub that can still reach environ_cb. */
static void gdb_stub_service(void)
{
   if (!gdb_stub_enabled || !gdb_stub_socket_open)
      return;

   GDBTargetServicePoll();

   if (GDBSockHasClientAttachEvent())
      gdb_stub_show_banner("GDB client attached -- halts will freeze this frontend");
}

#ifdef VJ_TRACE
/* vjtrace per-session frame counter (see the use site in retro_run()).
 * File-scope, not a retro_run()-local static, so retro_unload_game()/
 * retro_deinit() can reset it: iOS cannot dlclose cores, so a
 * function-local static would keep counting from a previous title
 * instead of restarting the documented frame==1 invariant. */
static uint32_t vjt_frame = 0;
#endif

extern uint16_t eeprom_ram[64];
extern uint16_t cdrom_eeprom_ram[64];
extern uint8_t mtMem[0x20000];
extern uint32_t jaguarMainROMCRC32;
extern void (*eeprom_dirty_cb)(void);

/* Save buffer for RETRO_MEMORY_SAVE_RAM.
 * Regular carts: 128 bytes (64 x 16-bit EEPROM words, big-endian packed),
 *                followed by 128 bytes of CD EEPROM (64 x 16-bit words).
 * Memory Track cart (CRC 0xFDF37F47): mtMem is used directly (128K).
 *
 * EEPROM banks stay in sync on every write via eeprom_dirty_cb, so
 * frontends that cache the pointer always see current EEPROM data.
 * Memory Track is 128 KB; mt_dirty_cb only latches mt_save_buf_dirty so
 * an AT29C010 programming burst does not memcpy the whole chip per byte.
 * mt_flush_save_buf copies at most once per frame (and whenever a SRAM
 * consumer reads the pointer), which is the freshness those frontends
 * need. */
#define EEPROM_SAVE_SIZE    128  /* 64 x 16-bit words, big-endian */
#define CD_EEPROM_SAVE_SIZE 128  /* CD EEPROM: 64 x 16-bit words */
#define MT_SAVE_SIZE        0x20000  /* 128K Memory Track */
/* CD content carries the EEPROM pair AND a Memory Track, so its save buffer
 * is the two EEPROM banks followed by the MT NVRAM.  Keeping the EEPROMs
 * first means the layout stays a prefix of the cart/CD-EEPROM-only one. */
#define CD_SAVE_SIZE        (EEPROM_SAVE_SIZE + CD_EEPROM_SAVE_SIZE + MT_SAVE_SIZE)
static uint8_t eeprom_save_buf[EEPROM_SAVE_SIZE + CD_EEPROM_SAVE_SIZE + MT_SAVE_SIZE];
#define MT_SAVE_OFFSET      (EEPROM_SAVE_SIZE + CD_EEPROM_SAVE_SIZE)
static int mt_save_buf_dirty;
static void eeprom_pack_save_buf(void);
static void eeprom_unpack_save_buf(void);
static void mt_pack_save_buf(void);
static void mt_mark_save_dirty(void);
static void mt_flush_save_buf(void);

static retro_video_refresh_t video_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_environment_t environ_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_log_printf_t vj_log_cb = NULL;

/* GDB stub OSD banner (issue #652) -- see the forward declaration and
 * gdb_stub_service() above for why this lives here, after environ_cb. */
static void gdb_stub_show_banner(const char *text)
{
   struct retro_message_ext gdb_msg;

   memset(&gdb_msg, 0, sizeof(gdb_msg));
   gdb_msg.msg      = text;
   gdb_msg.duration = 4000;
   gdb_msg.priority = 2;
   gdb_msg.level    = RETRO_LOG_INFO;
   gdb_msg.target   = RETRO_MESSAGE_TARGET_OSD;
   gdb_msg.type     = RETRO_MESSAGE_TYPE_NOTIFICATION;
   gdb_msg.progress = -1;
   environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &gdb_msg);
}

static bool libretro_supports_bitmasks = false;
static bool save_data_needs_unpack = false;

/* Keyboard-presence latch (#569/P8).  update_input()'s default (non-remap)
 * path polls 24 keyboard fallback keys per frame; on keyboard-less devices
 * (every phone/TV box) all 24 input_state_cb round trips return 0 forever.
 * The frontend's own keyboard event callback is the cheapest presence
 * signal we have: register it, and only start the per-frame polls after
 * the first key event ever arrives (any key, either edge -- evidence a
 * physical keyboard exists trumps decoding which key it was).  Latch-only,
 * never cleared mid-session, so once a keyboard is seen behavior is
 * bit-identical to the unconditional polling this replaces.  A frontend
 * that declines SET_KEYBOARD_CALLBACK gets the old unconditional polls --
 * the gate must fail open or a declining frontend would lose keyboard
 * input entirely.  The numpad_to_kb path stays gated on its own option
 * (explicitly configuring it is already a "keyboard present" statement),
 * and the voice-chat PTT poll is gated on VoiceChatEnabled(). */
static bool kb_callback_registered = false;
static bool kb_event_seen = false;

static void keyboard_event_cb(bool down, unsigned keycode,
                              uint32_t character, uint16_t key_modifiers)
{
   (void)down;
   (void)keycode;
   (void)character;
   (void)key_modifiers;
   kb_event_seen = true;
}

/* Auto-frameskip (#684) -- the standard libretro pattern (gpsp/snes9x):
 * when the frontend's audio buffer is draining, skip VIDEO PRESENTATION
 * for a frame so a slow host catches up before the buffer underruns.
 * Skipping reuses tomSkipVideoPresent, the same presentation-skip path
 * RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE already drives from retro_run:
 * emulation runs unabridged, only the host XRGB8888 store is bypassed, so
 * this cannot desync savestates, run-ahead or netplay (#400).  NOTHING in
 * this block may ever enter retro_serialize -- it is presentation-only
 * host state.  Frontends that don't implement the buffer-status callback
 * leave retro_audio_buff_active false and every mode degrades to
 * "disabled". */
static unsigned frameskip_type;             /* 0 off / 1 auto / 2 auto_threshold */
static unsigned frameskip_threshold;        /* occupancy percent, type 2 only */
static unsigned frameskip_max          = 3; /* cap on consecutive skips */
static unsigned frameskip_counter;          /* consecutive skips so far */
static int      frameskip_this_frame;       /* this retro_run skipped by frameskip */
static int      frameskip_init_done;
static bool     retro_audio_buff_active;
static unsigned retro_audio_buff_occupancy;
static bool     retro_audio_buff_underrun;
static unsigned frameskip_audio_latency;
static bool     update_audio_latency;

/* Enhancement profile (P9, docs/perf-audit-2026-08.md): the 'auto' profile
 * watches the same frontend audio-buffer signal frameskip consumes, so its
 * registration rides init_frameskip() below.  What init_frameskip() last saw
 * enhancement_watch_wanted() return, so check_variables() can re-run it when
 * the answer changes without thrashing the frontend's audio driver on every
 * unrelated option flip.  Full state + helpers live next to the titledb
 * plumbing further down; this is host-side presentation state and must never
 * enter retro_serialize, same rule as the frameskip block above. */
static int enhancement_watch_registered;
static int enhancement_watch_wanted(void);

/* CD content state. The Tier 1 weak symbols for external_cd_bios[] and
 * cd_bios_loaded_externally are overridden by the strong definitions below. */
static bool jaguar_cd_mode = false;
/* Memory Track presence option (CD only); default on. */
static bool opt_memory_track = true;
static char cd_image_path[4096] = {0};

/* Disk control interface (#651).  DISK_MAX_IMAGES is deliberately
 * generous: no multi-disc Jaguar CD title exists, so in practice the list
 * only ever holds the one disc a frontend handed us after launch. */
#define DISK_MAX_IMAGES 8

static char     disk_image_path[DISK_MAX_IMAGES][4096];
static unsigned disk_num_images;
static unsigned disk_index;
static unsigned disk_initial_index;
static bool     disk_ejected;
bool cd_bios_loaded_externally = false;
uint8_t external_cd_bios[0x40000];  /* 256 KB */

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

/* Frontend-driven: RetroArch calls this once per output frame with the
 * audio buffer's health.  Values are only trusted while active is true
 * (active false = reporting unavailable, e.g. audio driver off). */
static void retro_audio_buff_status_cb(bool active, unsigned occupancy,
      bool underrun_likely)
{
   retro_audio_buff_active    = active;
   retro_audio_buff_occupancy = occupancy;
   retro_audio_buff_underrun  = underrun_likely;
}

/* (Un)register the buffer-status callback to match the current option.
 * Called from check_variables() when the frameskip option changes (which
 * covers both content load and a mid-session menu change).  On frontends
 * that don't implement the environment call the registration fails,
 * retro_audio_buff_active stays false, and every auto mode behaves as
 * "disabled" -- never crashes, never skips blind.  When frameskip is on
 * we also ask for ~6 frames of audio latency (rounded up to the frontend
 * granularity of 32 ms) so the buffer has enough headroom for the
 * occupancy reports to be meaningful; 0 restores frontend defaults.  The
 * actual SET_MINIMUM_AUDIO_LATENCY call is deferred to retro_run() via
 * update_audio_latency, matching gpsp -- the frontend re-inits its audio
 * driver on that call, which is only safe between frames. */
static void init_frameskip(void)
{
   /* The enhancement-profile 'auto' watch (P9) shares this registration:
    * it needs the buffer-status reports even while frameskip is disabled.
    * It never asks for extra audio latency -- that request stays keyed to
    * frameskip alone, because the frontend re-inits its audio driver on
    * the deferred SET_MINIMUM_AUDIO_LATENCY call in retro_run(). */
   int want_watch = enhancement_watch_wanted();

   enhancement_watch_registered = want_watch;
   if (frameskip_type > 0 || want_watch)
   {
      struct retro_audio_buffer_status_callback buf_status_cb;
      buf_status_cb.callback = retro_audio_buff_status_cb;
      if (!environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK,
            &buf_status_cb))
      {
         if (frameskip_type > 0)
            LOG_WRN("[frameskip] frontend does not support the audio buffer "
                    "status callback -- automatic frameskip disabled\n");
         else
            LOG_INF("[perf] frontend does not support the audio buffer "
                    "status callback -- enhancement profile 'auto' keeps "
                    "the per-title enhancement defaults\n");
         retro_audio_buff_active    = false;
         retro_audio_buff_occupancy = 0;
         retro_audio_buff_underrun  = false;
         frameskip_audio_latency    = 0;
      }
      else if (frameskip_type > 0)
      {
         /* 6 frames of headroom at the current video standard. */
         float frame_time_msec = 1000.0f
               / (vjs.hardwareTypeNTSC == 1 ? 60.0f : 50.0f);
         frameskip_audio_latency = (unsigned)((6.0f * frame_time_msec) + 0.5f);
         frameskip_audio_latency = (frameskip_audio_latency + 0x1F) & ~0x1F;
      }
      else
         frameskip_audio_latency = 0;
   }
   else
   {
      environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, NULL);
      retro_audio_buff_active    = false;
      retro_audio_buff_occupancy = 0;
      retro_audio_buff_underrun  = false;
      frameskip_audio_latency    = 0;
   }
   update_audio_latency = true;
}



#define ANALOG_THRESHOLD 20000
#define BUTTON_NONE 21
#define RETRO_DEVICE_ID_JOYPAD_LU 16
#define RETRO_DEVICE_ID_JOYPAD_LD 17
#define RETRO_DEVICE_ID_JOYPAD_LL 18
#define RETRO_DEVICE_ID_JOYPAD_LR 19
#define RETRO_DEVICE_ID_JOYPAD_RU 20
#define RETRO_DEVICE_ID_JOYPAD_RD 21
#define RETRO_DEVICE_ID_JOYPAD_RL 22
#define RETRO_DEVICE_ID_JOYPAD_RR 23
#define RETROPAD_INPUT_COUNT (RETRO_DEVICE_ID_JOYPAD_RR + 1)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static int jag_retropad[2][RETROPAD_INPUT_COUNT];
static int jag_numpad[2][12];
static int numpad_to_kb[2];
static bool show_input_options = true;
/* Content-type-dependent option visibility.  Both default to visible so
 * the options menu is complete before any content is loaded (the type is
 * unknown then, and the user may be configuring ahead of loading). */
static bool content_loaded         = false;
/* No-content boot (RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, issue #646):
 * there is no cartridge, so there is no EEPROM chip for RETRO_MEMORY_SAVE_RAM
 * to expose.  Gates retro_get_memory_size()/retro_get_memory_data() only --
 * everything else keys off jaguar_cd_mode / jaguarCartInserted as before. */
static bool no_game_active         = false;
static bool show_cd_options        = true;
static bool show_cart_options      = true;
/* 16bpp preview interpretation only matters while texture dump is on
 * (#369).  Defaults visible, like the other show_* gates, so the first
 * update_option_visibility() sees a change and hides it while the dump
 * option sits at its disabled default. */
static bool show_texdump_16bpp     = true;
/* Texture replacement (#369 deliverable 2) only means anything when a
 * pack directory exists for the loaded content; hidden otherwise. */
static bool show_texture_replace   = true;
/* Network Link host/port fields (task 3, #467) only mean anything for the
 * direct TCP modes: the client needs somewhere to dial, the server needs a
 * listen port to advertise.  "auto" and "loopback" need neither -- hidden,
 * like the other show_* gates, whenever the resolved mode isn't one that
 * reads them. */
static bool show_netlink_host      = true;
static bool show_netlink_port      = true;
/* Voice-chat dependent options (#485): hidden while the master switch
 * is off so the network category stays quiet by default. */
static bool show_voice_chat_opts   = true;
/* One-shot "push every managed key regardless of its cached show_* prev"
 * flag (task 4, #467).  update_option_visibility() normally only
 * re-pushes SET_CORE_OPTIONS_DISPLAY for a group when that group's
 * show_* flag CHANGES since the cached previous value -- cheap, but
 * wrong immediately after a SET_CORE_OPTIONS_V2 rebuild, which resets
 * every option to visible on the frontend side while every show_* prev
 * in this file still matches current state, so nothing would normally
 * re-push and rows that were hidden (CD-only keys, mouse/rotary/analog
 * tuning, texdump/texreplace, per-port remaps) reappear and stay
 * reappeared.  Set this, then call update_option_visibility(); it reads
 * and clears the flag on entry, so the force applies to exactly the next
 * call. */
static int  visibility_force_push  = 0;
static bool enable_alt_inputs = false;
static uint8_t *joypad_buttons[2] = { joypad0Buttons, joypad1Buttons };

/* ---- non-pad input devices (#428/#429) ------------------------------
 *
 * Subclass IDs for RETRO_ENVIRONMENT_SET_CONTROLLER_INFO.  The mouse is a
 * RETRO_DEVICE_MOUSE subclass because it is a relative-motion pointer;
 * the three subclasses are the three adapter/mouse wiring combinations
 * (docs/jaguar-mouse-adapter-mapping.md section 4d), not three different
 * devices.  Port 2 only -- see inputdev.h.
 *
 * The rotary (#436) is also a RETRO_DEVICE_MOUSE subclass, driven by
 * relative X: that is the established libretro spinner convention and it
 * covers real spinner hardware.  RETRO_DEVICE_ANALOG as an alternate
 * rotary source is deliberately out of scope here (design spec Q4) and
 * belongs with #439's shared analog layer.  Rotary is offered on BOTH
 * ports; unlike the mouse it is a genuine matrix device (inputdev.h). */
#define RETRO_DEVICE_JAG_PAD             RETRO_DEVICE_JOYPAD
#define RETRO_DEVICE_JAG_MOUSE_ST        RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 0)
#define RETRO_DEVICE_JAG_MOUSE_AMIGA     RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 1)
#define RETRO_DEVICE_JAG_MOUSE_AMIGA_AD  RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 2)
#define RETRO_DEVICE_JAG_ROTARY          RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 3)
/* The TR10 bank-switching analog / driving controller (#437) is a
 * RETRO_DEVICE_ANALOG subclass: it is a genuine absolute-stick device.
 * A PLAIN RETRO_DEVICE_ANALOG deliberately maps to the standard pad in
 * retro_set_controller_port_device -- users routinely pick "RetroPad
 * w/ Analog" for stick-to-dpad, and silently swapping the Jaguar pad
 * for a bank-switching peripheral no released title reads would break
 * them.  Only the explicit subclasses attach it. */
#define RETRO_DEVICE_JAG_ANALOG          RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0)
#define RETRO_DEVICE_JAG_DRIVING         RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1)
/* The early-board paddle / analog stick (#505) is a third
 * RETRO_DEVICE_ANALOG subclass, for the same reason: an absolute stick.
 * It is a COMPLETELY DIFFERENT DEVICE from the two above -- those answer
 * the $F14000 matrix, this one feeds the motherboard ADC at $F17C00 (see
 * src/jerry/paddle.h) -- and it is the one with a released consumer,
 * BattleSphere. */
#define RETRO_DEVICE_JAG_PADDLE          RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 2)
/* The 6D controller (#538) is a fourth RETRO_DEVICE_ANALOG subclass: it
 * is an absolute-stick device like the rest, and it wants BOTH sticks
 * plus the analog shoulder pairs, so RETRO_DEVICE_ANALOG is the base
 * type a frontend must bind for it to work at all. */
#define RETRO_DEVICE_JAG_6D              RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 3)
/* The light gun (#438) is a plain RETRO_DEVICE_LIGHTGUN, not a subclass:
 * there is only one Jaguar gun wiring and frontends bind their gun/mouse
 * pointer to the base type.  Port 1 only -- TR10 puts the LP pin there
 * and nowhere else (inputdev.h). */
#define RETRO_DEVICE_JAG_LIGHTGUN        RETRO_DEVICE_LIGHTGUN
/* The Team Tap (#513) is a RETRO_DEVICE_JOYPAD subclass, not one of the
 * MOUSE/ANALOG families: everything behind it is a standard Jaguar pad
 * (TR10 -- the adapter rewrites sockets 1-3 row codes into socket-0 codes
 * so "those controllers will only see socket 0 row codes"), so the port
 * really is carrying joypads.  It is NOT an InputDevType: the device
 * layer models one peripheral per PORT, and the tap is a row-decode
 * change that leaves four ordinary pads on the far side.  Offered on both
 * ports -- TR10 allows one adapter per port, eight pads total. */
#define RETRO_DEVICE_JAG_TEAMTAP         RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0)

/* Device the frontend explicitly selected via
 * retro_set_controller_port_device, or INPUTDEV_PAD when it never did.
 * An explicit frontend selection outranks the core option (a frontend
 * that sets a port device is making a deliberate statement); otherwise
 * the option decides.  Not serialized: option/frontend derived.
 *
 * The Team Tap rides alongside as a bool rather than an InputDevType
 * value, but is resolved by the SAME code at every step -- one option
 * key, one frontend claim, one apply_port_device().  Splitting the two
 * resolutions is the bug apply_port_device() already documents: a fact
 * about a port derived in two places leaves the port running on the
 * stale one until something unrelated happens to fix it. */
static InputDevType port_device_frontend[2] = { INPUTDEV_PAD, INPUTDEV_PAD };
static bool         port_teamtap_frontend[2]= { false, false };
static bool         port_device_forced[2]   = { false, false };
/* Pro Controller preset (#514).  The device is electrically an ordinary
 * standard pad -- its five extra buttons alias onto keypad 4/6/7/8/9, a
 * fact recovered from Atari's own SDK header and developer newsletter
 * (docs/teamtap-procontroller-spike.md section 9), NOT from the TR10
 * manual set, which never mentions the device at all.  There is no new
 * controller-type identifier and no new register surface for
 * SET_CONTROLLER_INFO/InputDevType to dispatch on, so unlike the mouse,
 * rotary, analog/driving and paddle above this does not get its own
 * InputDevType: it rides the ordinary INPUTDEV_PAD resolved by
 * p1_device_from_option()/p2_device_from_option(), and this flag only
 * decides which five RetroPad buttons update_input()'s legacy pad path
 * targets.  Selected via the SAME "Controller Type" option as every
 * other per-port device ("pad_pro"), default off, so an unmodified pad
 * is untouched -- see p1_pro_controller_from_option(). */
static bool         pro_controller[2]       = { false, false };
/* Device actually attached, so the resolution is logged only when it
 * changes rather than on every check_variables() call. */
static InputDevType port_device_active[2]   = { INPUTDEV_PAD, INPUTDEV_PAD };
static bool         port_teamtap_active[2]  = { false, false };
static bool         show_mouse_options      = true;
static bool         show_rotary_options     = true;
/* Sensitivity ladders, Q8 (256 == 1.0).  Kept separate because a spinner
 * and a mouse want very different multipliers; the per-port scale is
 * whichever one matches the device actually attached to that port. */
static int32_t      mouse_scale_q8          = 256;
static int32_t      rotary_scale_q8         = 256;

/* Per-axis tuning (#439), resolved from the options and applied to
 * whichever device is actually in each port -- the same "one ladder per
 * device kind, selected by what is plugged in" shape as the scales above.
 * A rotary is one wheel, so it has a single tune and no Y entry.
 *
 * Held as raw ints rather than axis_tune structs because libretro.c has no
 * business knowing that layout; InputDevSetTune() clamps and stores them.
 * Index 0 is X, index 1 is Y, matching INPUTDEV_AXIS_*. */
static int32_t      mouse_deadzone[2]       = { 0, 0 };
static int32_t      mouse_offset[2]         = { 0, 0 };
static int32_t      mouse_exponent_q8[2]    = { 256, 256 };
static int32_t      rotary_deadzone         = 0;
static int32_t      rotary_offset           = 0;
static int32_t      rotary_exponent_q8      = 256;
/* Analog / driving controller ladder (#437).  Shared by both ports like
 * the rotary's, and in ADC counts (127 = full deflection) rather than
 * host units per poll -- the tuning runs in the device's own 8-bit
 * domain, see inputdev_analog_byte().  No sensitivity entry: on an
 * absolute axis a linear gain only trades range for saturation, and the
 * response exponent is the control that actually shapes it. */
static int32_t      analog_deadzone[2]      = { 0, 0 };
static int32_t      analog_offset[2]        = { 0, 0 };
static int32_t      analog_exponent_q8[2]   = { 256, 256 };
static bool         show_analog_options     = true;

/* Has this port actually received non-zero mouse state from the frontend?
 *
 * THE RULE: selecting a mouse must never leave the port with no working
 * input.  A frontend that does not route mouse state to the port (it never
 * called retro_set_controller_port_device with a mouse, the user has no
 * mouse, or the port is mapped to a gamepad) would otherwise lose BOTH
 * devices -- the pad because update_input() suppresses it, and the mouse
 * because nothing ever feeds it.  So the pad suppression is deferred until
 * the mouse has proven live, i.e. until the frontend reports a non-zero
 * delta or a button.  Until then port 2 keeps its RetroPad.
 *
 * Once live it stays suppressed for the rest of the session (or until the
 * device type changes, which clears this): a mouse that has moved once is
 * a mouse the frontend is routing, and letting a pad drive the same six
 * lines at that point is the ambiguity the suppression exists to prevent.
 *
 * A ROTARY PORT DELIBERATELY DOES NOT USE THIS, and that is not an
 * oversight to "fix" later.  The rule exists because a mouse port loses
 * BOTH devices; a rotary port loses neither -- it withholds only U/D/L/R
 * and keeps A/B/C/Option/Pause and the keypad on the RetroPad, so a
 * frontend that routes no mouse state still leaves the port usable.  (In
 * particular Tempest 2000's rotary unlock, Option then Pause on both
 * controllers, is entirely buttons and works with no spinner routed.)
 * Deferring the rotary's four-slot withholding would instead mean an
 * un-serialized flag that test_savestate's exact-replay assertion has to
 * reason around, for a failure mode that cannot occur.
 *
 * DELIBERATELY NOT SERIALIZED, for the same reason inputdev.h gives for
 * the device type and the sensitivity scale: this is a fact about how the
 * HOST is routing input, not about the emulated machine, and restoring it
 * from a state would let a stale state fight the current session.  The
 * asymmetry with the v12 chunk is bounded and benign -- a state saved
 * while the mouse was live loads with port 2's pad un-suppressed until
 * the mouse next moves, i.e. at most a frame of pad contribution, and
 * only if the frontend is routing a pad there at all.
 *
 * File-scope static -- reset in retro_deinit (iOS cannot dlclose a core). */
static bool         inputdev_live[2]        = { false, false };

/* One-shot savestate headroom report (retro_serialize).  File-scope rather
 * than function-local so retro_deinit can put it back. */
static bool         headroom_logged         = false;

static const char *inputdev_type_name(InputDevType t)
{
   switch (t)
   {
      case INPUTDEV_MOUSE_ST:            return "Atari ST / PS2 mouse";
      case INPUTDEV_MOUSE_AMIGA_ADAPTER: return "Amiga mouse (Amiga adapter)";
      case INPUTDEV_MOUSE_AMIGA_ON_ST:   return "Amiga mouse (ST adapter)";
      case INPUTDEV_ROTARY:              return "Tempest rotary";
      case INPUTDEV_ANALOG:              return "Analog joystick (bank-switching)";
      case INPUTDEV_DRIVING:             return "Driving controller (bank-switching)";
      case INPUTDEV_LIGHTGUN:            return "light gun";
      case INPUTDEV_PADDLE:              return "Paddle / analog stick (motherboard ADC)";
      case INPUTDEV_6D:                  return "6D controller (bank-switching)";
      default:                           break;
   }
   return "standard joypad";
}

static bool inputdev_is_mouse_type(InputDevType t)
{
   return (t == INPUTDEV_MOUSE_ST
           || t == INPUTDEV_MOUSE_AMIGA_ADAPTER
           || t == INPUTDEV_MOUSE_AMIGA_ON_ST);
}

static bool inputdev_is_analog_type(InputDevType t)
{
   return (t == INPUTDEV_ANALOG || t == INPUTDEV_DRIVING);
}

/* Absolute-stick devices, i.e. everything sourced from RETRO_DEVICE_ANALOG
 * and tuned through the shared absolute path.  The paddle (#505) reaches
 * the machine by a completely different route from the two bank-switching
 * types -- hence the separate predicate above, which must keep meaning
 * "answers the $F14000 matrix" -- but it wants the SAME tuning ladder and
 * the same option group, because to the user it is the same wrist. */
static bool inputdev_is_abs_stick_type(InputDevType t)
{
   return (inputdev_is_analog_type(t) || t == INPUTDEV_PADDLE
           || t == INPUTDEV_6D);
}

/* Push the sensitivity ladder AND the per-axis tuning (#439) that belong to
 * whatever device is currently in `port`.
 *
 * The two are resolved together, in one function called from both paths,
 * because they are selected by the same fact -- what is plugged into the
 * port -- and a second place that picks between the two devices' ladders is
 * exactly how the bug documented in apply_port_device() came about.
 *
 * IT CAN RUN BEFORE THE OPTIONS HAVE EVER BEEN READ.  The frontend may
 * call retro_set_controller_port_device() before retro_load_game(), and
 * that path reaches here without passing through check_variables().  The
 * statics then still hold their initialisers, which are deliberately the
 * IDENTITY (and retro_deinit puts them back), so the worst case is a
 * device that runs untuned until retro_load_game's own check_variables()
 * resolves it a moment later.  Any future static added here must keep that
 * property: its initialiser has to be a safe value, not a sentinel. */
static void apply_port_tuning(int port)
{
   if (inputdev_is_abs_stick_type(InputDevGetType(port)))
   {
      /* The analog device has no sensitivity ladder (see the statics),
       * but the port scale is still pinned to unity so an analog ->
       * mouse/rotary switch cannot inherit a stale multiplier -- the
       * same hygiene the rotary branch applies to its unused Y tune. */
      InputDevSetScale(port, 256);
      InputDevSetTune(port, INPUTDEV_AXIS_X, analog_deadzone[0],
                      analog_offset[0], analog_exponent_q8[0]);
      InputDevSetTune(port, INPUTDEV_AXIS_Y, analog_deadzone[1],
                      analog_offset[1], analog_exponent_q8[1]);
   }
   else if (InputDevGetType(port) == INPUTDEV_ROTARY)
   {
      InputDevSetScale(port, rotary_scale_q8);
      /* A rotary is one wheel and never reads its Y tune, but both axes are
       * set so a rotary -> mouse switch on port 2 cannot inherit a stale Y
       * tune from whatever was configured before. */
      InputDevSetTune(port, INPUTDEV_AXIS_X, rotary_deadzone,
                      rotary_offset, rotary_exponent_q8);
      InputDevSetTune(port, INPUTDEV_AXIS_Y, rotary_deadzone,
                      rotary_offset, rotary_exponent_q8);
   }
   else
   {
      InputDevSetScale(port, mouse_scale_q8);
      InputDevSetTune(port, INPUTDEV_AXIS_X, mouse_deadzone[0],
                      mouse_offset[0], mouse_exponent_q8[0]);
      InputDevSetTune(port, INPUTDEV_AXIS_Y, mouse_deadzone[1],
                      mouse_offset[1], mouse_exponent_q8[1]);
   }
}

static void apply_port_device(int port, InputDevType type, bool teamtap)
{
   InputDevSetType(port, type);

   /* Read back: InputDevSetType refuses a mouse on port 1, so the
    * resolved type is whatever it actually accepted. */
   type = InputDevGetType(port);

   /* A Team Tap and a non-pad peripheral are the same physical socket, so
    * they are mutually exclusive and the device wins (nothing can select
    * both through the option -- one key, one value -- but a frontend
    * claim and the option can arrive from different directions).  TR10
    * puts standard controllers behind the adapter only: reads work, but
    * "software control of advanced features like rumble motors, force
    * feedback and analogue/digital mode will not be possible", so a
    * mouse or rotary in a tap socket is a deliberate non-goal.  Resolving
    * it here, in the one function both callers go through, is what stops
    * the two from ever disagreeing. */
   if (type != INPUTDEV_PAD)
      teamtap = false;

   JoystickSetTeamTap(port, teamtap);

   if (teamtap != port_teamtap_active[port])
   {
      port_teamtap_active[port] = teamtap;
      LOG_INF("[input] port %d: Team Tap %s\n", port + 1,
              teamtap ? "attached (4 sockets)" : "detached");
   }

   if (type != port_device_active[port])
   {
      port_device_active[port] = type;
      /* A new device has to earn the port back (see inputdev_live). */
      inputdev_live[port]      = false;
      /* Re-resolve the ladders for the device now in the port.
       * The rotary and the mouse have separate options because a spinner
       * and a mouse want very different multipliers, and until this line
       * existed the only place that picked between them was
       * check_variables().  So switching a port to "Rotary (Tempest)"
       * from RetroArch's Controls menu -- which reaches
       * retro_set_controller_port_device, not GET_VARIABLE_UPDATE -- left
       * the port running at the OTHER ladder's multiplier until the next
       * core-option change happened to fix it.  Invisible at defaults
       * (both ladders are 256) and self-healing, but real.
       *
       * The statics hold their last resolved values here; on the
       * check_variables() path the loop after the ladders recomputes them
       * and calls apply_port_tuning again anyway, so this is at worst one
       * redundant pass there. */
      apply_port_tuning(port);
      if (type != INPUTDEV_PAD)
         LOG_INF("[input] port %d: %s attached\n", port + 1,
                 inputdev_type_name(type));
      else
         LOG_INF("[input] port %d: standard joypad\n", port + 1);
   }
}

static int number_keys[12] = {
   RETROK_MINUS,
   RETROK_7,
   RETROK_4,
   RETROK_1,
   RETROK_0,
   RETROK_8,
   RETROK_5,
   RETROK_2,
   RETROK_EQUALS,
   RETROK_9,
   RETROK_6,
   RETROK_3
};

static int keypad_keys[12] = {
   RETROK_KP_DIVIDE,
   RETROK_KP7,
   RETROK_KP4,
   RETROK_KP1,
   RETROK_KP0,
   RETROK_KP8,
   RETROK_KP5,
   RETROK_KP2,
   RETROK_KP_MULTIPLY,
   RETROK_KP9,
   RETROK_KP6,
   RETROK_KP3
};

typedef struct {
   int id;
   char value[10];
} JagMapping;

typedef struct {
   const char *suffix;
   unsigned id;
} RetropadOptionMapping;

static JagMapping jag_map[22] = {
   { BUTTON_U,      "up" },
   { BUTTON_D,      "down" },
   { BUTTON_L,      "left" },
   { BUTTON_R,      "right" },
   { BUTTON_A,      "btn_a" },
   { BUTTON_B,      "btn_b" },
   { BUTTON_C,      "btn_c" },
   { BUTTON_PAUSE,  "pause" },
   { BUTTON_OPTION, "option" },
   { BUTTON_0,      "num_0" },
   { BUTTON_1,      "num_1" },
   { BUTTON_2,      "num_2" },
   { BUTTON_3,      "num_3" },
   { BUTTON_4,      "num_4" },
   { BUTTON_5,      "num_5" },
   { BUTTON_6,      "num_6" },
   { BUTTON_7,      "num_7" },
   { BUTTON_8,      "num_8" },
   { BUTTON_9,      "num_9" },
   { BUTTON_s,      "star" },
   { BUTTON_d,      "hash" },
   { BUTTON_NONE,   "---" }
};

static const RetropadOptionMapping retropad_option_map[] = {
   { "_retropad_up",        RETRO_DEVICE_ID_JOYPAD_UP },
   { "_retropad_down",      RETRO_DEVICE_ID_JOYPAD_DOWN },
   { "_retropad_left",      RETRO_DEVICE_ID_JOYPAD_LEFT },
   { "_retropad_right",     RETRO_DEVICE_ID_JOYPAD_RIGHT },
   { "_retropad_a",         RETRO_DEVICE_ID_JOYPAD_A },
   { "_retropad_b",         RETRO_DEVICE_ID_JOYPAD_B },
   { "_retropad_y",         RETRO_DEVICE_ID_JOYPAD_Y },
   { "_retropad_select",    RETRO_DEVICE_ID_JOYPAD_SELECT },
   { "_retropad_start",     RETRO_DEVICE_ID_JOYPAD_START },
   { "_retropad_x",         RETRO_DEVICE_ID_JOYPAD_X },
   { "_retropad_l1",        RETRO_DEVICE_ID_JOYPAD_L },
   { "_retropad_r1",        RETRO_DEVICE_ID_JOYPAD_R },
   { "_retropad_l2",        RETRO_DEVICE_ID_JOYPAD_L2 },
   { "_retropad_r2",        RETRO_DEVICE_ID_JOYPAD_R2 },
   { "_retropad_l3",        RETRO_DEVICE_ID_JOYPAD_L3 },
   { "_retropad_r3",        RETRO_DEVICE_ID_JOYPAD_R3 },
   { "_retropad_analog_lu", RETRO_DEVICE_ID_JOYPAD_LU },
   { "_retropad_analog_ld", RETRO_DEVICE_ID_JOYPAD_LD },
   { "_retropad_analog_ll", RETRO_DEVICE_ID_JOYPAD_LL },
   { "_retropad_analog_lr", RETRO_DEVICE_ID_JOYPAD_LR },
   { "_retropad_analog_ru", RETRO_DEVICE_ID_JOYPAD_RU },
   { "_retropad_analog_rd", RETRO_DEVICE_ID_JOYPAD_RD },
   { "_retropad_analog_rl", RETRO_DEVICE_ID_JOYPAD_RL },
   { "_retropad_analog_rr", RETRO_DEVICE_ID_JOYPAD_RR },
};

static void build_port_option_key(char *key, size_t key_size, unsigned port, const char *suffix)
{
   size_t len;

   len = strlcpy(key, "virtualjaguar_p", key_size);
   if (len >= key_size)
      return;
   snprintf(key + len, key_size - len, "%u", port + 1);
   strlcat(key, suffix, key_size);
}

static int get_button_id(const char *val)
{
   unsigned i;
   for (i = 0; i <= BUTTON_NONE; i++)
   {
      if (!strcmp(jag_map[i].value, val))
         return jag_map[i].id;
   }
   return BUTTON_NONE;
}

/* Resolve the Network Link option to a concrete JLINK_MODE_*.
 *
 * "auto" means netplay-when-live, else idle.  The design doc originally
 * had auto also fall back to "the direct mode last chosen explicitly";
 * that was dropped, because with a single option key there is nowhere to
 * read a previous choice from -- selecting "auto" overwrites it -- so
 * honouring it would need hidden persisted state whose behaviour the user
 * cannot see or predict across restarts.
 *
 * Auto deliberately never dials a discovered peer by itself either; with
 * the Voice Modem that would place a call the user did not initiate. */
static int netlink_resolve_mode(const char *v)
{
   if (!v)
      return JLINK_MODE_DISABLED;
   if (!strcmp(v, "loopback"))   return JLINK_MODE_LOOPBACK;
   if (!strcmp(v, "tcp_server")) return JLINK_MODE_TCP_SERVER;
   if (!strcmp(v, "tcp_client")) return JLINK_MODE_TCP_CLIENT;
   if (!strcmp(v, "auto"))
   {
      if (JLinkMode() == JLINK_MODE_NETPACKET)
         return JLINK_MODE_NETPACKET;
      return JLINK_MODE_DISABLED;
   }
   return JLINK_MODE_DISABLED;
}

/* RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY wrapper (#850).
 *
 * The call is only a hint, and libretro.h defines its return value as
 * "this environment call is available" (true even for an option that does
 * not exist).  A frontend that answers false has no option-visibility
 * support at all, so every option simply stays visible -- the safe state,
 * since visibility never changes what an option does.  The first refusal is
 * latched and the rest of the session stops asking.  -1 = not asked yet.
 * Reset in retro_deinit (iOS never dlcloses the core). */
static int option_display_supported = -1;

static void option_display_push(const struct retro_core_option_display *d)
{
   if (option_display_supported == 0)
      return;
   option_display_supported =
      environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, (void *)d) ? 1 : 0;
}

static bool update_option_visibility(void)
{
   struct retro_core_option_display option_display;
   struct retro_variable var;
   bool updated = false;
   unsigned i;
   /* Read-and-clear: see visibility_force_push's declaration comment.
    * One-shot so a normal (non-rebuild) call right afterward goes back to
    * the cheap change-only behavior.  Declared here (with the other
    * top-of-block locals, C89) rather than assigned as a statement, so the
    * clear below is the first STATEMENT in the function, after every
    * declaration. */
   int force = visibility_force_push;
   // Show/hide input options
   bool show_input_options_prev = show_input_options;

   visibility_force_push = 0;
   show_input_options = true;

   var.key = "virtualjaguar_alt_inputs";
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value && !strcmp(var.value, "disabled"))
      show_input_options = false;

   if (force || show_input_options != show_input_options_prev)
   {
      option_display.visible = show_input_options;

      for (i = 0; i < 2; i++)
      {
         unsigned j;
         char key[64];

         build_port_option_key(key, sizeof(key), i, "_numpad_to_kb");
         option_display.key = key;
         option_display_push(&option_display);

         for (j = 0; j < ARRAY_SIZE(retropad_option_map); j++)
         {
            build_port_option_key(key, sizeof(key), i, retropad_option_map[j].suffix);
            option_display.key = key;
            option_display_push(&option_display);
         }
      }

      updated = true;
   }

   /* Show/hide options that only apply to one content type.  Filtering
    * is deliberately skipped until content is loaded: with nothing
    * loaded the type is unknown, and hiding either group would make
    * options unreachable for someone configuring ahead of time. */
   {
      static const char * const cd_only_keys[] = {
         "virtualjaguar_cd_bios_type",
         "virtualjaguar_cd_boot_mode",
         "virtualjaguar_cd_read_speed",
         "virtualjaguar_cd_trace",
         "virtualjaguar_memory_track",
      };
      /* Cartridge-only settings (#850).  Each is inert, or refused, for
       * CD content: the cartridge BIOS setting is ignored there
       * (ResolveBootConfig() lets CD Boot Mode drive showBootROM); the
       * GameDrive is only reached from the cart ROM loader (JGDLoadROM,
       * file.c); enhancement hooks refuse anything but a cartridge ROM
       * image (TitleHookApplyROM); blit memoization refuses CD content
       * (BlitMemoSetMode).  Hidden for CD ONLY -- a RAM-loaded executable
       * is not CD, so it keeps the full set. */
      static const char * const cart_only_keys[] = {
         "virtualjaguar_bios",
         "virtualjaguar_bios_type",
         "virtualjaguar_jgd",
         "virtualjaguar_jgd_sd",
         "virtualjaguar_enhancement_hooks",
         "virtualjaguar_blit_memo",
      };
      bool show_cd_prev   = show_cd_options;
      bool show_cart_prev = show_cart_options;

      show_cd_options   = (!content_loaded || jaguar_cd_mode);
      show_cart_options = (!content_loaded || !jaguar_cd_mode);

      if (force || show_cd_options != show_cd_prev)
      {
         option_display.visible = show_cd_options;
         for (i = 0; i < ARRAY_SIZE(cd_only_keys); i++)
         {
            option_display.key = cd_only_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }

      if (force || show_cart_options != show_cart_prev)
      {
         option_display.visible = show_cart_options;
         for (i = 0; i < ARRAY_SIZE(cart_only_keys); i++)
         {
            option_display.key = cart_only_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }
   }

   /* Mouse sensitivity and the per-axis tuning (#439) only mean anything
    * while a mouse is attached to port 2.  Resolved from the live device
    * rather than the option string so a frontend-set port device
    * (retro_set_controller_port_device) reveals them too. */
   {
      static const char * const mouse_keys[] = {
         "virtualjaguar_mouse_sensitivity",
         "virtualjaguar_mouse_deadzone_x",
         "virtualjaguar_mouse_deadzone_y",
         "virtualjaguar_mouse_offset_x",
         "virtualjaguar_mouse_offset_y",
         "virtualjaguar_mouse_exponent_x",
         "virtualjaguar_mouse_exponent_y",
      };
      bool show_mouse_prev = show_mouse_options;

      show_mouse_options = inputdev_is_mouse_type(InputDevGetType(1));

      if (force || show_mouse_options != show_mouse_prev)
      {
         option_display.visible = show_mouse_options;
         for (i = 0; i < ARRAY_SIZE(mouse_keys); i++)
         {
            option_display.key = mouse_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }
   }

   /* Rotary sensitivity, its per-axis tuning (#439) and the rotary
    * controller-type knob mean nothing unless a rotary is attached to one
    * port or the other (#436). */
   {
      static const char * const rotary_keys[] = {
         "virtualjaguar_rotary_sensitivity",
         "virtualjaguar_rotary_id",
         "virtualjaguar_rotary_deadzone",
         "virtualjaguar_rotary_offset",
         "virtualjaguar_rotary_exponent",
      };
      bool show_rotary_prev = show_rotary_options;

      show_rotary_options = (InputDevGetType(0) == INPUTDEV_ROTARY
                             || InputDevGetType(1) == INPUTDEV_ROTARY);

      if (force || show_rotary_options != show_rotary_prev)
      {
         option_display.visible = show_rotary_options;
         for (i = 0; i < ARRAY_SIZE(rotary_keys); i++)
         {
            option_display.key = rotary_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }
   }

   /* Analog / driving tuning (#437) means nothing unless one of the two
    * types is attached to a port -- same machinery as the rotary gate. */
   {
      static const char * const analog_keys[] = {
         "virtualjaguar_analog_deadzone_x",
         "virtualjaguar_analog_deadzone_y",
         "virtualjaguar_analog_offset_x",
         "virtualjaguar_analog_offset_y",
         "virtualjaguar_analog_exponent_x",
         "virtualjaguar_analog_exponent_y",
      };
      bool show_analog_prev = show_analog_options;

      show_analog_options = (inputdev_is_abs_stick_type(InputDevGetType(0))
                             || inputdev_is_abs_stick_type(InputDevGetType(1)));

      if (force || show_analog_options != show_analog_prev)
      {
         option_display.visible = show_analog_options;
         for (i = 0; i < ARRAY_SIZE(analog_keys); i++)
         {
            option_display.key = analog_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }
   }

   /* The 16bpp preview knob only means anything while texture dump is
    * enabled (#369) -- same machinery as the mouse/rotary gates above. */
   {
      bool show_texdump_prev = show_texdump_16bpp;

      show_texdump_16bpp = false;
      var.key = "virtualjaguar_texture_dump";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
          && !strcmp(var.value, "enabled"))
         show_texdump_16bpp = true;

      if (force || show_texdump_16bpp != show_texdump_prev)
      {
         option_display.visible = show_texdump_16bpp;
         option_display.key     = "virtualjaguar_texdump_16bpp";
         option_display_push(&option_display);
         updated = true;
      }
   }

   /* Texture replacement (#369 deliverable 2): only shown when a pack
    * directory exists for the loaded content -- an option that can
    * never do anything is noise. */
   {
      bool show_replace_prev = show_texture_replace;

      show_texture_replace = TexReplacePackAvailable() ? true : false;
      if (force || show_texture_replace != show_replace_prev)
      {
         option_display.visible = show_texture_replace;
         option_display.key     = "virtualjaguar_texture_replace";
         option_display_push(&option_display);
         updated = true;
      }
   }

   /* Network Link host/port (task 3, #467): host only means anything for
    * the TCP client (the side that dials out); port only means anything
    * for a mode with a TCP socket of its own at all -- server (listens)
    * or client (connects).  "auto" and "loopback" hide both: auto never
    * asks the user to configure an address (that is the whole point of
    * it), and loopback never leaves this console.  Read raw, like the
    * alt-inputs/texture-dump gates above, rather than through
    * get_variable_pertitle() -- per-title defaults have no business
    * steering a transport choice the user made explicitly. */
   {
      bool show_netlink_host_prev = show_netlink_host;
      bool show_netlink_port_prev = show_netlink_port;
      int  resolved;

      var.key = "virtualjaguar_netlink";
      var.value = NULL;
      environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);
      resolved = netlink_resolve_mode(var.value);

      show_netlink_host = (resolved == JLINK_MODE_TCP_CLIENT);
      show_netlink_port = (resolved == JLINK_MODE_TCP_CLIENT
                            || resolved == JLINK_MODE_TCP_SERVER);

      if (force || show_netlink_host != show_netlink_host_prev)
      {
         option_display.visible = show_netlink_host;
         option_display.key     = "virtualjaguar_netlink_host";
         option_display_push(&option_display);
         updated = true;
      }
      if (force || show_netlink_port != show_netlink_port_prev)
      {
         option_display.visible = show_netlink_port;
         option_display.key     = "virtualjaguar_netlink_port";
         option_display_push(&option_display);
         updated = true;
      }
   }

   /* Voice chat dependent options (#485): hide the sub-keys while the
    * master switch is off. */
   {
      static const char * const voice_keys[] = {
         "virtualjaguar_voice_chat_gate",
         "virtualjaguar_voice_chat_ptt_key",
         "virtualjaguar_voice_chat_volume",
         "virtualjaguar_voice_chat_vad",
         "virtualjaguar_voice_chat_monitor",
      };
      bool show_voice_prev = show_voice_chat_opts;

      var.key = "virtualjaguar_voice_chat";
      var.value = NULL;
      environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var);
      show_voice_chat_opts = (var.value
                              && strcmp(var.value, "enabled") == 0);

      if (force || show_voice_chat_opts != show_voice_prev)
      {
         option_display.visible = show_voice_chat_opts;
         for (i = 0; i < ARRAY_SIZE(voice_keys); i++)
         {
            option_display.key = voice_keys[i];
            option_display_push(&option_display);
         }
         updated = true;
      }
   }

   return updated;
}

/* Netpacket interface (env 78): registered unconditionally and inert
 * until the frontend starts a netplay session; the session then carries
 * the JagLink byte stream (jlink_netpacket.c), taking over whatever mode
 * the virtualjaguar_netlink option had configured and restoring it on
 * stop.  Broadcast TX makes multi-console (CatNet) sessions work too. */
static const struct retro_netpacket_callback netpacket_cb = {
   JLinkNPStart,
   JLinkNPReceive,
   JLinkNPStop,
   JLinkNPPoll,
   NULL,                /* connected */
   NULL,                /* disconnected */
   "vjag-netlink-2"     /* protocol_version */
};

/* ---- Voice chat (#485): frontend mic + host-side mix ------------------- */
static struct retro_microphone_interface vj_mic_iface;
static retro_microphone_t *vj_mic = NULL;
static int vj_mic_iface_ok = 0;
static int vj_mic_unavailable_logged = 0;
static int vj_mic_rate_logged = 0;
static int vj_mic_read_fail_logged = 0;
static uint32_t vj_mic_query_ms = 0;   /* rate-limit the interface re-query */
static int vj_voice_want = 0;          /* option asks for voice chat */
static int vj_voice_monitor = 0;       /* local mic-check mix */
/* Last JLINK_NP_VOICE_* narrated; -1 so the first poll always reports. */
static int vj_voice_np_state_logged = -1;
static int vj_voice_tx_logged = 0;

static int voicechat_mic_read(int16_t *samples, size_t num)
{
   int got;

   if (!vj_mic || !vj_mic_iface.read_mic)
      return -1;
   got = vj_mic_iface.read_mic(vj_mic, samples, num);
   /* read_mic is all-or-nothing, so a negative here is a hard failure
    * (driver gone, or the request exceeded the frontend's FIFO) and it
    * will keep failing -- worth one line, since the symptom otherwise is
    * an open mic that transmits nothing. */
   if (got < 0 && !vj_mic_read_fail_logged)
   {
      LOG_WRN("[VOICE] frontend read_mic failed for %u samples -- no "
              "capture this session\n", (unsigned)num);
      vj_mic_read_fail_logged = 1;
   }
   return got;
}

static void voicechat_close_mic(void)
{
   if (vj_mic && vj_mic_iface.close_mic)
      vj_mic_iface.close_mic(vj_mic);
   vj_mic = NULL;
   vj_mic_rate_logged = 0;
}

/* Ask the frontend for the mic interface, until it says yes.
 *
 * Retried rather than asked once in retro_set_environment: RetroArch
 * answers GET_MICROPHONE_INTERFACE from the live microphone driver and the
 * Settings > Audio > Microphone toggle, neither of which is necessarily in
 * its final state that early in core load -- and the user can switch
 * microphone support on mid-session.  A one-shot query therefore latched
 * "no mic" for the whole run.
 *
 * Rate-limited because RetroArch logs a line for every one of these calls,
 * and the caller runs per frame. */
#define VJ_MIC_REQUERY_MS 2000

static void voicechat_query_mic_iface(void)
{
   uint32_t now;

   if (vj_mic_iface_ok || !environ_cb)
      return;
   now = JLinkNowMs();
   if (vj_mic_query_ms != 0
       && (uint32_t)(now - vj_mic_query_ms) < VJ_MIC_REQUERY_MS)
      return;
   vj_mic_query_ms = now ? now : 1;
   memset(&vj_mic_iface, 0, sizeof(vj_mic_iface));
   vj_mic_iface.interface_version = RETRO_MICROPHONE_INTERFACE_VERSION;
   if (environ_cb(RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE, &vj_mic_iface)
       && vj_mic_iface.interface_version > 0
       && vj_mic_iface.open_mic)
      vj_mic_iface_ok = 1;
}

static void voicechat_ensure_mic(void)
{
   struct retro_microphone_params params;
   int mode;
   int can_tx;

   if (!vj_voice_want)
   {
      voicechat_close_mic();
      return;
   }

   /* Mic capture whenever voice has somewhere to go: TCP + discovery, a
    * live netplay session, or local monitor for a mic check.
    *
    * Netplay deliberately does NOT wait for JLinkNPVoiceReady().  A
    * RetroArch host opens its session before anyone connects, so gating
    * capture on the hello handshake meant the mic never opened at all in
    * the ordinary "host, then wait for a friend" flow -- and once someone
    * did join, the first words were lost while the device spun up.  TX is
    * still gated: JLinkNPSendVoice drops frames until a peer confirms. */
   mode = JLinkMode();
   can_tx = (JLinkDiscActive()
             && (mode == JLINK_MODE_TCP_SERVER
                 || mode == JLINK_MODE_TCP_CLIENT)
             && !JLinkNPActive())
            || JLinkNPActive();
   if (!can_tx && !vj_voice_monitor)
   {
      voicechat_close_mic();
      return;
   }

   voicechat_query_mic_iface();
   if (!vj_mic_iface_ok || !vj_mic_iface.open_mic)
   {
      if (!vj_mic_unavailable_logged)
      {
         LOG_WRN("[VOICE] frontend offers no microphone interface -- voice "
                 "is receive-only (the data link is unaffected).  In "
                 "RetroArch: Settings > Audio > Microphone must be On, the "
                 "Microphone Device must not be 'null', and the build needs "
                 "microphone support compiled in\n");
         vj_mic_unavailable_logged = 1;
      }
      return;
   }

   if (!vj_mic)
   {
      params.rate = VC_RATE_HZ;
      vj_mic = vj_mic_iface.open_mic(&params);
      if (!vj_mic)
      {
         if (!vj_mic_unavailable_logged)
         {
            LOG_WRN("[VOICE] open_mic failed -- receive-only voice chat "
                    "(no capture device, or OS permission denied)\n");
            vj_mic_unavailable_logged = 1;
         }
         return;
      }
      if (vj_mic_iface.set_mic_state
          && !vj_mic_iface.set_mic_state(vj_mic, true))
         LOG_WRN("[VOICE] set_mic_state failed -- capture will stay "
                 "silent\n");
      VoiceChatSetMicRead(voicechat_mic_read);
      LOG_INF("[VOICE] microphone opened, asked for %d Hz mono\n",
              VC_RATE_HZ);
   }

   /* open_mic may hand back a handle whose device is still PENDING, in
    * which case get_params fails until the frontend binds it -- so poll
    * until it answers instead of reading the rate once at open.  A rate
    * other than VC_RATE_HZ would mis-pitch the µ-law frames, and the
    * frontend resamples to whatever we asked for, so a mismatch means
    * something is wrong and should not be silent. */
   if (!vj_mic_rate_logged && vj_mic_iface.get_params
       && vj_mic_iface.get_params(vj_mic, &params))
   {
      vj_mic_rate_logged = 1;
      if (params.rate != VC_RATE_HZ)
         LOG_WRN("[VOICE] microphone active at %u Hz, expected %d Hz -- "
                 "voice will be off-pitch\n", params.rate, VC_RATE_HZ);
      else
         LOG_INF("[VOICE] microphone active at %u Hz\n", params.rate);
   }
}

static unsigned voicechat_ptt_key_from_str(const char *s)
{
   if (!s)
      return RETROK_v;
   if (!strcmp(s, "c"))
      return RETROK_c;
   if (!strcmp(s, "space"))
      return RETROK_SPACE;
   if (!strcmp(s, "tab"))
      return RETROK_TAB;
   if (!strcmp(s, "lctrl"))
      return RETROK_LCTRL;
   if (!strcmp(s, "grave"))
      return RETROK_BACKQUOTE;
   return RETROK_v;
}

void retro_set_environment(retro_environment_t cb)
{
   struct retro_vfs_interface_info vfs_iface_info;
   struct retro_core_options_update_display_callback update_display_cb;
   bool option_categories = false;
   bool achievements = true;
   environ_cb = cb;

   cb(RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE, (void *)&netpacket_cb);

   {
      struct retro_log_callback log_iface;
      log_iface.log = NULL;
      if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log_iface))
         vj_log_cb = log_iface.log;
      else
         vj_log_cb = NULL;
   }

   libretro_set_core_options(environ_cb, &option_categories);
   update_display_cb.callback = update_option_visibility;
   environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &update_display_cb);

   vfs_iface_info.required_interface_version = 1;
   vfs_iface_info.iface                      = NULL;
   if (cb(RETRO_ENVIRONMENT_GET_VFS_INTERFACE, &vfs_iface_info))
      filestream_vfs_init(&vfs_iface_info);

   /* Microphone interface (#485): experimental env 75. Failure is
    * non-fatal -- voice stays receive-capable / data-only, and
    * voicechat_ensure_mic re-asks later (see voicechat_query_mic_iface). */
   vj_mic_iface_ok = 0;
   voicechat_query_mic_iface();

   environ_cb(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS, &achievements);

   /* No-content boot (issue #646): retro_load_game(NULL) boots the bare
    * console -- real boot ROM, no cartridge, matching what a real Jaguar
    * does with an empty cart slot.  See cd_boot_strategy_none. */
   {
      bool no_content = true;
      environ_cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_content);
   }

   /* CD extensions are declared path-loaded (env 65).  DELIBERATELY the
    * inverse of the usual pattern: hybrid cart+disc cores (Genesis Plus GX,
    * PicoDrive, Geargrafx) set need_fullpath=true globally and override
    * their cartridge extensions to false, because that fails safe for THEM
    * on a frontend without this callback.  For this core the safe failure
    * is the other way around: global false + CD-only true degrades, on a
    * frontend without env 65, to exactly the old behavior (the frontend
    * loads the disc image into RAM and we ignore it -- ~400 MB wasted on a
    * .cdi, nothing else lost).  The standard direction would instead cost
    * cartridge soft patching and the per-title DB feed, and break the
    * RAM-loaded (.abs/.cof) reload in retro_load_game, on any frontend
    * below RetroArch 1.9.6.  Measured effect (hover_strike.cdi, 396 MB):
    * RetroArch peak RSS 557 MB -> ~165-180 MB depending on frontend
    * buffering (164 MB and 181 MB both observed across runs).
    * NOTE: no 'iso' entry here -- libretro.h's struct documentation limits
    * override extensions to those in retro_system_info::valid_extensions
    * (JAGUAR_VALID_EXTENSIONS, above) and that list does not include 'iso'.
    * It needs none anyway: is_cd_content in retro_load_game still matches
    * a bare .iso by path, and CDIntfOpenImage (src/cd/cdintf.c) refuses to
    * open one regardless of how it arrived. */
   {
      static const struct retro_system_content_info_override
         content_overrides[] = {
         { "cue|cdi|chd", true /* need_fullpath */, false /* persistent_data */ },
         { NULL, false, false }
      };
      environ_cb(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE,
                 (void *)content_overrides);
   }
}

/* Last logged link state: -1 = link not open, 0 = open with no peer,
 * 1 = peer attached.  File scope (not a function-local static) so
 * retro_deinit() can reset it -- iOS never dlcloses the core, so a
 * function-local would carry the previous session's state into the next
 * one and swallow the first UP/DOWN edge. */
static int netlink_was_up = -1;

/* Last logged wire-speedup value (#552), same file-scope-for-iOS reasoning
 * as netlink_was_up: 1 = stock.  UARTWireSpeedup() itself already starts
 * at 1, so no -1 sentinel is needed -- the first retro_run() call simply
 * compares 1 to 1 and stays silent, which is correct (nothing to report
 * yet at frame zero). */
static unsigned netlink_was_speedup = 1;

/* Discovered-host option list (task 4, #467).  netlink_last_rebuild_ms
 * paces SET_CORE_OPTIONS_V2 re-registration (a full RetroArch option-
 * manager teardown, see netlink_rebuild_host_options() below);
 * netlink_peers_dirty is a sticky latch set the instant a peer-set change
 * is observed and cleared only once a rebuild actually runs -- see the
 * gating block in retro_run() for why a bare rate-limit check isn't
 * enough.  Both are file scope (not function-local) for the same reason
 * as netlink_was_up: iOS never dlcloses the core, so a function-local
 * static would carry the previous session's pacing/latch state into the
 * next one. */
static uint32_t netlink_last_rebuild_ms = 0;
static int      netlink_peers_dirty     = 0;

/* Last (mode, device, host) narrated to the OSD by netlink_apply()'s
 * mode-resolution messages (task 5, #467).  netlink_apply() runs on
 * EVERY check_variables() call, which fires whenever ANY core option
 * changes -- not just the netlink ones -- so without this dedup the
 * player gets a link toast (and, in tcp_client, a repeat of the device-
 * mismatch warning) for completely unrelated menu edits.  -1 sentinels
 * guarantee the first call after load always narrates.  File scope (not
 * function-local) for the same reason as netlink_was_up above: iOS never
 * dlcloses the core, so a function-local static would carry the previous
 * session's narrated state into the next one and swallow its first
 * message. */
static int  netlink_osd_last_mode      = -1;
static int  netlink_osd_last_device    = -1;
static char netlink_osd_last_host[128] = "";

/* Names for the [NETLINK] log lines.  Not exported: nothing outside this
 * file needs to render a mode. */
static const char *netlink_mode_name(int mode)
{
   switch (mode)
   {
   case JLINK_MODE_DISABLED:   return "disabled";
   case JLINK_MODE_LOOPBACK:   return "loopback";
   case JLINK_MODE_TCP_SERVER: return "tcp_server";
   case JLINK_MODE_TCP_CLIENT: return "tcp_client";
   case JLINK_MODE_NETPACKET:  return "netpacket";
   default: break;
   }
   return "unknown";
}

/* Human-readable device label for OSD text ("voicemodem"/"jaglink" in the
 * log lines are fine for grep, not for a player reading the screen). */
static const char *netlink_device_label(int device)
{
   return device == JLINK_DEVICE_VOICEMODEM ? "Voice Modem" : "JagLink";
}

/* OSD narration.  Mirrors the [NETLINK] log lines so screen and log
 * always agree; fires on transitions only, never per frame. */
static void netlink_osd(const char *fmt, ...)
{
   struct retro_message_ext msg;
   char text[256];
   va_list ap;

   va_start(ap, fmt);
   vsnprintf(text, sizeof(text), fmt, ap);
   va_end(ap);

   memset(&msg, 0, sizeof(msg));
   msg.msg      = text;
   msg.duration = 4000;
   msg.priority = 2;
   msg.level    = RETRO_LOG_INFO;
   msg.target   = RETRO_MESSAGE_TARGET_OSD;
   msg.type     = RETRO_MESSAGE_TYPE_NOTIFICATION;
   msg.progress = -1;
   environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &msg);
}

/* Edge-gate for netlink_check_device_mismatch()'s OSD: the last sel_host
 * value that already got a mismatch toast, so two calls in a row (or
 * repeated rebuilds while nothing changed) don't repeat it.  File scope
 * for the same iOS-no-dlclose reason as netlink_osd_last_host above; reset
 * alongside it in retro_deinit(). */
static char netlink_mismatch_last_host[128] = "";

/* Device-mismatch check for tcp_client (fix wave, PR review finding 3):
 * the discovery beacon carries device type, so if the host about to be
 * dialed (or already selected) is a peer we've seen beaconing the OTHER
 * device, warn -- JagLink and Voice Modem never interoperate and fail
 * silently otherwise (docs/netlink-ux-design.md section 2).
 *
 * Called from BOTH netlink_apply() (immediate: catches a host edit made
 * while the peer table was already populated) AND
 * netlink_rebuild_host_options() (catches the persisted-config load path:
 * netlink_apply()'s mismatch scan runs BEFORE the JLinkDiscStart() call in
 * the same function, and a real JLinkDiscStart() resets the peer table --
 * so at load the apply-time scan always sees an empty table, and the peer
 * only appears ~1s later when discovery hears the beacon; nothing
 * re-evaluates the mismatch at that point unless this second call site
 * does it).  netlink_mismatch_last_host above edge-gates the OSD so the
 * two call sites (or repeated rebuilds) don't double-toast the same
 * condition. */
static void netlink_check_device_mismatch(const char *sel_host)
{
   int my_device;
   int pi, peer_count;
   int mismatched;
   const char *mismatch_label;

   mismatched = 0;
   mismatch_label = "";
   my_device = (JLinkDevice() == JLINK_DEVICE_VOICEMODEM)
               ? JLINK_DISC_DEV_VOICEMODEM : JLINK_DISC_DEV_JAGLINK;
   peer_count = JLinkDiscPeerCount();
   if (peer_count > JLINK_DISC_MAX_PEERS)
      peer_count = JLINK_DISC_MAX_PEERS;

   for (pi = 0; pi < peer_count; pi++)
   {
      const JLinkPeer *peer;

      peer = JLinkDiscPeerAt(pi);
      if (peer && !strcmp(peer->addr, sel_host) && peer->device != my_device)
      {
         mismatched = 1;
         mismatch_label = (peer->device == JLINK_DISC_DEV_VOICEMODEM)
                           ? "Voice Modem" : "JagLink";
         break;
      }
   }

   if (mismatched)
   {
      if (strcmp(sel_host, netlink_mismatch_last_host) != 0)
      {
         netlink_osd("Host is running %s, you are set to %s",
                     mismatch_label, netlink_device_label(JLinkDevice()));
         strncpy(netlink_mismatch_last_host, sel_host,
                 sizeof(netlink_mismatch_last_host) - 1);
         netlink_mismatch_last_host[sizeof(netlink_mismatch_last_host) - 1]
            = '\0';
      }
   }
   else
      netlink_mismatch_last_host[0] = '\0';
}

/* Resolve the address the link will actually dial, in precedence order:
 * VJ_NETLINK_HOST env, else the virtualjaguar_netlink_host option (any
 * string verbatim; the sentinel "vj_netlink.txt" defers to the file), else
 * the first line of <system_dir>/vj_netlink.txt.  out is left empty when
 * nothing resolved -- both callers substitute "127.0.0.1" themselves.
 *
 * Split out of netlink_apply() for #501: netlink_rebuild_host_options()
 * used to hand netlink_check_device_mismatch() the RAW option string,
 * which under the "From file" preset is the literal sentinel
 * "vj_netlink.txt" and can never equal a discovered peer's dotted-quad
 * addr -- so the mismatch warning was dead code for that whole
 * configuration, and under VJ_NETLINK_HOST it compared the option against
 * the peer table while the link dialed something else entirely.  The
 * rebuild path is the one with a populated peer table (see
 * netlink_check_device_mismatch()'s declaration comment), so it has to
 * resolve exactly the same way netlink_apply() does.
 *
 * src/want_file/got_file are the log-line bookkeeping netlink_apply()
 * needs and the rebuild path does not; all three accept NULL. */
static void netlink_resolve_host(char *out, size_t out_len, const char **src,
                                 int *want_file, int *got_file)
{
   const char *env;
   struct retro_variable pvar;

   out[0] = '\0';
   if (src)
      *src = "default";
   if (want_file)
      *want_file = 0;
   if (got_file)
      *got_file = 0;

   env = getenv("VJ_NETLINK_HOST");
   if (env && env[0])
   {
      strncpy(out, env, out_len - 1);
      out[out_len - 1] = '\0';
      if (src)
         *src = "VJ_NETLINK_HOST env";
   }
   if (!out[0])
   {
      pvar.key = "virtualjaguar_netlink_host";
      pvar.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pvar) && pvar.value
          && pvar.value[0])
      {
         if (strcmp(pvar.value, "vj_netlink.txt") != 0)
         {
            strncpy(out, pvar.value, out_len - 1);
            out[out_len - 1] = '\0';
            if (src)
               *src = "core option";
         }
         else if (want_file)
            *want_file = 1;
      }
   }
   if (!out[0])
   {
      const char *system_dir = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir)
          && system_dir)
      {
         char path[1024];
         FILE *f;
         snprintf(path, sizeof(path), "%s/vj_netlink.txt", system_dir);
         f = fopen(path, "r");
         if (f)
         {
            if (fgets(out, (int)out_len, f))
            {
               size_t n = strlen(out);
               while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'
                                || out[n - 1] == ' '))
                  out[--n] = '\0';
            }
            fclose(f);
            if (out[0])
            {
               if (got_file)
                  *got_file = 1;
               if (src)
                  *src = "vj_netlink.txt";
            }
         }
      }
   }
}

/* Resolve the TCP endpoint for the network link and apply the mode.
 * Host (client mode): VJ_NETLINK_HOST env, else the
 * virtualjaguar_netlink_host option (any string is accepted verbatim so
 * frontends with free-text option entry can supply arbitrary addresses;
 * the sentinel "vj_netlink.txt" defers to the file), else first line of
 * <system_dir>/vj_netlink.txt, else 127.0.0.1.  Port: VJ_NETLINK_PORT
 * env overrides the virtualjaguar_netlink_port option.
 *
 * mode is the resolved JLINK_MODE_* (see netlink_resolve_mode()); opt_value
 * is the RAW option string that produced it, and may be NULL.  The two can
 * disagree on purpose: "auto" with no netplay session live resolves to
 * JLINK_MODE_DISABLED for the link itself (there is nothing yet to carry
 * the emulated UART), but the discovery beacon/listener below is driven by
 * opt_value so a user who picked "auto" or "tcp_client" still sees LAN
 * peers to act on -- discovery never auto-connects, it only populates the
 * list a later task's UI reads. */
static void netlink_apply(int mode, const char *opt_value)
{
   char host[128];
   int port = 42171;
   const char *env;
   struct retro_variable pvar;
   /* Where the address came from, and whether the vj_netlink.txt sentinel
    * actually produced one.  Both exist purely for the log line at the end:
    * this layer used to be completely silent, so a link that never came up
    * looked identical to one that was never configured, and a missing
    * vj_netlink.txt fell back to 127.0.0.1 with nothing said. */
   const char *src = "default";
   int want_file = 0;
   int got_file = 0;
   int wantAuto;   /* #552: "auto" selected, 0/1 -- see UARTSetWireSpeedupIntent */
   /* OSD dedup state -- see netlink_osd_last_mode's declaration comment. */
   char narrate_host[128];
   int narrate_device;
   int narrate_changed;

   host[0] = '\0';

   pvar.key = "virtualjaguar_netlink_port";
   pvar.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pvar) && pvar.value)
   {
      int p = atoi(pvar.value);
      if (p > 0)
         port = p;
   }
   env = getenv("VJ_NETLINK_PORT");
   if (env && env[0] && atoi(env) > 0)
      port = atoi(env);

   pvar.key = "virtualjaguar_netlink_wait";
   pvar.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pvar) && pvar.value)
      JLinkSetWaitEnabled(strcmp(pvar.value, "disabled") != 0);

   /* Wire-latency enhancement (#498, replaced 2x/4x with "auto" in #552).
    * Read raw, like netlink_wait and the mode itself: a per-title default
    * has no business overriding a deliberately non-authentic timing
    * choice the user made, and the setting is only meaningful in the
    * same breath as the transport.  This sets INTENT only -- whether the
    * emulated timing actually speeds up is decided by jlink.c's
    * out-of-band negotiation with the peer (JLinkFrameTick), never here:
    * the two values used to be the same thing when the option picked a
    * magnitude directly, and #552 is exactly the split that stopped
    * being true. */
   pvar.key = "virtualjaguar_netlink_speed";
   pvar.value = NULL;
   wantAuto = 0;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &pvar) && pvar.value)
      wantAuto = (strcmp(pvar.value, "auto") == 0) ? 1 : 0;
   UARTSetWireSpeedupIntent((unsigned)wantAuto);

   netlink_resolve_host(host, sizeof(host), &src, &want_file, &got_file);

   JLinkSetTCPEndpoint(host[0] ? host : "127.0.0.1", port);
   UARTSetLinkMode(mode);

   /* Whether the resolved (mode, device, host) actually changed since the
    * last narration.  netlink_apply() runs on every check_variables()
    * call, which fires on ANY option change -- not just the netlink ones
    * -- so the LOG_INF lines below are intentionally unconditional (log
    * scrollback is cheap to re-emit), but the netlink_osd() calls are
    * gated on this, or a player using Voice Modem in tcp_client would get
    * a link toast for every unrelated settings tweak.  host only matters
    * for tcp_client (it is not shown in the other messages), so it is
    * excluded from the comparison otherwise -- an unrelated host edit
    * while in another mode must not itself count as a transition. */
   narrate_device = JLinkDevice();
   if (mode == JLINK_MODE_TCP_CLIENT)
   {
      strncpy(narrate_host, host[0] ? host : "127.0.0.1",
              sizeof(narrate_host) - 1);
      narrate_host[sizeof(narrate_host) - 1] = '\0';
   }
   else
      narrate_host[0] = '\0';
   narrate_changed = (mode != netlink_osd_last_mode)
                      || (narrate_device != netlink_osd_last_device)
                      || strcmp(narrate_host, netlink_osd_last_host) != 0;
   if (narrate_changed)
   {
      netlink_osd_last_mode   = mode;
      netlink_osd_last_device = narrate_device;
      strncpy(netlink_osd_last_host, narrate_host,
              sizeof(netlink_osd_last_host) - 1);
      netlink_osd_last_host[sizeof(netlink_osd_last_host) - 1] = '\0';
   }

   /* One line that answers "what did the core actually do with my
    * settings".  Without it the whole link stack is silent, and a session
    * that never connected is indistinguishable from one that was never
    * configured -- which is exactly how a stale core with no Voice Modem
    * option at all read as "the modem is there but won't dial". */
   /* "disabled" here means only the core's OWN TCP link is off, which is
    * the correct setting for frontend netplay -- netpacket is negotiated
    * later, by the frontend, and shows up as a link UP below.  Say so, or
    * the pair of lines reads as a contradiction. */
   if (mode == JLINK_MODE_DISABLED)
   {
      LOG_INF("[NETLINK] built-in TCP link disabled (device=%s) -- frontend "
              "netplay will carry the link if a session is running\n",
              JLinkDevice() == JLINK_DEVICE_VOICEMODEM ? "voicemodem"
                                                       : "jaglink");
      /* This is the failure that motivated the whole feature: a Voice
       * Modem selected with "auto" and no netplay session running does
       * nothing, silently, until the player either starts netplay or
       * picks a direct mode -- say so on screen. */
      if (narrate_changed && JLinkDevice() == JLINK_DEVICE_VOICEMODEM)
         netlink_osd("Voice Modem selected but link is idle -- start "
                     "netplay or pick a host");
   }
   else if (mode == JLINK_MODE_TCP_CLIENT)
   {
      LOG_INF("[NETLINK] mode=%s device=%s peer=%s:%d (address from %s)\n",
              netlink_mode_name(mode),
              JLinkDevice() == JLINK_DEVICE_VOICEMODEM ? "voicemodem"
                                                       : "jaglink",
              host[0] ? host : "127.0.0.1", port, src);
      if (narrate_changed)
      {
         netlink_osd("Network Link: %s (%s) -> %s:%d",
                     netlink_mode_name(mode),
                     netlink_device_label(JLinkDevice()),
                     host[0] ? host : "127.0.0.1", port);

         /* Device mismatch (fix wave, PR review finding 3): see
          * netlink_check_device_mismatch()'s declaration comment for why
          * this call alone does not cover the persisted-config load path,
          * and why netlink_rebuild_host_options() duplicates it. */
         netlink_check_device_mismatch(host[0] ? host : "127.0.0.1");
      }
   }
   else
   {
      LOG_INF("[NETLINK] mode=%s device=%s port=%d\n",
              netlink_mode_name(mode),
              JLinkDevice() == JLINK_DEVICE_VOICEMODEM ? "voicemodem"
                                                       : "jaglink",
              port);
      if (narrate_changed)
         netlink_osd("Network Link: %s (%s), port %d",
                     netlink_mode_name(mode),
                     netlink_device_label(JLinkDevice()), port);
   }

   /* Same contract as the [CLOCK] non-stock-scale line: an enhancement
    * that changes emulated timing has to announce itself, or a link bug
    * filed from an accelerated session reads as an emulation defect.
    * Only worth a line when it can actually take effect -- with no
    * transport selected UARTFrameUsec() takes the stock branch anyway.
    * #552 replaced the 2x/4x value list with "auto": this line can only
    * report what was REQUESTED, not what is actually running -- that is
    * decided moment-to-moment by jlink.c's negotiation with the peer, so
    * it says so rather than implying a speedup that may still be
    * pending or may never arrive (peer too old, not in auto, or gone). */
   if (wantAuto && mode != JLINK_MODE_DISABLED)
   {
      if (mode == JLINK_MODE_TCP_SERVER || mode == JLINK_MODE_TCP_CLIENT)
         LOG_INF("[NETLINK] wire speed auto requested -- negotiating with "
                 "the peer; runs faster than real hardware only once "
                 "confirmed, and only while the link is up (link timing "
                 "bug reports are only valid with this Off)\n");
      else
         LOG_INF("[NETLINK] wire speed auto requested, but frontend "
                 "netplay has no channel to negotiate over -- staying at "
                 "authentic hardware timing\n");
   }

   /* The "From file" preset selected but no usable address in the file is
    * a silent 127.0.0.1 fallback -- the one that cost a debugging session. */
   if (want_file && !got_file)
      LOG_WRN("[NETLINK] 'From file' selected but no address read from "
              "<system>/vj_netlink.txt -- falling back to 127.0.0.1\n");

   if (mode != JLINK_MODE_DISABLED
       && JLinkMode() == JLINK_MODE_DISABLED)
      LOG_ERR("[NETLINK] failed to open %s -- link is DOWN\n",
              netlink_mode_name(mode));

   /* LAN discovery beacon/listener lifecycle (#467).  A host beacons AND
    * listens, so it can see other peers too; a client listens only --
    * neither dials out on its own.  Deliberately NOT started for "auto":
    * the host field it would populate is hidden in auto (see the
    * update_option_visibility() gate), and auto never auto-connects to a
    * discovered peer either (a Voice Modem "auto-dial" would place a call
    * the user did not initiate) -- so in auto the peer table is invisible
    * and unread. Auto is also the option's default, so starting a socket
    * here would open a UDP listener on port 42170 for every user on
    * every load, tripping the OS's Local Network permission prompt for
    * players who never touched the networking options. Anything else
    * (disabled, loopback) has no use for a peer list either, so discovery
    * stops. */
   {
      int device = (JLinkDevice() == JLINK_DEVICE_VOICEMODEM)
                   ? JLINK_DISC_DEV_VOICEMODEM : JLINK_DISC_DEV_JAGLINK;

      if (opt_value && !strcmp(opt_value, "tcp_server"))
      {
         if (!JLinkDiscStart(0 /* listen_only */, device, port))
            LOG_ERR("[NETLINK] LAN discovery failed to bind UDP port %d -- "
                    "host picker will only show the static presets (macOS/"
                    "iOS Local Network permission denied or timed out?)\n",
                    JLINK_DISC_PORT);
      }
      else if (opt_value && !strcmp(opt_value, "tcp_client"))
      {
         if (!JLinkDiscStart(1 /* listen_only */, device, port))
            LOG_ERR("[NETLINK] LAN discovery failed to bind UDP port %d -- "
                    "host picker will only show the static presets (macOS/"
                    "iOS Local Network permission denied or timed out?)\n",
                    JLINK_DISC_PORT);
      }
      else
         JLinkDiscStop();
   }
}

/* Discovered-host option list (task 4, #467): the LAN discovery beacon
 * (jlink_discover.c) finds peers, but libretro core options are a fixed
 * enumeration on every platform -- no core can offer a free-text field --
 * so a peer is useless until it becomes a selectable
 * virtualjaguar_netlink_host value.  Everything below wires that up.
 *
 * retro_core_option_v2_definition::values[] is a fixed-size array INLINE
 * in the struct (libretro.h), not a pointer, so option_defs_us (compiled
 * into libretro_core_options.h, already static storage duration) can be
 * mutated in place -- no separate "static so it outlives the call" array
 * is needed for the value list itself.  The value/label *strings* still
 * need their own static storage: netlink_peer_value/label below, since
 * they are built fresh from JLinkPeer data the frontend does not own. */
static char netlink_peer_value[JLINK_DISC_MAX_PEERS][JLINK_DISC_ADDR_MAX];
static char netlink_peer_label[JLINK_DISC_MAX_PEERS][128];

/* The three presets from libretro_core_options.h (127.0.0.1, jaghub.local,
 * vj_netlink.txt), snapshotted once from the pristine array before the
 * first peer splice.  Every rebuild below reads this copy rather than the
 * live option_defs_us array, which this same function overwrites -- so a
 * second rebuild can never mistake an already-spliced peer entry for a
 * preset. */
static struct retro_core_option_value netlink_host_presets[3];
static int netlink_host_presets_valid = 0;

/* Index of virtualjaguar_netlink_host in option_defs_us, found by key
 * rather than hard-coded so a reorder of the option table can't silently
 * corrupt the wrong option's value list.  Shared by the rebuild and the
 * retro_deinit() restore. */
static int netlink_host_option_index(void)
{
   int i;

   for (i = 0; option_defs_us[i].key; i++)
      if (!strcmp(option_defs_us[i].key, "virtualjaguar_netlink_host"))
         return i;
   return -1;
}

/* Rebuild virtualjaguar_netlink_host's value list from the current LAN
 * discovery peer table and push it to the frontend with a second
 * SET_CORE_OPTIONS_V2.  That is a legal call -- RetroArch's
 * core_option_manager tears down and rebuilds on it (runloop.c),
 * flushing current values to disk first -- but it IS a full teardown, so
 * callers must only invoke this when the peer set actually changed (see
 * the gated call site in retro_run()), never on a timer or per beacon.
 *
 * Values: 127.0.0.1, then one entry per peer labelled "<name> - <addr>"
 * (with " (JagLink)" / " (Voice Modem)" appended when the peer's device
 * differs from ours, so a mismatch is visible instead of silently
 * failing), then jaghub.local and vj_netlink.txt -- the existing presets
 * stay selectable, peers are added, not substituted. Capped at
 * JLINK_DISC_MAX_PEERS entries. */
static bool core_options_push(void);

static void netlink_rebuild_host_options(void)
{
   int idx, i, n, peer_count, my_device;
   char cur_host[128];
   /* What the link actually dials, as opposed to what the picker shows --
    * see netlink_resolve_host() and the mismatch call at the bottom. */
   char resolved_host[128];
   int cur_host_known;
   int cur_host_is_preset;
   int cur_host_found;
   int cur_host_was_listed;
   bool options_pushed;

   idx = netlink_host_option_index();
   if (idx < 0)
      return;

   /* Selected-host-expired check (review note from task 4, #467): read
    * the value currently active in the frontend BEFORE the value list is
    * overwritten below.  If it names a discovered peer that is about to
    * drop out of the rebuilt list, RetroArch's core_option_manager resets
    * the option to its first value (127.0.0.1) with no explanation --
    * warn on screen before that silently happens rather than after. */
   cur_host_known     = 0;
   cur_host_is_preset = 0;
   cur_host_found     = 0;
   cur_host_was_listed = 0;
   {
      struct retro_variable cur;

      cur.key = "virtualjaguar_netlink_host";
      cur.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &cur) && cur.value)
      {
         strncpy(cur_host, cur.value, sizeof(cur_host) - 1);
         cur_host[sizeof(cur_host) - 1] = '\0';
         cur_host_known = 1;
         cur_host_is_preset = !strcmp(cur_host, "127.0.0.1")
                               || !strcmp(cur_host, "jaghub.local")
                               || !strcmp(cur_host, "vj_netlink.txt");
         /* Was it in the list the frontend was offering?  A frontend with
          * free-form option entry (the standalone app) can hold a typed
          * address that was never a picker row: nothing "dropped off the
          * LAN" for that, so it must not draw the fallback warning below.
          * A list-only frontend never holds a value outside its list. */
         for (i = 0; option_defs_us[idx].values[i].value; i++)
            if (!strcmp(option_defs_us[idx].values[i].value, cur_host))
            {
               cur_host_was_listed = 1;
               break;
            }
      }
   }

   /* Resolve here, next to the cur_host read and BEFORE the
    * SET_CORE_OPTIONS_V2 push below: after that push the frontend may have
    * reset virtualjaguar_netlink_host (a selected peer that dropped off the
    * LAN is no longer in the value list), so a read afterwards would see a
    * value the running link never dialed. */
   netlink_resolve_host(resolved_host, sizeof(resolved_host), NULL, NULL,
                        NULL);

   if (!netlink_host_presets_valid)
   {
      for (i = 0; i < 3 && option_defs_us[idx].values[i].value; i++)
         netlink_host_presets[i] = option_defs_us[idx].values[i];
      netlink_host_presets_valid = 1;
   }

   n = 0;
   option_defs_us[idx].values[n++] = netlink_host_presets[0]; /* 127.0.0.1 */

   my_device = (JLinkDevice() == JLINK_DEVICE_VOICEMODEM)
               ? JLINK_DISC_DEV_VOICEMODEM : JLINK_DISC_DEV_JAGLINK;

   peer_count = JLinkDiscPeerCount();
   if (peer_count > JLINK_DISC_MAX_PEERS)
      peer_count = JLINK_DISC_MAX_PEERS;

   for (i = 0; i < peer_count; i++)
   {
      const JLinkPeer *peer;
      const char *devtag;
      const char *name;

      peer = JLinkDiscPeerAt(i);
      if (!peer)
         break;

      if (cur_host_known && !cur_host_is_preset
          && !strcmp(peer->addr, cur_host))
         cur_host_found = 1;

      /* Beacon-supplied name is untrusted and may be empty; fall back to
       * the address so the label is never just " - 1.2.3.4". */
      name = peer->name[0] ? peer->name : peer->addr;

      devtag = "";
      if (peer->device != my_device)
         devtag = (peer->device == JLINK_DISC_DEV_VOICEMODEM)
                  ? " (Voice Modem)" : " (JagLink)";

      strncpy(netlink_peer_value[i], peer->addr,
              sizeof(netlink_peer_value[i]) - 1);
      netlink_peer_value[i][sizeof(netlink_peer_value[i]) - 1] = '\0';

      snprintf(netlink_peer_label[i], sizeof(netlink_peer_label[i]),
               "%s - %s%s", name, peer->addr, devtag);

      option_defs_us[idx].values[n].value = netlink_peer_value[i];
      option_defs_us[idx].values[n].label = netlink_peer_label[i];
      n++;
   }

   option_defs_us[idx].values[n++] = netlink_host_presets[1]; /* jaghub.local */
   option_defs_us[idx].values[n++] = netlink_host_presets[2]; /* vj_netlink.txt */

   option_defs_us[idx].values[n].value = NULL;
   option_defs_us[idx].values[n].label = NULL;

   /* Through the shared push, not &options_us directly: a title that has
    * option explanations live (#841) must keep them across this rebuild. */
   options_pushed = core_options_push();

   /* SET_CORE_OPTIONS_V2 rebuilds RetroArch's whole core_option_manager
    * from these definitions, which carry no visibility field -- every
    * option comes back visible, not just virtualjaguar_netlink_host/port:
    * every group update_option_visibility() manages (CD-only keys,
    * cart-BIOS keys, per-port input remaps, mouse/rotary/analog tuning,
    * texdump/texture-replace) comes back too, and that function normally
    * only re-pushes SET_CORE_OPTIONS_DISPLAY for a group whose show_*
    * flag CHANGED since last call -- after this rebuild none of them did,
    * so nothing would re-push and every hidden row (e.g. mouse/rotary/
    * analog tuning on an ordinary RetroPad session, or the host row
    * itself in tcp_server mode, where discovery also runs) would reappear
    * and stay reappeared for the rest of the session.  Force a full
    * re-push of every managed key from current state -- see
    * visibility_force_push's declaration comment -- rather than
    * special-casing just the two keys this feature owns, so there is
    * still exactly one place that knows which rows are hidden when. */
   visibility_force_push = 1;
   update_option_visibility();

   /* SET_CORE_OPTIONS_V2 returns false on a frontend reporting core
    * options v2 unsupported (RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION <
    * 2) -- option_defs_us above was still mutated in place, but the
    * frontend never saw it, so the picker did NOT gain the peer.  Claiming
    * success here (or in the "Found N" toast below) would be the same
    * silent-failure class this fix wave exists to close. */
   if (options_pushed)
      LOG_INF("[NETLINK] host picker rebuilt: %d discovered peer%s\n",
              peer_count, peer_count == 1 ? "" : "s");
   else
      LOG_WRN("[NETLINK] SET_CORE_OPTIONS_V2 rejected by frontend (core "
              "options v2 unsupported?) -- host picker NOT updated, %d "
              "discovered peer%s not shown\n",
              peer_count, peer_count == 1 ? "" : "s");

   if (cur_host_known && !cur_host_is_preset && !cur_host_found
       && cur_host_was_listed)
   {
      LOG_WRN("[NETLINK] selected host %s dropped off the LAN -- falling "
              "back to 127.0.0.1\n", cur_host);
      netlink_osd("Selected host %s dropped off the LAN -- falling back "
                  "to 127.0.0.1", cur_host);
   }

   /* Only the "found" case gets a toast.  peer_count == 0 means this
    * rebuild was triggered by the last peer expiring, not a new one
    * arriving -- "Found 0 Jaguar host(s)" would tell the player nothing
    * they don't already know from the dropped-selection warning above (if
    * their host was the one that expired) or from the host list simply
    * being back down to the static presets (if it wasn't).  Also gated on
    * options_pushed: if the frontend rejected the rebuild, the picker
    * still shows the old list, so telling the player their host was
    * "Found" would be a lie -- see the LOG_WRN above. */
   if (peer_count > 0 && options_pushed)
      netlink_osd("Found %d Jaguar host(s) on the LAN", peer_count);

   /* Device-mismatch check (fix wave, PR review finding 3): the scan in
    * netlink_apply() runs BEFORE the JLinkDiscStart() call in that same
    * function, and a real JLinkDiscStart() resets the peer table -- so on
    * a persisted-config load (saved tcp_client + a host that turns out to
    * beacon the other device) the apply-time scan always sees an empty
    * table, and the OSD dedup there never re-fires once the peer shows up
    * ~1s later because (mode, device, host) hasn't changed.  This rebuild
    * only runs once the peer table just finished being repopulated from
    * live beacon data, so check again here -- gated on JLinkMode() rather
    * than the option string because JLinkMode() reflects what actually
    * got dialed (a socket-level TCP connect succeeds regardless of the
    * remote's device type; the mismatch is a protocol-level problem this
    * warning exists to surface before it manifests as silence).
    *
    * Compares the RESOLVED host, not cur_host (#501): cur_host is the raw
    * picker value, which under the "From file" preset is the literal
    * sentinel "vj_netlink.txt" -- never equal to a peer's dotted-quad addr,
    * so this whole check used to be dead for that configuration, and under
    * a VJ_NETLINK_HOST override it scanned for the wrong address entirely.
    * cur_host stays raw above because the expired-selection warning is
    * about what the PICKER shows, which is a different question. */
   if (JLinkMode() == JLINK_MODE_TCP_CLIENT)
      netlink_check_device_mismatch(resolved_host[0] ? resolved_host
                                                     : "127.0.0.1");
}

/* Gate for per-title enhancement defaults (issue #368). Read raw (never
 * through get_variable_pertitle()) at the top of check_variables() and once
 * in retro_load_game() before the hires read, so it is never itself
 * substituted by the DB. Defaults to enabled so headless callers/tests that
 * never read the option still get stock behaviour identical to "enabled"
 * with no DB match. */
static bool pertitle_enabled = true;

/* Blit-memo mode the option asked for, remembered because check_variables()
 * runs before ResolveBootConfig() on the load path and so cannot yet tell
 * cartridge from CD content (BlitMemoSetMode refuses the latter). */
static int blit_memo_requested = BLIT_MEMO_OFF;

/* Default value registered for a core option key, from the v2 definitions
 * in option_defs_us[] (libretro_core_options.h). */
static const char *core_option_default(const char *key)
{
   size_t i;
   for (i = 0; option_defs_us[i].key; i++)
      if (!strcmp(option_defs_us[i].key, key))
         return option_defs_us[i].default_value;
   return NULL;
}

/* Known-bad (negative-entry, issue #464) warnings: latched per option key
 * for the lifetime of the loaded content, not per read -- check_variables()
 * re-reads every option on load AND on every frontend variable-update
 * notification, so an unlatched warning would spam the log once per
 * option-menu visit for the whole session. Reset alongside every other
 * per-load titledb static: retro_load_game(), retro_unload_game() and
 * retro_deinit() (iOS cannot dlclose a core, so statics must be reset by
 * hand, not left to process teardown -- same reasoning as
 * hook_restart_notice_logged next to each of these resets). */
#define TITLEDB_NEG_WARN_MAX 8
static char negative_warned_keys[TITLEDB_NEG_WARN_MAX][64];
static int  negative_warned_count = 0;

static void titledb_reset_negative_warnings(void)
{
   negative_warned_count = 0;
}

/* Returns true if `key` was already warned about this load (and marks it
 * warned if not). A full latch table degrades to "warn every time" for
 * keys past TITLEDB_NEG_WARN_MAX rather than crashing or dropping the
 * warning -- there are a handful of core options total, so 8 slots is
 * generous headroom, not a hard cap that matters in practice. */
static bool titledb_negative_warn_seen(const char *key)
{
   int i;
   size_t len;

   for (i = 0; i < negative_warned_count; i++)
      if (!strcmp(negative_warned_keys[i], key))
         return true;

   if (negative_warned_count < TITLEDB_NEG_WARN_MAX)
   {
      len = strlen(key);
      if (len >= sizeof(negative_warned_keys[0]))
         len = sizeof(negative_warned_keys[0]) - 1;
      memcpy(negative_warned_keys[negative_warned_count], key, len);
      negative_warned_keys[negative_warned_count][len] = '\0';
      negative_warned_count++;
   }
   return false;
}

/* Compounding-settings warning (issue #595).
 *
 * The RISC idle-loop fast-forward (virtualjaguar_risc_idle_skip) is the
 * largest speed lever the core has (66-87% less DSP interpretation on the
 * titles measured, #569, plus the GPU port), and DSPExec()/GPUExec() gate
 * it off entirely whenever certain other options are active -- see the
 * gate comment at the top of DSPExec() in src/jerry/dsp.c.  So a user who
 * enables one of them on a borderline-slow title pays its cost AND silently
 * forfeits the bigger win: it reads as "this made it much slower" with
 * nothing anywhere to explain why.  Name the suppressor in the log.  (The
 * RISC clock scale used to be on this list; it is not any more -- the skip
 * is exact under any scale, see the gate comment in DSPExec().)
 *
 * Warn, never override.  User-set values always win -- the same hard rule
 * get_variable_pertitle() honours for known-bad titledb entries -- so this
 * only reports the conflict; nothing here changes a setting.
 *
 * The list mirrors the gate EXACTLY, and three plausible-looking options are
 * deliberately absent because they are not in it: the RISC clock scale, the
 * M68K clock scale (m68kClockScalePct appears in the DSP's budget arithmetic
 * but not in the gate) and Blitter Bus Timing (vjs.blitterTiming never reaches
 * busArbiter.enabled -- only virtualjaguar_dram_timing sets that).  Warning
 * on any of them would be a false positive on the most likely overclock
 * combination of all.  The vjtrace/watchpoint suppressor is omitted too: it
 * is dev-facing and can be armed long after check_variables() has run.
 *
 * Latched once per load, exactly like the [titledb] known-bad warnings
 * above and reset in the same three places -- check_variables() re-reads
 * every option on every frontend variable-update notification, so an
 * unlatched warning would fire once per option-menu visit for a whole
 * session. */
static int perf_conflict_warned = 0;

static void perf_conflict_reset(void)
{
   perf_conflict_warned = 0;
}

static void perf_conflict_append(char *buf, size_t cap, const char *what)
{
   size_t used = strlen(buf);

   if (used + 2 >= cap)
      return;
   if (used > 0)
   {
      strncat(buf, ", ", cap - used - 1);
      used += 2;
   }
   strncat(buf, what, cap - used - 1);
}

/* Which options currently switch the RISC idle-skip off.  Mirrors the gate
 * at the top of DSPExec() (src/jerry/dsp_exec_untimed.h) -- see the comment
 * above for what is deliberately absent.  Blit memoization is absent too
 * (#952): it no longer switches the skip off.  Shared by the log warning below and the option
 * sublabel (#841), so the two can never name different suppressors. */
#define IDLE_SUP_DRAM  1u
#define IDLE_SUP_PIPE  2u

static unsigned idle_skip_suppressor_mask(void)
{
   unsigned mask = 0;

   if (busArbiter.enabled)
      mask |= IDLE_SUP_DRAM;
   if (vjs.gpuPipelineTiming)
      mask |= IDLE_SUP_PIPE;
   return mask;
}

static void perf_warn_idle_skip_suppressed(void)
{
   char who[192];
   unsigned mask;

   if (perf_conflict_warned || !vjs.riscIdleSkip)
      return;

   who[0] = '\0';
   mask = idle_skip_suppressor_mask();
   if (mask & IDLE_SUP_DRAM)
      perf_conflict_append(who, sizeof(who), "virtualjaguar_dram_timing");
   if (mask & IDLE_SUP_PIPE)
      perf_conflict_append(who, sizeof(who), "virtualjaguar_gpu_pipeline_timing");

   if (who[0] == '\0')
      return;

   LOG_WRN("[perf] virtualjaguar_risc_idle_skip is enabled but suppressed by: "
           "%s -- the GPU/DSP idle-loop fast-forward is doing nothing, so this "
           "combination can run slower than idle-skip alone. Your settings "
           "are honored, not overridden.\n", who);
   perf_conflict_warned = 1;
}

/* Option explanations (issue #841).
 *
 * The core makes settings decisions the menu cannot show: a per-title DB row
 * fills in an option left at its default, the enhancement profile drops or
 * demotes those presets, and some options silently switch others off (the
 * idle-skip suppressors above).  Two surfaces tell the player, both mirroring
 * the [titledb] / [perf] log lines so screen and log agree:
 *
 *   - OSD notices (SET_MESSAGE_EXT, via netlink_osd()), edge-triggered and
 *     latched once per load: one when presets were applied, one when the
 *     profile suppressed or demoted them;
 *   - the affected options' `info` (sublabel) amended with one sentence, by
 *     re-pushing SET_CORE_OPTIONS_V2 with the option COUNT unchanged.
 *
 * Observation, not recomputation: get_variable_pertitle() is the single
 * place a preset is substituted or dropped, so it records what it did per
 * key (explain_observe) and this code only formats that record.
 *
 * Re-push contract.  A V2 push makes RetroArch tear down and rebuild its
 * option manager (runloop.c): the old values are flushed to disk, the
 * game/folder option flags are cleared, and the new manager re-detects the
 * per-game / per-folder file from the content path and reloads values from
 * it -- so the user's values survive (verified against RetroArch's
 * runloop.c, see docs/settings-and-performance-guide.md).  A rebuild resets
 * every row to visible, hence the visibility_force_push after each push.
 * The push happens ONLY at load end and from check_variables() when an
 * option change alters the amendment set -- never per frame, and NEVER from
 * inside update_option_visibility() (the frontend's update-display callback
 * runs while its menu is iterating options).  The user's value is never
 * written back (no SET_VARIABLE): the combination is explained, not fixed.
 *
 * option_defs_us / options_us are never mutated by this code: amended
 * definitions live in a static copy, so unload (and the iOS no-dlclose
 * static reset in retro_deinit) restores the originals simply by pushing
 * &options_us again or by forgetting the copy. */
#define EXPLAIN_MAX_OBS     8
#define EXPLAIN_MAX_AMEND   8
#define EXPLAIN_NOTE_MAX    384
#define EXPLAIN_INFO_MAX    3072
#define EXPLAIN_DEFS_MAX    144

#define EXPLAIN_OBS_NONE    0
#define EXPLAIN_OBS_APPLIED 1  /* DB value substituted for a default option */
#define EXPLAIN_OBS_DROPPED 2  /* DB value withheld by the enhancement profile */

/* Compile-time guard (C89 negative-array trick): the static copy below must
 * hold every definition plus the terminator.  Adding options past the limit
 * fails the build here instead of truncating the pushed table. */
typedef char explain_defs_fit_check
   [(sizeof(option_defs_us) / sizeof(option_defs_us[0])
     <= EXPLAIN_DEFS_MAX) ? 1 : -1];

typedef struct {
   char key[64];
   char value[32];
   char reason[64];
   int  state;
   int  cls;
} explain_obs_t;

typedef struct {
   int  idx;                      /* index into option_defs_us */
   char note[EXPLAIN_NOTE_MAX];
} explain_amend_t;

static explain_obs_t   explain_obs[EXPLAIN_MAX_OBS];
static int             explain_obs_count;
static explain_amend_t explain_cur[EXPLAIN_MAX_AMEND]; /* live in frontend */
static int             explain_cur_n;
static int             explain_pushed;   /* amended defs are live */
static int             explain_load_notice_done;
static int             explain_suppress_notice_done;
static char            explain_info_buf[EXPLAIN_MAX_AMEND][EXPLAIN_INFO_MAX];
static struct retro_core_option_v2_definition
                       explain_defs[EXPLAIN_DEFS_MAX];
static struct retro_core_options_v2 explain_opts;

static int explain_find_def(const char *key)
{
   int i;

   for (i = 0; option_defs_us[i].key; i++)
      if (!strcmp(option_defs_us[i].key, key))
         return i;
   return -1;
}

/* Short option name for prose: the definition's desc without its trailing
 * parenthetical ("Blitter Bus Timing (Experimental)" -> "Blitter Bus
 * Timing").  Taken from the definitions so wording changes cannot drift. */
static void explain_option_name(int idx, char *out, size_t cap)
{
   const char *desc = option_defs_us[idx].desc;
   size_t len = strlen(desc);
   const char *p;

   if (len > 0 && desc[len - 1] == ')')
   {
      /* Last " (" that is balanced back to the closing paren. */
      for (p = desc + len - 1; p > desc; p--)
         if (p[0] == '(' && p[-1] == ' ')
         {
            len = (size_t)(p - desc) - 1;
            break;
         }
   }
   if (len >= cap)
      len = cap - 1;
   memcpy(out, desc, len);
   out[len] = '\0';
}

/* Human text for a value: its label when the definition has one, else
 * on/off for the enabled/disabled pairs, else the raw value. */
static const char *explain_value_text(int idx, const char *value)
{
   const struct retro_core_option_value *v = option_defs_us[idx].values;

   for (; v->value; v++)
      if (!strcmp(v->value, value))
      {
         if (v->label)
            return v->label;
         break;
      }
   if (!strcmp(value, "enabled"))
      return "on";
   if (!strcmp(value, "disabled"))
      return "off";
   return value;
}

/* Record what get_variable_pertitle() did with `key` on this read.  A key
 * never observed non-NONE stays out of the table; one that was is updated in
 * place, so a user choosing a value (APPLIED -> NONE) retires its note. */
static void explain_observe(const char *key, int state, const char *value,
                            int cls, const char *reason)
{
   int i;
   explain_obs_t *o = NULL;

   for (i = 0; i < explain_obs_count; i++)
      if (!strcmp(explain_obs[i].key, key))
      {
         o = &explain_obs[i];
         break;
      }
   if (!o)
   {
      if (state == EXPLAIN_OBS_NONE || explain_obs_count >= EXPLAIN_MAX_OBS)
         return;
      o = &explain_obs[explain_obs_count++];
      snprintf(o->key, sizeof(o->key), "%s", key);
   }
   o->state = state;
   o->cls   = cls;
   snprintf(o->value, sizeof(o->value), "%s", value ? value : "");
   snprintf(o->reason, sizeof(o->reason), "%s", reason ? reason : "");
}

/* Add `note` to the amendment for option `idx`, keeping the list sorted by
 * idx (so the set compares equal regardless of observation order) and
 * joining several notes for one option with a space. */
static void explain_add(explain_amend_t *list, int *n, int idx,
                        const char *note)
{
   int i, j;
   size_t used;

   for (i = 0; i < *n; i++)
      if (list[i].idx == idx)
      {
         used = strlen(list[i].note);
         if (used + 2 < sizeof(list[i].note))
            snprintf(list[i].note + used, sizeof(list[i].note) - used,
                     " %s", note);
         return;
      }
   if (*n >= EXPLAIN_MAX_AMEND)
      return;
   for (i = 0; i < *n && list[i].idx < idx; i++)
      ;
   for (j = *n; j > i; j--)
      list[j] = list[j - 1];
   list[i].idx = idx;
   snprintf(list[i].note, sizeof(list[i].note), "%s", note);
   (*n)++;
}

/* The amendment set implied by the current state. */
static void explain_compute(explain_amend_t *out, int *count)
{
   int i, idx, n = 0;
   unsigned mask;
   char note[EXPLAIN_NOTE_MAX];
   char who[192];
   char name[64];

   for (i = 0; i < explain_obs_count; i++)
   {
      const explain_obs_t *o = &explain_obs[i];

      if (o->state == EXPLAIN_OBS_NONE)
         continue;
      idx = explain_find_def(o->key);
      if (idx < 0)
         continue;
      if (o->state == EXPLAIN_OBS_APPLIED)
         snprintf(note, sizeof(note),
                  "This game: set to %s by its per-title preset. Choose a "
                  "value to override.", explain_value_text(idx, o->value));
      else
         snprintf(note, sizeof(note),
                  "This game's per-title preset (%s) is not applied: %s. "
                  "Choose it yourself to use it anyway.",
                  explain_value_text(idx, o->value), o->reason);
      explain_add(out, &n, idx, note);
   }

   mask = vjs.riscIdleSkip ? idle_skip_suppressor_mask() : 0;
   idx  = mask ? explain_find_def("virtualjaguar_risc_idle_skip") : -1;
   if (idx >= 0)
   {
      who[0] = '\0';
      if (mask & IDLE_SUP_DRAM)
         i = explain_find_def("virtualjaguar_dram_timing");
      else
         i = -1;
      if (i >= 0)
      {
         explain_option_name(i, name, sizeof(name));
         perf_conflict_append(who, sizeof(who), name);
      }
      if (mask & IDLE_SUP_PIPE)
         i = explain_find_def("virtualjaguar_gpu_pipeline_timing");
      else
         i = -1;
      if (i >= 0)
      {
         explain_option_name(i, name, sizeof(name));
         perf_conflict_append(who, sizeof(who), name);
      }
      if (who[0])
      {
         snprintf(note, sizeof(note), "Inactive: suppressed by %s.", who);
         explain_add(out, &n, idx, note);
      }
   }
   *count = n;
}

/* Push the current definitions: &options_us untouched when nothing is
 * amended, else the static amended copy.  Shared with the netlink host
 * picker rebuild, which also pushes definitions and must not undo these.
 * The return value is the frontend's, which is "categories enabled", not
 * "accepted" -- callers wanting more than best-effort must not read it
 * as success. */
static bool core_options_push(void)
{
   size_t n, i;

   if (explain_cur_n == 0)
      return environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &options_us);

   for (n = 0; option_defs_us[n].key; n++)
      ;
   memcpy(explain_defs, option_defs_us, (n + 1) * sizeof(explain_defs[0]));
   for (i = 0; i < (size_t)explain_cur_n; i++)
   {
      struct retro_core_option_v2_definition *d =
         &explain_defs[explain_cur[i].idx];
      const char *orig = d->info;

      snprintf(explain_info_buf[i], sizeof(explain_info_buf[i]), "%s%s%s",
               explain_cur[i].note, orig ? " " : "", orig ? orig : "");
      d->info = explain_info_buf[i];
      /* A categorized info string would shadow the amended one. */
      d->info_categorized = NULL;
   }
   explain_opts.categories  = options_us.categories;
   explain_opts.definitions = explain_defs;
   return environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &explain_opts);
}

/* Re-push definitions and put the frontend's row visibility back: the
 * rebuild resets every row to visible (see visibility_force_push). */
static void explain_repush(void)
{
   unsigned version = 0;

   /* Do not send V2 definitions to a frontend that said it cannot take
    * them.  (core_options_push() itself stays ungated: the netlink picker
    * has always pushed unconditionally and handles a refusal.) */
   if (!environ_cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version))
      version = 0;
   if (version < 2)
      return;
   core_options_push();
   visibility_force_push = 1;
   update_option_visibility();
}

static int explain_same(const explain_amend_t *next, int next_n)
{
   int i;

   if (next_n != explain_cur_n)
      return 0;
   for (i = 0; i < next_n; i++)
      if (next[i].idx != explain_cur[i].idx
          || strcmp(next[i].note, explain_cur[i].note) != 0)
         return 0;
   return 1;
}

/* OSD notices.  Each latches for the load, so a menu visit or a repeated
 * check_variables() never repeats it. */
static void explain_flush_notices(void)
{
   int i, idx, ne = 0, nc = 0;
   const char *title = TitleDBTitleName();
   char enh[160], compat[160], name[64], piece[96];

   if (!title)
      title = "This title";

   if (!explain_load_notice_done)
   {
      explain_load_notice_done = 1;
      enh[0] = compat[0] = '\0';
      for (i = 0; i < explain_obs_count; i++)
      {
         const explain_obs_t *o = &explain_obs[i];

         if (o->state != EXPLAIN_OBS_APPLIED)
            continue;
         idx = explain_find_def(o->key);
         if (idx < 0)
            continue;
         explain_option_name(idx, name, sizeof(name));
         snprintf(piece, sizeof(piece), "%s %s", name,
                  explain_value_text(idx, o->value));
         if (o->cls == TITLEDB_CLASS_COMPATIBILITY)
         {
            perf_conflict_append(compat, sizeof(compat), piece);
            nc++;
         }
         else
         {
            perf_conflict_append(enh, sizeof(enh), piece);
            ne++;
         }
      }
      if (ne && nc)
         netlink_osd("%s: %s (enhancement preset%s); %s (compatibility "
                     "preset%s)", title, enh, ne > 1 ? "s" : "", compat,
                     nc > 1 ? "s" : "");
      else if (ne)
         netlink_osd("%s: %s (enhancement preset%s)", title, enh,
                     ne > 1 ? "s" : "");
      else if (nc)
         netlink_osd("%s: %s (compatibility preset%s)", title, compat,
                     nc > 1 ? "s" : "");
   }

   if (!explain_suppress_notice_done)
      for (i = 0; i < explain_obs_count; i++)
         if (explain_obs[i].state == EXPLAIN_OBS_DROPPED)
         {
            explain_suppress_notice_done = 1;
            netlink_osd("%s: per-title enhancement presets not applied (%s)",
                        title, explain_obs[i].reason);
            break;
         }
}

/* Called once the load has resolved every option (end of retro_load_game)
 * and from check_variables() afterwards.  Notices first, then the sublabel
 * re-push -- which happens only when the amendment SET changed. */
static void explain_update(void)
{
   explain_amend_t next[EXPLAIN_MAX_AMEND];
   int next_n = 0;

   if (!environ_cb)
      return;
   explain_flush_notices();
   explain_compute(next, &next_n);
   if (explain_same(next, next_n))
      return;
   memcpy(explain_cur, next, sizeof(next[0]) * (size_t)next_n);
   explain_cur_n  = next_n;
   explain_pushed = (next_n > 0);
   explain_repush();
}

/* Per-load / unload / deinit reset, iOS-no-dlclose safe.
 *   0 load start: forget observations and notice latches only.  The live
 *     amendment record is kept so a stale one from a title that was never
 *     unloaded is diffed away (and restored) at this load's explain_update.
 *   1 unload: forget everything and put the original definitions back.
 *   2 deinit: forget everything, push nothing (the core is going away; the
 *     next retro_set_environment pushes the pristine tables). */
static void explain_reset(int mode)
{
   int restore = (mode == 1 && explain_pushed && environ_cb);

   explain_obs_count            = 0;
   explain_load_notice_done     = 0;
   explain_suppress_notice_done = 0;
   if (mode == 0)
      return;
   explain_cur_n  = 0;
   explain_pushed = 0;
   if (restore)
      explain_repush();
}

/* Enhancement profile (P9, docs/perf-audit-2026-08.md).
 *
 * The titledb enables expensive visual enhancements (internal resolution
 * 2x, true color) by default for titles verified to benefit -- but the
 * hi-res render + shadow path they turn on is ~30% of AvP's frame on the
 * host, which is the difference between playable and not on slow devices.
 * The profile decides whether those DB DEFAULTS may apply at all:
 *
 *   quality      apply them (the pre-profile behaviour, unchanged);
 *   performance  never apply them;
 *   auto         apply them on capable hosts; behave like 'performance'
 *                when (a) the build targets 32-bit ARM -- there is no
 *                per-platform define reaching C for the rpi / classic_armv7
 *                makefile targets, so the compiler's own __arm__ /
 *                __aarch64__ macros are the platform signal -- or (b) the
 *                frontend's audio-buffer status reports underrun danger
 *                for ENH_DEMOTE_UNDERRUN_FRAMES consecutive frames inside
 *                the first ENH_WATCH_WINDOW_FRAMES of a session (the same
 *                signal auto-frameskip consumes, #684).
 *
 * ONLY titledb-sourced defaults are affected.  get_variable_pertitle()
 * substitutes a DB value only when the user left the option at its
 * registered default, so an explicit user choice is out of this code's
 * reach by construction -- the DB's one hard rule ("user-set values
 * always win") holds for the profile too.
 *
 * The runtime demotion (b) is evaluated ONLY during the first
 * ENH_WATCH_WINDOW_FRAMES of a loaded session, because dropping the
 * internal resolution is a live geometry switch: confined to the first
 * seconds it lands during boot logos/menus rather than mid-game, and a
 * transient stall later in the session (shader compile, background task)
 * can never yank the resolution out from under the player.  All of this
 * is host-side presentation state -- never serialized. */
#if defined(__arm__) && !defined(__aarch64__)
#define ENHANCEMENT_PLATFORM_SLOW 1
#else
#define ENHANCEMENT_PLATFORM_SLOW 0
#endif

/* ~10 s NTSC watch window; demote after ~3 s of sustained underrun danger. */
#define ENH_WATCH_WINDOW_FRAMES    600
#define ENH_DEMOTE_UNDERRUN_FRAMES 180

static int enhancement_profile_opt;      /* 0 auto / 1 quality / 2 performance */
static int enhancement_auto_demoted;     /* runtime latch: 'auto' measured an
                                          * overrun this load and demoted */
static int enhancement_suppress_logged;  /* one [perf] line per load */
static int titledb_enhancement_applied;  /* a DB enhancement default was
                                          * substituted this load (arms the
                                          * 'auto' watch: nothing applied ->
                                          * nothing to demote) */
static int hires_from_titledb;           /* this session's 2x came from the DB,
                                          * not from the user (see the load-time
                                          * latch in retro_load_game) */
static unsigned enhancement_watch_frames;   /* frames since load, saturating
                                             * at ENH_WATCH_WINDOW_FRAMES */
static unsigned enhancement_underrun_run;   /* consecutive underrun frames */

/* Per-load reset, same three call sites as titledb_reset_negative_warnings()
 * (retro_load_game / retro_unload_game / retro_deinit -- iOS cannot dlclose
 * a core, so statics must be reset by hand).  enhancement_profile_opt itself
 * is re-read from the option, not reset here. */
static void enhancement_profile_reset(void)
{
   enhancement_auto_demoted    = 0;
   enhancement_suppress_logged = 0;
   titledb_enhancement_applied = 0;
   hires_from_titledb          = 0;
   enhancement_watch_frames    = 0;
   enhancement_underrun_run    = 0;
}

/* Raw read (never through get_variable_pertitle()), same reasoning as the
 * pertitle gate: a DB row must not be able to pick its own profile.  Called
 * at the top of check_variables() and once in retro_load_game() before the
 * hires latch, which runs before check_variables(). */
static void enhancement_profile_read(void)
{
   struct retro_variable var;
   var.key   = "virtualjaguar_enhancement_profile";
   var.value = NULL;
   enhancement_profile_opt = 0;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "quality") == 0)
         enhancement_profile_opt = 1;
      else if (strcmp(var.value, "performance") == 0)
         enhancement_profile_opt = 2;
   }
}

/* The keys the profile governs: the expensive visual enhancements the perf
 * audit measured.  Deliberately a curated list, not "every DB pair" -- a
 * future compatibility row (e.g. a controller type) is not an enhancement
 * and must keep applying whatever the profile says, and a future speedup
 * row (blit_memo) would be exactly backwards to suppress on slow hosts. */
static int enhancement_profile_governs(const char *key)
{
   return strcmp(key, "virtualjaguar_internal_resolution") == 0
       || strcmp(key, "virtualjaguar_true_color") == 0;
}

/* Does the profile currently resolve to "suppress the DB enhancement
 * defaults"?  On yes, *reason names why for the log line. */
static int enhancement_profile_suppressing(const char **reason)
{
   if (enhancement_profile_opt == 1)
      return 0;
   if (enhancement_profile_opt == 2)
   {
      *reason = "performance profile selected";
      return 1;
   }
#if ENHANCEMENT_PLATFORM_SLOW
   *reason = "32-bit ARM host";
   return 1;
#else
   if (enhancement_auto_demoted)
   {
      *reason = "measured frame-budget overrun";
      return 1;
   }
   return 0;
#endif
}

/* Should the 'auto' runtime watch be running?  Also consulted by
 * init_frameskip() to decide whether the audio-buffer status callback
 * must stay registered while frameskip itself is disabled. */
static int enhancement_watch_wanted(void)
{
   return !ENHANCEMENT_PLATFORM_SLOW
       && enhancement_profile_opt == 0
       && !enhancement_auto_demoted
       && titledb_enhancement_applied
       && enhancement_watch_frames < ENH_WATCH_WINDOW_FRAMES;
}

/* GET_VARIABLE with per-title defaults (issue #368) and known-bad refusal
 * (issue #464).
 *
 * Positive path (#368, unchanged): when the frontend's value equals the
 * option's registered default (the user never touched it) and the loaded
 * title has a DB entry for this key, substitute the DB value. Logs once
 * per read via LOG_INF.
 *
 * Negative path (#464): a per-title DEFAULT substitution must never be
 * unsafe, so it is refused (with a warning) if TitleDBUnsafeValue() flags
 * it -- the option falls back to whatever the frontend/registered default
 * already gave it, exactly as if this title had no DB row at all. A
 * user's own EXPLICIT choice is always honoured -- refusing it would
 * break the DB's one hard rule ("user-set values always win") -- but a
 * matching negative entry still logs a warning, latched once per key per
 * load, so a bug report against that title starts from the right
 * hypothesis instead of a multi-session investigation (see #463). Gated
 * by the same pertitle_enabled switch as the positive path: one feature,
 * one on/off knob, documented in docs/enhancement-hooks.md. */
static bool get_variable_pertitle(struct retro_variable *var)
{
   bool ok = environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, var) && var->value;
   const char *ovr, *def;
   int at_default;
   int noted = 0;  /* an APPLIED/DROPPED observation was recorded (#841) */

   if (!pertitle_enabled)
   {
      explain_observe(var->key, EXPLAIN_OBS_NONE, NULL, 0, NULL);
      return ok;
   }

   def = core_option_default(var->key);
   ovr = TitleDBOverride(var->key);
   at_default = (!ok || (def && !strcmp(var->value, def)));

   /* Enhancement profile (P9): when the profile resolves to 'performance',
    * a DB enhancement default is dropped HERE, before the substitution --
    * exactly as if the title had no row for this key.  Explicit user
    * choices never reach this branch (the substitution below only fires
    * with the option at its registered default), so they are untouched. */
   if (ovr && enhancement_profile_governs(var->key)
       && TitleDBOverrideClass(var->key) != TITLEDB_CLASS_COMPATIBILITY)
   {
      const char *why = NULL;
      if (enhancement_profile_suppressing(&why))
      {
         if (!enhancement_suppress_logged)
         {
            const char *title = TitleDBTitleName();
            if (enhancement_profile_opt == 2)
               LOG_INF("[perf] enhancement profile 'performance': not "
                       "applying %s's per-title enhancement defaults (%s). "
                       "Options you set yourself are honored as always.\n",
                       title ? title : "this title", why);
            else
               LOG_WRN("[perf] enhancement profile 'auto': not applying "
                       "%s's per-title enhancement defaults (%s). Options "
                       "you set yourself are honored as always.\n",
                       title ? title : "this title", why);
            enhancement_suppress_logged = 1;
         }
         /* Only a preset that WOULD have applied (option at default) was
          * actually dropped; an explicit user value was never in play. */
         if (at_default)
         {
            explain_observe(var->key, EXPLAIN_OBS_DROPPED, ovr,
                            TITLEDB_CLASS_ENHANCEMENT, why);
            noted = 1;
         }
         ovr = NULL;
      }
   }

   if (ovr && at_default)
   {
      if (TitleDBUnsafeValue(var->key, ovr, def))
      {
         if (!titledb_negative_warn_seen(var->key))
            LOG_WRN("[titledb] %s: %s=%s is known-bad for this title -- "
                    "refusing the per-title default, staying at %s\n",
                    TitleDBTitleName(), var->key, ovr,
                    def ? def : "(unset)");
         explain_observe(var->key, EXPLAIN_OBS_NONE, NULL, 0, NULL);
         return ok;
      }
      LOG_INF("[titledb] %s: %s=%s (option at default)\n",
              TitleDBTitleName(), var->key, ovr);
      var->value = ovr;
      /* A preset equal to the registered default changes nothing the
       * player could see (a real frontend reports the default for an
       * untouched option, so e.g. an idle-skip row of "enabled" is a
       * no-op there): keep the log line above, but neither notice nor
       * sublabel should claim a change. */
      if (def && !strcmp(ovr, def))
         explain_observe(var->key, EXPLAIN_OBS_NONE, NULL, 0, NULL);
      else
         explain_observe(var->key, EXPLAIN_OBS_APPLIED, ovr,
                         TitleDBOverrideClass(var->key), NULL);
      /* Arms the enhancement-profile 'auto' watch: a session where no DB
       * enhancement default applied has nothing to demote. */
      if (enhancement_profile_governs(var->key)
          && TitleDBOverrideClass(var->key) != TITLEDB_CLASS_COMPATIBILITY)
         titledb_enhancement_applied = 1;
      return true;
   }

   if (!noted)
      explain_observe(var->key, EXPLAIN_OBS_NONE, NULL, 0, NULL);

   if (ok && TitleDBUnsafeValue(var->key, var->value, def)
       && !titledb_negative_warn_seen(var->key))
      LOG_WRN("[titledb] %s: %s=%s is known-bad for this title "
              "(explicit user choice honored)\n",
              TitleDBTitleName(), var->key, var->value);

   return ok;
}

/* Port 2 controller type as the CORE OPTION alone resolves it, with no
 * regard for what the frontend may have set.  Factored out of
 * check_variables() because retro_set_controller_port_device() has to be
 * able to re-resolve the option the moment the frontend releases its claim
 * -- nothing schedules a check_variables() for it, so deferring to "the
 * next one" meant a frontend's routine post-load JOYPAD/NONE assignment
 * detached the mouse for the rest of the session.
 *
 * Called from retro_set_controller_port_device() it can run before
 * retro_load_game(): TitleDBOverride() returns NULL with no title loaded,
 * so it degrades to a plain GET_VARIABLE.  The "auto -> per-title DB" leg
 * of the documented precedence genuinely cannot fire on that early call;
 * the check_variables() during retro_load_game() resolves it properly. */
static InputDevType p2_device_from_option(bool *teamtap)
{
   struct retro_variable var;
   InputDevType p2 = INPUTDEV_PAD;

   /* One option key resolves BOTH the peripheral and the adapter, so the
    * two can never be selected together (#513). */
   *teamtap = false;

   var.key   = "virtualjaguar_p2_device";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (!strcmp(var.value, "teamtap"))
         *teamtap = true;
      else if (!strcmp(var.value, "mouse_st"))
         p2 = INPUTDEV_MOUSE_ST;
      else if (!strcmp(var.value, "mouse_amiga"))
         p2 = INPUTDEV_MOUSE_AMIGA_ON_ST;
      else if (!strcmp(var.value, "mouse_amiga_adapter"))
         p2 = INPUTDEV_MOUSE_AMIGA_ADAPTER;
      else if (!strcmp(var.value, "rotary"))
         p2 = INPUTDEV_ROTARY;
      else if (!strcmp(var.value, "analog"))
         p2 = INPUTDEV_ANALOG;
      else if (!strcmp(var.value, "driving"))
         p2 = INPUTDEV_DRIVING;
      else if (!strcmp(var.value, "paddle"))
         p2 = INPUTDEV_PADDLE;
      else if (!strcmp(var.value, "6d"))
         p2 = INPUTDEV_6D;
      /* "pad" and "auto" (with no DB row) both mean pad. */
   }

   return p2;
}

/* Port 1 controller type, same contract as p2_device_from_option().
 *
 * Port 1 offers pad, rotary, or the analog / driving controller (#437 --
 * TR10 restricts the bank-switching device to neither socket).  It needed
 * no such helper while it was pad-only -- retro_set_controller_port_device()
 * could hardcode
 * INPUTDEV_PAD when the frontend released the port -- but with a rotary
 * reachable there, that hardcode would re-detach it on a frontend's
 * routine post-load JOYPAD assignment, which is exactly the bug the port-2
 * helper exists to prevent.
 *
 * No titledb row will ever select a rotary (design spec section 4.7):
 * selecting one removes Up and Down from row 0, so a player using a pad on
 * that title would lose menu navigation entirely.  That is a functional
 * break, not a preference, so the rotary is opt-in always. */
static InputDevType p1_device_from_option(bool *teamtap)
{
   struct retro_variable var;
   InputDevType p1 = INPUTDEV_PAD;

   *teamtap = false;

   var.key   = "virtualjaguar_p1_device";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (!strcmp(var.value, "teamtap"))
         *teamtap = true;
      else if (!strcmp(var.value, "rotary"))
         p1 = INPUTDEV_ROTARY;
      else if (!strcmp(var.value, "analog"))
         p1 = INPUTDEV_ANALOG;
      else if (!strcmp(var.value, "driving"))
         p1 = INPUTDEV_DRIVING;
      else if (!strcmp(var.value, "lightgun"))
         p1 = INPUTDEV_LIGHTGUN;
      else if (!strcmp(var.value, "paddle"))
         p1 = INPUTDEV_PADDLE;
      else if (!strcmp(var.value, "6d"))
         p1 = INPUTDEV_6D;
      /* "pad" and "auto" both mean pad. */
   }

   return p1;
}

/* Pro Controller preset readers (#514), same contract and same option
 * ("virtualjaguar_p1_device" / "_p2_device") as p1_device_from_option() /
 * p2_device_from_option() above -- deliberately re-reading rather than
 * threading an out-parameter through those two, so a caller that only
 * wants the InputDevType is unaffected.  "pad_pro" is the one value that
 * both (a) resolves to INPUTDEV_PAD in the sibling functions (it matches
 * none of their strcmps, so it falls through to the "pad"/"auto"
 * default) and (b) is true here. */
static bool p1_pro_controller_from_option(void)
{
   struct retro_variable var;

   var.key   = "virtualjaguar_p1_device";
   var.value = NULL;
   return (get_variable_pertitle(&var) && var.value
           && !strcmp(var.value, "pad_pro"));
}

static bool p2_pro_controller_from_option(void)
{
   struct retro_variable var;

   var.key   = "virtualjaguar_p2_device";
   var.value = NULL;
   return (get_variable_pertitle(&var) && var.value
           && !strcmp(var.value, "pad_pro"));
}

/* Per-axis tuning option readers (#439).
 *
 * Deliberately thin: the clamps that decide what is a legal dead zone,
 * offset or exponent live in AxisTuneSet(), one layer down, so a
 * hand-edited config is bounded in exactly one place no matter which
 * option it came through.  These only have to survive a missing or
 * non-numeric string. */
static int32_t read_tune_units(const char *key)
{
   struct retro_variable var;

   /* NO CLAMP HERE, ON PURPOSE.  AxisTuneSet() owns the bounds for both
    * the dead zone and the offset; duplicating them here would give the
    * feature two sets of limits to keep in step.  The exponent reader
    * below does clamp, but only because it MULTIPLIES before handing the
    * value on and an unbounded percent would overflow on the way. */
   var.key   = key;
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
      return (int32_t)atoi(var.value);

   return 0;
}

static int32_t read_tune_exponent(const char *key)
{
   struct retro_variable var;
   int pct = 100;

   var.key   = key;
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
      pct = atoi(var.value);

   /* Percent -> Q8 (256 == 1.0), the same conversion the sensitivity
    * ladders use, and clamped BEFORE the multiply for the same reason
    * they are.  800% is AxisTuneSet's own 2048 ceiling expressed as a
    * percent, so nothing reachable is lost. */
   if (pct < 1)
      pct = 100;
   if (pct > 800)
      pct = 800;

   return (int32_t)((pct * 256) / 100);
}

/* Free-form clock-scale value ("175" or "175%") -> percent, clamped to
 * 25..400.  An EXTRA accepted form: the listed values ("0.5x".."3x") are
 * matched by strcmp before this is ever consulted, and every string the old
 * ladder did not recognise ("1x", "3x" on the RISC option, garbage, "") has
 * a non-digit, so it is rejected here and still falls through to 100 -- the
 * stock behaviour is untouched.  Returns 0 when v is not 1-4 digits with an
 * optional trailing '%'. */
static int clock_scale_parse_percent(const char *v, uint32_t *out)
{
   uint32_t n = 0;
   unsigned digits = 0;

   if (!v)
      return 0;
   while (*v >= '0' && *v <= '9')
   {
      if (++digits > 4)
         return 0;
      n = n * 10u + (uint32_t)(*v - '0');
      v++;
   }
   if (digits == 0)
      return 0;
   if (*v == '%')
      v++;
   if (*v != '\0')
      return 0;
   if (n < 25u)
      n = 25u;
   if (n > 400u)
      n = 400u;
   *out = n;
   return 1;
}

/* Instruction trace (instr_trace.h, docs/instruction-trace.md): the
 * core options, or VJ_INSTR_TRACE=<path> for headless runs that cannot
 * set them (vjbench --instr-trace).  With the variable set:
 *   VJ_INSTR_TRACE_CPU     gpu | dsp | both (else the option, else both)
 *   VJ_INSTR_TRACE_FRAMES  START:COUNT, frames counted from the first
 *                          retro_run (else the next frame, COUNT from the
 *                          option, else 1)
 *   VJ_INSTR_TRACE_MAX     row cap (else ITRACE_DEFAULT_MAX_ROWS)
 *   VJ_INSTR_TRACE_PLAIN_ONLY  1: refuse a path that is not a plain file
 *                          instead of writing it in place (vjbench)
 * A nonempty VJ_INSTR_TRACE too long to use is refused: the option's
 * default path never stands in for it. */
static void instr_trace_log_line(const char *line)
{
   if (vj_log_cb)
      vj_log_cb(RETRO_LOG_INFO, "%s\n", line);
}

/* Set while the trace option is on but no output path can be formed, so
 * the warning is logged once, not on every options update. */
static int instr_trace_no_dir_warned = 0;
/* The same for a VJ_INSTR_TRACE too long to use. */
static int instr_trace_env_long_warned = 0;

static void check_instr_trace(void)
{
   struct retro_variable var;
   unsigned mask = 0;
   uint32_t start = 0, frames = 1, max_rows = 0;
   const char *env = getenv("VJ_INSTR_TRACE");
   const char *e;
   const char *dir = NULL;
   const char *use;
   char path[ITRACE_PATH_MAX];
   int no_dir = 0, env_long = 0, plain_only = 0;

   path[0] = '\0';
   var.key = "virtualjaguar_instr_trace";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      mask = instr_trace_parse_cpu(var.value);
   var.key = "virtualjaguar_instr_trace_frames";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      uint32_t s0, n0;
      if (instr_trace_parse_window(var.value, &s0, &n0))
         frames = n0;
   }
   use = path;
   if (env && env[0])
   {
      if (strlen(env) < sizeof(path))
         snprintf(path, sizeof(path), "%s", env);
      else
      {
         /* Refused (instr_trace_configure fails on it), never replaced
          * by the option's default path below. */
         use = env;
         env_long = 1;
         if (!instr_trace_env_long_warned && vj_log_cb)
            vj_log_cb(RETRO_LOG_ERROR, "[itrace] VJ_INSTR_TRACE is too "
                      "long (%lu bytes, at most %d): the instruction "
                      "trace is not recorded\n", (unsigned long)strlen(env),
                      ITRACE_PATH_MAX - 1);
      }
      e = getenv("VJ_INSTR_TRACE_PLAIN_ONLY");
      plain_only = e && !strcmp(e, "1");
      e = getenv("VJ_INSTR_TRACE_CPU");
      if (e && instr_trace_parse_cpu(e))
         mask = instr_trace_parse_cpu(e);
      else if (!mask)
         mask = ITRACE_MASK_GPU | ITRACE_MASK_DSP;
      e = getenv("VJ_INSTR_TRACE_FRAMES");
      if (e && !instr_trace_parse_window(e, &start, &frames))
         instr_trace_log_line("[itrace] VJ_INSTR_TRACE_FRAMES is not "
                              "START:COUNT; using the next frame");
      e = getenv("VJ_INSTR_TRACE_MAX");
      if (e && e[0])
         max_rows = (uint32_t)strtoul(e, NULL, 10);
   }
   else if (mask)
   {
      if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir)
            && dir && dir[0]))
      {
         dir = NULL;
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir)
               && dir && dir[0]))
            dir = NULL;
      }
      if (dir && strlen(dir) + 40 < sizeof(path))
         sprintf(path, "%s/virtualjaguar-instr-trace.csv", dir);
      else
      {
         /* Selected, but nowhere to write it: say so rather than leave
          * the option on with nothing recorded. */
         if (!instr_trace_no_dir_warned && vj_log_cb)
            vj_log_cb(RETRO_LOG_WARN, "%s\n", dir
                      ? "[itrace] the save directory path is too long: "
                        "the instruction trace is not recorded"
                      : "[itrace] the frontend gives no save or system "
                        "directory: the instruction trace is not recorded");
         no_dir = 1;
         mask = 0;
      }
   }
   instr_trace_no_dir_warned = no_dir;
   instr_trace_env_long_warned = env_long;
   instr_trace_set_plain_only(plain_only);
   instr_trace_configure(mask, use, start, frames, max_rows,
                         instr_trace_log_line);
}

/* Bus profiler -> frontend log (bus_profile.h). */
static void bus_profile_log_line(const char *line)
{
   if (vj_log_cb)
      vj_log_cb(RETRO_LOG_INFO, "%s\n", line);
}

/* Bus timeline (bus_timeline.h, docs/bus-timeline.md).  Option
 * virtualjaguar_bus_timeline: "file" records the next frame into the save
 * directory, "live" keeps the newest frame for a debugger window.  For
 * headless runs VJ_BUS_TIMELINE_FRAME=N records frame N (1 = the first
 * frame after the load or the option change) to VJ_BUS_TIMELINE_CSV and/or
 * VJ_BUS_TIMELINE_JSON, whatever the option says; VJ_BUS_TIMELINE_LINES=
 * FIRST:LAST limits either to a scanline range. */
static void bus_timeline_check_variables(void)
{
   struct retro_variable var;
   struct BusTlRequest req;
   const char *env_frame = getenv("VJ_BUS_TIMELINE_FRAME");
   const char *env_count = getenv("VJ_BUS_TIMELINE_COUNT");
   const char *env_lines = getenv("VJ_BUS_TIMELINE_LINES");
   const char *dir = NULL;
   char csv[1024], json[1024], *end;
   unsigned long v;
   static int no_dir_warned = 0;

   memset(&req, 0, sizeof(req));
   req.last_line = BUSTL_MAX_LINE;
   csv[0] = json[0] = '\0';
   if (env_frame && env_frame[0])
   {
      v = strtoul(env_frame, &end, 10);
      if (*end == '\0' && v >= 1ul && v <= 100000000ul)
      {
         req.on = 1;
         req.capture_frame = (uint32_t)v;
         req.restart_on_load = env_count && !strcmp(env_count, "since_load");
         req.csv_path = getenv("VJ_BUS_TIMELINE_CSV");
         req.json_path = getenv("VJ_BUS_TIMELINE_JSON");
      }
   }
   if (!req.on)
   {
      var.key = "virtualjaguar_bus_timeline";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (strcmp(var.value, "live") == 0)
            req.on = 1;
         else if (strcmp(var.value, "file") == 0)
         {
            if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir)
                  && dir && dir[0]))
               dir = NULL;
            if (dir && strlen(dir) + 40 < sizeof(csv))
            {
               sprintf(csv, "%s/virtualjaguar-bus-timeline.csv", dir);
               sprintf(json, "%s/virtualjaguar-bus-timeline.json", dir);
               req.on = 1;
               req.capture_frame = 1;
               req.csv_path = csv;
               req.json_path = json;
               no_dir_warned = 0;
            }
            else if (!no_dir_warned)
            {
               bus_profile_log_line("[bus timeline] the frontend gave no "
                                    "usable save directory: nothing is "
                                    "recorded");
               no_dir_warned = 1;
            }
         }
      }
   }
   if (req.on && env_lines && env_lines[0])
   {
      unsigned long a = strtoul(env_lines, &end, 10), b;
      if (*end == ':')
      {
         b = strtoul(end + 1, &end, 10);
         if (*end == '\0' && a <= b)
         {
            req.first_line = (uint32_t)(a > BUSTL_MAX_LINE ? BUSTL_MAX_LINE : a);
            req.last_line = (uint32_t)(b > BUSTL_MAX_LINE ? BUSTL_MAX_LINE : b);
         }
      }
   }
   bus_timeline_configure(&req, bus_profile_log_line);
}

/* Hot-spot profiler (hotspot.h): a whole number from the environment, or 0
 * when the variable is unset or not a whole number. */
static uint32_t hotspot_env_u32(const char *name)
{
   const char *v = getenv(name);
   char *end = NULL;
   unsigned long n;

   if (!v || !v[0])
      return 0;
   n = strtoul(v, &end, 10);
   if (!end || *end != '\0' || n > 100000000UL)
      return 0;
   return (uint32_t)n;
}

/* Performance adviser request, as check_variables() last read it. */
static int perfAdvisorWanted = 0;
static int perfAdvisorJustStarted = 0;  /* this option read started it */
static uint32_t perfAdvisorEvery = 300;
static uint32_t perfAdvisorSkip = 0;
static char perfAdvisorPath[1024];

/* Performance adviser -> frontend log (perf_advisor.h). */
static void perf_advisor_log_line(const char *line)
{
   if (vj_log_cb)
      vj_log_cb(RETRO_LOG_INFO, "%s\n", line);
}

/* The adviser's per-field inputs: cumulative counters, read only. */
static void perf_advisor_gather(struct PerfAdvFrame *f)
{
   const struct BusProfFrame *bp = bus_profile_last();
   memset(f, 0, sizeof(*f));
   f->sysclk_hz = vjs.hardwareTypeNTSC ? (double)RISC_CLOCK_RATE_NTSC
                                       : (double)RISC_CLOCK_RATE_PAL;
   f->risc_scale_pct = riscClockScalePct;
   f->field_hz = JaguarGetFieldRateHz();
   f->bus_valid = busProfileActive && bp != NULL;
   if (f->bus_valid)
      f->bus = *bp;
   f->dram_timing = busArbiter.enabled ? 1 : 0;
   f->dram_measured = busArbiter.measured ? 1 : 0;
   f->m68k_insns = m68kInsnCount;
   f->gpu_pipe_timing = vjs.gpuPipelineTiming ? 1 : 0;
   GPUGetPipeCounters(&f->gpu);
   DSPGetPipeCounters(&f->dsp);
   f->op_lines = opAdvLines;
   f->op_objects = opAdvObjects;
}

/* The adviser's picture-changed signal: a hash of the picture in
 * videoBuffer, compared with the last one hashed.  Computed only while
 * the adviser runs, one pass over the presented pixels per field; a read
 * of the host output buffer, nothing emulated depends on it. */
static uint32_t perfAdvPicHash = 0;
static unsigned perfAdvPicW = 0, perfAdvPicH = 0;
static int perfAdvHavePic = 0;

static uint32_t perf_advisor_picture_hash(void)
{
   uint32_t h = 2166136261u;   /* FNV-1a, 32-bit */
   uint32_t n = (uint32_t)game_width * (uint32_t)game_height;
   uint32_t i;
   for (i = 0; i < n; i++)
   {
      uint32_t v = videoBuffer[i] & 0x00FFFFFFu;
      h = (h ^ (v & 0xFFu)) * 16777619u;
      h = (h ^ ((v >> 8) & 0xFFu)) * 16777619u;
      h = (h ^ (v >> 16)) * 16777619u;
   }
   return h;
}

/* Hash this field's picture into `f` (picture_valid / picture_changed)
 * when `valid`; with f == NULL only remember it (the baseline).
 * `repeated`: frameskip did not render it and the frontend shows the last
 * picture again (video_cb(NULL)), so the field is on screen with no new
 * picture.  A field the frontend discards (run-ahead, fast-forward) is
 * neither: it is not on screen at all. */
static void perf_advisor_picture(struct PerfAdvFrame *f, int valid,
                                 int repeated)
{
   uint32_t h;
   int changed;

   if (f)
      f->picture_valid = f->picture_changed = f->picture_repeated = 0;
   if (!valid)
   {
      if (f && repeated && perfAdvHavePic)
         f->picture_repeated = 1;
      return;
   }
   if (!videoBuffer || game_width <= 0 || game_height <= 0)
      return;
   h = perf_advisor_picture_hash();
   changed = !perfAdvHavePic || h != perfAdvPicHash
          || perfAdvPicW != (unsigned)game_width
          || perfAdvPicH != (unsigned)game_height;
   perfAdvPicHash = h;
   perfAdvPicW = (unsigned)game_width;
   perfAdvPicH = (unsigned)game_height;
   perfAdvHavePic = 1;
   if (f)
   {
      f->picture_valid = 1;
      f->picture_changed = changed;
   }
}

/* A whole decimal number from the environment, or `dflt`. */
static uint32_t env_count(const char *name, uint32_t dflt)
{
   const char *v = getenv(name);
   unsigned long n = 0;
   if (!v || !v[0])
      return dflt;
   for (; *v; v++)
   {
      if (*v < '0' || *v > '9' || n > 100000000ul)
         return dflt;
      n = n * 10ul + (unsigned long)(*v - '0');
   }
   return (uint32_t)n;
}

static void check_variables(void)
{
   unsigned i;
   struct retro_variable var;
   struct retro_variable gate_var;

   gate_var.key = "virtualjaguar_pertitle_defaults";
   gate_var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &gate_var) && gate_var.value)
      pertitle_enabled = (strcmp(gate_var.value, "disabled") != 0);
   else
      pertitle_enabled = true;

   /* Enhancement profile (P9): raw read, before any get_variable_pertitle()
    * call below consults it. */
   enhancement_profile_read();

   var.key = "virtualjaguar_usefastblitter";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "enabled") == 0)
         vjs.useFastBlitter = true;
      else
         vjs.useFastBlitter = false;
   }
   /* Recorded blit-memo post-states belong to one engine; flush the
    * memo whenever the engine identity flips. */
   BlitMemoNotifyEngine(vjs.useFastBlitter ? 1 : 0);

   /* Texture replacement (#369 deliverable 2): raw read (never a
    * per-title default).  Enabling triggers the one-off pack load once
    * the system dir + content CRC are known (retro_load_game). */
   var.key = "virtualjaguar_texture_replace";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      TexReplaceSetEnabled(strcmp(var.value, "enabled") == 0);
   else
      TexReplaceSetEnabled(0);

   var.key = "virtualjaguar_true_color";
   var.value = NULL;
   {
      bool tc_on = false;
      if (get_variable_pertitle(&var) && var.value)
         tc_on = strcmp(var.value, "enabled") == 0;
      /* An active texture-replacement pack presents through the shadow
       * framebuffer, so it forces the SURFACE on even with True Color
       * disabled -- but the Gouraud precision stores (the True Color
       * feature proper) follow the option alone, so a replacement-only
       * activation leaves every non-replaced pixel bit-identical
       * (docs/texture-dump.md, "Replacement pipeline"). */
      ShadowFBSetEnabled((tc_on || texReplaceEnabled) ? 1 : 0);
      ShadowFBSetPrecision(tc_on ? 1 : 0);
   }

   /* Internal resolution is applied ONCE at content load (retro_load_game)
    * because the libretro geometry maximum cannot grow mid-session.  Here
    * we only detect a mid-game change and tell the user it needs a
    * restart (design section 7.1). */
   var.key = "virtualjaguar_internal_resolution";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      int hires_want = (strcmp(var.value, "2x") == 0) ? 2 : 1;
      if (hires_want == shadowHiresN)
         hires_restart_notice_logged = 0;
      else if (content_loaded && !hires_restart_notice_logged)
      {
         LOG_INF("[HIRES] internal resolution change to %s takes effect on restart\n",
                 var.value);
         hires_restart_notice_logged = 1;
      }
   }

   /* Widescreen aspect override (#530): global presentation option, no
    * titledb pairs[] yet (Phase 1 -- see docs/enhancement-hooks.md for
    * why this stays a plain option rather than a per-title default).
    * Raw read, like texture_dump/texture_replace above: a stretch
    * preference is a viewer choice, never a per-title substitution.
    * Framebuffer contents are unaffected either way; only the geometry
    * metadata handed to the frontend changes, so this can flip live --
    * flag it and let retro_run() fire the actual SET_GEOMETRY once,
    * rather than doing it here (retro_get_system_av_info() is defined
    * later in this file; retro_run() already runs after it). */
   var.key = "virtualjaguar_widescreen";
   var.value = NULL;
   {
      bool ws_want = (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var)
                      && var.value
                      && strcmp(var.value, "enabled") == 0);
      if (ws_want != widescreen_enabled)
      {
         widescreen_enabled = ws_want;
         widescreen_geometry_pending = true;
      }
   }

   /* Auto frameskip (#684): raw read, like widescreen above -- a
    * device-speed workaround is a viewer choice, never a per-title
    * substitution.  Presentation-only; see the state block's comment near
    * the top of this file.  init_frameskip() (which registers or
    * unregisters the frontend buffer-status callback and re-arms the
    * minimum-audio-latency request) only runs when the effective setting
    * actually changed, so an unrelated option flip cannot thrash the
    * frontend's audio driver. */
   {
      unsigned fs_prev_type      = frameskip_type;
      unsigned fs_prev_threshold = frameskip_threshold;

      var.key = "virtualjaguar_frameskip";
      var.value = NULL;
      frameskip_type      = 0;
      frameskip_threshold = 0;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (strcmp(var.value, "auto") == 0)
            frameskip_type = 1;
         else if (strncmp(var.value, "auto_threshold_", 15) == 0)
         {
            frameskip_type      = 2;
            frameskip_threshold = (unsigned)atoi(var.value + 15);
         }
      }

      var.key = "virtualjaguar_frameskip_max";
      var.value = NULL;
      frameskip_max = 3;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         int fs_max = atoi(var.value);
         if (fs_max >= 1 && fs_max <= 4)
            frameskip_max = (unsigned)fs_max;
      }

      if (frameskip_type != fs_prev_type
          || frameskip_threshold != fs_prev_threshold
          || !frameskip_init_done
          /* Enhancement profile (P9): the 'auto' watch rides this
           * registration, so re-run when its answer changed (e.g. the
           * profile option flipped mid-session). */
          || enhancement_watch_wanted() != enhancement_watch_registered)
      {
         frameskip_init_done = 1;
         init_frameskip();
      }
   }

   /* Enhancement hooks (issue #370) are applied ONCE at content load, so
    * this is compare-and-log only: never re-latch the gate here, or a
    * mid-session toggle would disagree with the bytes actually in ROM.
    * Read raw, like the load-time latch, so a DB row cannot flip its own
    * gate.  Same "takes effect on restart" contract the internal-resolution
    * option already has. */
   {
      struct retro_variable hook_var;
      int hook_want;
      hook_var.key = "virtualjaguar_enhancement_hooks";
      hook_var.value = NULL;
      hook_want = (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &hook_var)
                   && hook_var.value
                   && strcmp(hook_var.value, "enabled") == 0) ? 1 : 0;
      if (hook_want == TitleHookGetEnabled())
         hook_restart_notice_logged = 0;
      else if (content_loaded && !hook_restart_notice_logged)
      {
         LOG_INF("[hooks] enhancement hooks %s takes effect on restart\n",
                 hook_want ? "enabled" : "disabled");
         hook_restart_notice_logged = 1;
      }
   }

   /* Blit memoization (issue #411): off by default, tagged per title in
    * the DB.  BlitMemoSetMode() refuses CD content -- but on the
    * retro_load_game path this call happens BEFORE ResolveBootConfig,
    * so the requested mode is remembered and re-applied there, once
    * cartridge-vs-CD is actually known. */
   var.key = "virtualjaguar_blit_memo";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "enabled") == 0)
         blit_memo_requested = BLIT_MEMO_ON;
      else if (strcmp(var.value, "verify") == 0)
         blit_memo_requested = BLIT_MEMO_VERIFY;
      else
         blit_memo_requested = BLIT_MEMO_OFF;
      /* On the load path bootConfig does not exist yet, so applying the
       * mode here would log a mode that the CD check then overrides.
       * retro_load_game applies it after ResolveBootConfig instead. */
      if (content_loaded)
         BlitMemoSetMode(blit_memo_requested);
   }

   /* Texture dump (issue #369): runtime-toggleable, capture is passive
    * so no restart is needed.  Read raw (not through
    * get_variable_pertitle()): dumping is a dev-facing choice, never a
    * per-title default. */
   var.key = "virtualjaguar_texture_dump";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      TexDumpSetEnabled(strcmp(var.value, "enabled") == 0);
   else
      TexDumpSetEnabled(0);

   var.key = "virtualjaguar_texdump_16bpp";
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "rgb") == 0)
         TexDumpSet16bppMode(TEXDUMP_16BPP_RGB);
      else if (strcmp(var.value, "both") == 0)
         TexDumpSet16bppMode(TEXDUMP_16BPP_BOTH);
      else
         TexDumpSet16bppMode(TEXDUMP_16BPP_CRY);
   }

   var.key = "virtualjaguar_crash_detect";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "verbose") == 0)
         CrashDetectSetMode(CRASH_DETECT_VERBOSE);
      else if (strcmp(var.value, "disabled") == 0)
         CrashDetectSetMode(CRASH_DETECT_OFF);
      else
         CrashDetectSetMode(CRASH_DETECT_ON);
   }
   else
   {
      CrashDetectSetMode(CRASH_DETECT_ON);
   }

   var.key = "virtualjaguar_cd_trace";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
      CDTraceSetEnabled(strcmp(var.value, "enabled") == 0);
   else
      CDTraceSetEnabled(0);

   /* Blitter bus time: a blit kicked by the 68K charges the 68K the
    * blit's whole bus duration through the pending-stall channel (the
    * blitter is the top-priority bus master and the cacheless 68K is
    * frozen while it runs).  Fixes render-bound loops pacing faster
    * than hardware — Doom's menu auto-repeat landing inside a normal
    * button tap (#399/#401).  See BlitDurationSysclks() in
    * src/tom/blitter_mmio.c for the model and its deliberate floor. */
   var.key = "virtualjaguar_blitter_timing";
   var.value = NULL;
   vjs.blitterTiming = false;
   vjs.blitterTimingGpu = false;
   if (get_variable_pertitle(&var) && var.value)
   {
      /* "enabled" prices every blit for both masters; "m68k" charges
       * only the 68000 (#736: the GPU-side wait is what makes White Men
       * Can't Jump's frame build overrun the field). */
      vjs.blitterTimingGpu = (strcmp(var.value, "enabled") == 0);
      vjs.blitterTiming = vjs.blitterTimingGpu
                       || (strcmp(var.value, "m68k") == 0);
   }

   /* GPU + DSP pipeline/gateway timing (issue #401/#313).  Transient
    * model state must not survive a toggle: a stale gateway timestamp
    * from an earlier enabled period would charge phantom stalls on
    * re-enable. */
   var.key = "virtualjaguar_gpu_pipeline_timing";
   var.value = NULL;
   {
      bool pipeWas = vjs.gpuPipelineTiming;
      vjs.gpuPipelineTiming = false;
      if (get_variable_pertitle(&var) && var.value)
         vjs.gpuPipelineTiming = (strcmp(var.value, "enabled") == 0);
      if (pipeWas != vjs.gpuPipelineTiming)
      {
         GPUPipeTimingReset();
         DSPPipeTimingReset();
      }
   }

   /* GPU/DSP idle-loop fast-forward (issue #569 + GPU port).  Bit-exact by
    * construction -- see the safety theorem in src/jerry/dsp.c -- and
    * the corpus A/B (Iron Soldier, AvP, Doom, Wolfenstein 3D, Tempest
    * 2000, jagniccc, yarc, plus the CD titles Primal Rage and Battle
    * Morph) is byte-identical on framebuffer, audio and periodic
    * savestate digest with it off vs on.  It still ships OFF for one
    * release cycle: the failure mode if an untested title does slip
    * through is a silent audio/video divergence nobody can attribute,
    * against a speed win a user can opt into with one toggle -- an
    * asymmetry a nine-title corpus does not settle for a ~200-title
    * library.  DSPExec/GPUExec re-check the interacting options (dram timing,
    * pipeline timing, clock scale, blit memo) itself, so the order the
    * option loop reads them in does not matter. */
   var.key = "virtualjaguar_risc_idle_skip";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
      vjs.riscIdleSkip = (strcmp(var.value, "enabled") == 0);
   else
      vjs.riscIdleSkip = false;

   var.key = "virtualjaguar_jgd_sd_timing";
   var.value = NULL;
   jgdSdTiming = 0;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      jgdSdTiming = (strcmp(var.value, "enabled") == 0);

   var.key = "virtualjaguar_hw_hazards";
   var.value = NULL;
   hwHazards = HAZARDS_OFF;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "warn") == 0)
         hwHazards = HAZARDS_WARN;
      else if (strcmp(var.value, "strict") == 0)
         hwHazards = HAZARDS_STRICT;
   }

   check_instr_trace();

   /* DRAM timing: enabled/disabled only, covering BOTH halves of the
    * symmetric self-cost model (GPU stalls in gpu.c, 68K wait-states
    * in jaguar.c).  The calibration scale is deliberately NOT a core
    * option (manual knobs proved untunable on device) — VJ_DRAM_SCALE
    * overrides it for headless calibration experiments only. */
   var.key = "virtualjaguar_dram_timing";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
      busArbiter.enabled = (strcmp(var.value, "enabled") == 0
                            || strcmp(var.value, "measured") == 0);
   else
      busArbiter.enabled = 0;
   bus_arbiter_set_measured(busArbiter.enabled && var.value
                            && strcmp(var.value, "measured") == 0);
   m68kChargeJumps = busArbiter.measured;
   bus_timeline_check_variables();   /* bus timeline (developers) */

   /* Bus profiler (developers): a readout of what the arbiter above
    * charges, so it is read after it.  VJ_BUS_PROFILE=<path> switches the
    * JSON output on from the environment and names the file, for headless
    * runs that cannot set core options. */
   /* Performance adviser (developers): read before the bus profiler,
    * which it runs on.  VJ_ADVISOR=<path> switches its JSON output on
    * from the environment, VJ_ADVISOR_EVERY / VJ_ADVISOR_SKIP set the
    * report interval and the warm-up fields (headless runs, vjbench). */
   {
      int pa_mask = 0;
      uint32_t pa_every = 300;
      const char *pa_env = getenv("VJ_ADVISOR");
      const char *pa_dir = NULL;
      char pa_path[1024];

      pa_path[0] = '\0';
      var.key = "virtualjaguar_advisor";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (strcmp(var.value, "log") == 0)
            pa_mask = PERFADV_OUT_LOG;
         else if (strcmp(var.value, "json") == 0)
            pa_mask = PERFADV_OUT_JSON;
         else if (strcmp(var.value, "both") == 0)
            pa_mask = PERFADV_OUT_LOG | PERFADV_OUT_JSON;
      }
      var.key = "virtualjaguar_advisor_interval";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         unsigned long v = strtoul(var.value, NULL, 10);
         if (v >= 1 && v <= 100000)
            pa_every = (uint32_t)v;
      }
      pa_every = env_count("VJ_ADVISOR_EVERY", pa_every);
      if (pa_env && pa_env[0] && strlen(pa_env) < sizeof(pa_path))
      {
         pa_mask |= PERFADV_OUT_JSON;
         snprintf(pa_path, sizeof(pa_path), "%s", pa_env);
      }
      else if (pa_mask & PERFADV_OUT_JSON)
      {
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &pa_dir)
               && pa_dir && pa_dir[0]))
         {
            pa_dir = NULL;
            if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &pa_dir)
                  && pa_dir && pa_dir[0]))
               pa_dir = NULL;
         }
         if (pa_dir && strlen(pa_dir) + 40 < sizeof(pa_path))
            sprintf(pa_path, "%s/virtualjaguar-advisor.jsonl", pa_dir);
         else
         {
            pa_mask &= ~PERFADV_OUT_JSON;
            perf_advisor_log_line("[adviser] no usable save or system "
                                  "directory, so the JSON file is not "
                                  "written");
         }
      }
      perfAdvisorWanted = pa_mask;
      perfAdvisorEvery = pa_every;
      perfAdvisorSkip = env_count("VJ_ADVISOR_SKIP", 0);
      snprintf(perfAdvisorPath, sizeof(perfAdvisorPath), "%s", pa_path);
   }
   /* Configure it now, before the bus profiler: only an adviser that
    * actually came on (its file opened, or it logs) keeps the profiler
    * running for it.  A request that changed nothing keeps its run. */
   {
      int pa_was_active = perfAdvisorActive;
      perf_advisor_configure(perfAdvisorWanted, perfAdvisorPath,
                             perfAdvisorEvery, perfAdvisorSkip,
                             perf_advisor_log_line);
      perfAdvisorJustStarted = perfAdvisorActive && !pa_was_active;
   }

   var.key = "virtualjaguar_bus_profile";
   var.value = NULL;
   {
      int bp_mask = 0;
      const char *bp_env = getenv("VJ_BUS_PROFILE");
      const char *bp_dir = NULL;
      char bp_path[1024];
      static int bp_no_dir_warned = 0;

      bp_path[0] = '\0';
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (strcmp(var.value, "log") == 0)
            bp_mask = BUSPROF_OUT_LOG;
         else if (strcmp(var.value, "json") == 0)
            bp_mask = BUSPROF_OUT_JSON;
         else if (strcmp(var.value, "both") == 0)
            bp_mask = BUSPROF_OUT_LOG | BUSPROF_OUT_JSON;
      }
      if (bp_env && bp_env[0] && strlen(bp_env) < sizeof(bp_path))
      {
         bp_mask |= BUSPROF_OUT_JSON;
         memcpy(bp_path, bp_env, strlen(bp_env) + 1);   /* length checked above */
      }
      else if (bp_mask & BUSPROF_OUT_JSON)
      {
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &bp_dir)
               && bp_dir && bp_dir[0]))
         {
            bp_dir = NULL;
            if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &bp_dir)
                  && bp_dir && bp_dir[0]))
               bp_dir = NULL;
         }
         if (bp_dir && strlen(bp_dir) + 40 < sizeof(bp_path))
         {
            sprintf(bp_path, "%s/virtualjaguar-bus-profile.jsonl", bp_dir);
            bp_no_dir_warned = 0;
         }
         else
         {
            bp_mask &= ~BUSPROF_OUT_JSON;
            if (!bp_no_dir_warned)
               bus_profile_log_line("[bus] Bus Profiler: the frontend gave "
                                    "no usable save or system directory, so "
                                    "the JSON file is not written");
            bp_no_dir_warned = 1;
         }
      }
      if (bp_mask && !busProfileActive && !busArbiter.enabled)
         bus_profile_log_line("[bus] Bus Profiler is on but DRAM Timing is "
                              "off: only GPU/DSP Pipeline Timing and Blitter "
                              "Bus Timing charges, if on, will show");
      /* The adviser reads the profiler's frames: keep it running, quietly,
       * whatever its own option says. */
      if (perfAdvisorActive)
      {
         if (perfAdvisorJustStarted && !busArbiter.enabled)
            perf_advisor_log_line("[adviser] Performance Adviser is on but "
                                  "DRAM Timing is off: bus shares read "
                                  "zero. Set DRAM Timing to Measured for "
                                  "the full report");
         bp_mask |= BUSPROF_OUT_QUIET;
      }
      bus_profile_configure(bp_mask, bp_path, bus_profile_log_line);
   }

   /* Hot-spot profiler (developers, issue #1314): which PCs the 68K, GPU
    * and DSP spend their instructions on.  Read after the idle-skip option
    * above on purpose: while it runs, the RISC idle-loop fast-forward is
    * switched off, because the fast-forward skips loop iterations without
    * running them and they would be missing from the counts.  That
    * feature is bit-exact, so emulation output does not change.
    * VJ_HOTSPOT_PROFILE=<path> turns the JSON output on from the
    * environment (headless runs, vjbench); VJ_HOTSPOT_FRAMES,
    * VJ_HOTSPOT_SKIP and VJ_HOTSPOT_TOP set the window length, the frames
    * to leave out first, and the PCs listed per processor. */
   var.key = "virtualjaguar_hotspot_profile";
   var.value = NULL;
   {
      struct HotspotConfig hc;
      const char *hs_env = getenv("VJ_HOTSPOT_PROFILE");
      const char *hs_dir = NULL;
      char hs_path[1024];
      static int hs_no_dir_warned = 0;
      static int hs_idle_warned = 0;

      memset(&hc, 0, sizeof(hc));
      hs_path[0] = '\0';
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (strcmp(var.value, "log") == 0)
            hc.out_mask = HOTSPOT_OUT_LOG;
         else if (strcmp(var.value, "json") == 0)
            hc.out_mask = HOTSPOT_OUT_JSON;
         else if (strcmp(var.value, "both") == 0)
            hc.out_mask = HOTSPOT_OUT_LOG | HOTSPOT_OUT_JSON;
      }
      if (hs_env && hs_env[0] && strlen(hs_env) < sizeof(hs_path))
      {
         hc.out_mask |= HOTSPOT_OUT_JSON;
         snprintf(hs_path, sizeof(hs_path), "%s", hs_env);
      }
      else if (hc.out_mask & HOTSPOT_OUT_JSON)
      {
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &hs_dir)
               && hs_dir && hs_dir[0]))
         {
            hs_dir = NULL;
            if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &hs_dir)
                  && hs_dir && hs_dir[0]))
               hs_dir = NULL;
         }
         if (hs_dir && strlen(hs_dir) + 40 < sizeof(hs_path))
         {
            sprintf(hs_path, "%s/virtualjaguar-hotspots.json", hs_dir);
            hs_no_dir_warned = 0;
         }
         else
         {
            hc.out_mask &= ~HOTSPOT_OUT_JSON;
            if (!hs_no_dir_warned)
               bus_profile_log_line("[hotspot] Hot-Spot Profiler: the "
                                    "frontend gave no usable save or system "
                                    "directory, so the JSON file is not "
                                    "written");
            hs_no_dir_warned = 1;
         }
      }
      hc.json_path = hs_path;
      hc.frames    = hotspot_env_u32("VJ_HOTSPOT_FRAMES");
      hc.skip      = hotspot_env_u32("VJ_HOTSPOT_SKIP");
      hc.top_n     = hotspot_env_u32("VJ_HOTSPOT_TOP");
      hotspot_configure(&hc, bus_profile_log_line);
      if (hotspotEnabled)
      {
         if (vjs.riscIdleSkip && !hs_idle_warned)
            bus_profile_log_line("[hotspot] Hot-Spot Profiler is on: RISC "
                                 "Idle-Loop Fast-Forward is off while it "
                                 "runs, so wait loops are counted in full");
         hs_idle_warned = 1;
         vjs.riscIdleSkip = false;
      }
      else
         hs_idle_warned = 0;
   }

   /* Bus trace (developers): N accesses, one line each, to
    * virtualjaguar-bus-trace.txt in the save directory, from a start frame
    * or a GPU+DSP DRAM coincidence.  VJ_BUS_TRACE=<path> turns it on from
    * the environment, with VJ_BUS_TRACE_SPEC (bus_trace.h syntax) or the
    * options' spec.  Observation only (docs/bus-profiler.md). */
   {
      static const struct { const char *value; const char *spec; } bt_starts[] =
      {
         { "frame_1",    "@1" },
         { "frame_60",   "@60" },
         { "frame_300",  "@300" },
         { "frame_600",  "@600" },
         { "frame_1800", "@1800" },
         { "gpudsp",     "@gpudsp" },
         { NULL, NULL }
      };
      const char *bt_env = getenv("VJ_BUS_TRACE");
      const char *bt_env_spec = getenv("VJ_BUS_TRACE_SPEC");
      const char *bt_dir = NULL;
      const char *bt_start = "@1";
      char bt_spec[96];
      char bt_path[1024];
      unsigned long bt_count = 0;
      static int bt_no_dir_warned = 0;

      bt_spec[0] = '\0';
      bt_path[0] = '\0';
      var.key = "virtualjaguar_bus_trace";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value
          && strcmp(var.value, "disabled") != 0)
         bt_count = strtoul(var.value, NULL, 10);
      var.key = "virtualjaguar_bus_trace_start";
      var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         for (i = 0; bt_starts[i].value; i++)
            if (strcmp(var.value, bt_starts[i].value) == 0)
               bt_start = bt_starts[i].spec;
      }
      if (bt_env && bt_env[0] && strlen(bt_env) < sizeof(bt_path))
      {
         snprintf(bt_path, sizeof(bt_path), "%s", bt_env);
         if (bt_env_spec && bt_env_spec[0]
             && strlen(bt_env_spec) < sizeof(bt_spec))
            snprintf(bt_spec, sizeof(bt_spec), "%s", bt_env_spec);
         else
            sprintf(bt_spec, "%lu%s", bt_count ? bt_count : 10000ul,
                    bt_start);
      }
      else if (bt_count)
      {
         sprintf(bt_spec, "%lu%s", bt_count, bt_start);
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &bt_dir)
               && bt_dir && bt_dir[0]))
         {
            bt_dir = NULL;
            if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &bt_dir)
                  && bt_dir && bt_dir[0]))
               bt_dir = NULL;
         }
         if (bt_dir && strlen(bt_dir) + 40 < sizeof(bt_path))
         {
            sprintf(bt_path, "%s/virtualjaguar-bus-trace.txt", bt_dir);
            bt_no_dir_warned = 0;
         }
         else
         {
            bt_spec[0] = '\0';
            if (!bt_no_dir_warned)
               bus_profile_log_line("[bus] Bus Trace: the frontend gave no "
                                    "usable save or system directory, so "
                                    "no trace is written");
            bt_no_dir_warned = 1;
         }
      }
      bus_trace_set_clock(JaguarBusTraceTick);
      bus_trace_configure(bt_spec, bt_path, bus_profile_log_line);
   }
   /* No charging happens while disabled, so a carry left over from a
    * runtime toggle (or an older savestate) must not leak into the
    * first charged access when the option is re-enabled.  The
    * pending-stall channel is shared with the blitter bus-time model,
    * so it is only cleared when BOTH chargers are off — otherwise this
    * (default) branch would wipe live blitter charges at every option
    * read. */
   if (!busArbiter.enabled)
   {
      busArbiter.m68k_sysclk_carry = 0;
      busArbiter.refresh_clk_carry = 0;
      busArbiter.op_clk_accum = 0;
      if (!vjs.blitterTiming)
         busArbiter.m68k_pending_stall = 0;
   }
   {
      const char *scale_env = getenv("VJ_DRAM_SCALE");
      int dram_scale = (scale_env && scale_env[0]) ? atoi(scale_env) : 1;
      if (dram_scale < 1)
         dram_scale = 1;
      if (dram_scale > 16)
         dram_scale = 16;
      busArbiter.contention_scale = (uint8_t)dram_scale;
   }

   /* Clock-scale enhancement levers (issue #314).  Config, not state:
    * never serialized.  Stored in percent so 1x is an exact integer
    * identity (see jaguar.h).  Defaults to 100 whenever the option is
    * absent so nothing in the test suite ever runs at non-1x. */
   var.key = "virtualjaguar_m68k_clock_scale";
   var.value = NULL;
   m68kClockScalePct = 100;
   if (get_variable_pertitle(&var) && var.value)
   {
      uint32_t typed_pct;

      if (strcmp(var.value, "0.5x") == 0)
         m68kClockScalePct = 50;
      else if (strcmp(var.value, "1.5x") == 0)
         m68kClockScalePct = 150;
      else if (strcmp(var.value, "2x") == 0)
         m68kClockScalePct = 200;
      else if (strcmp(var.value, "3x") == 0)
         m68kClockScalePct = 300;
      else if (clock_scale_parse_percent(var.value, &typed_pct))
         m68kClockScalePct = typed_pct;   /* free-form "175" / "175%" */
   }
   /* Drop any carried sub-cycle remainder when the scale (possibly)
    * changed, so a new scale starts from a clean accumulator. */
   M68KClockScaleReset();

   var.key = "virtualjaguar_risc_clock_scale";
   var.value = NULL;
   riscClockScalePct = 100;
   if (get_variable_pertitle(&var) && var.value)
   {
      uint32_t typed_pct;

      if (strcmp(var.value, "0.5x") == 0)
         riscClockScalePct = 50;
      else if (strcmp(var.value, "1.5x") == 0)
         riscClockScalePct = 150;
      else if (strcmp(var.value, "2x") == 0)
         riscClockScalePct = 200;
      else if (clock_scale_parse_percent(var.value, &typed_pct))
         riscClockScalePct = typed_pct;   /* free-form "175" / "175%" */
   }
   /* Drop the GPU's sub-cycle bus-stall remainder when the RISC scale
    * (possibly) changed — mirrors M68KClockScaleReset() above. */
   GPUClockScaleReset();
   DSPClockScaleReset();

   if (m68kClockScalePct != 100 || riscClockScalePct != 100)
      LOG_INF("[CLOCK] Non-stock clock scales active: M68K %u%%, RISC %u%% (enhancement mode; timing-sensitive bug reports are only valid at 1x)\n",
              (unsigned)m68kClockScalePct, (unsigned)riscClockScalePct);

   /* Compounding-settings check (#595).  Must come AFTER the clock scales
    * and the timing models above: at the idle-skip read site those globals
    * still hold the previous call's values.  Skipped on the load path,
    * where blitMemoMode is not resolved yet (BlitMemoSetMode() cannot tell
    * cartridge from CD content until ResolveBootConfig has run) --
    * retro_load_game() makes the call itself once it can. */
   if (content_loaded)
      perf_warn_idle_skip_suppressed();

   var.key = "virtualjaguar_uart_device";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value
       && strcmp(var.value, "voicemodem") == 0)
      JLinkSetDevice(JLINK_DEVICE_VOICEMODEM);
   else
      JLinkSetDevice(JLINK_DEVICE_JAGLINK);

   var.key = "virtualjaguar_netlink";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
      netlink_apply(netlink_resolve_mode(var.value), var.value);
   else
      netlink_apply(JLINK_MODE_DISABLED, NULL);

   /* Voice chat (#485): host-side, out-of-band. Default off. */
   {
      int want = 0;
      int gate = VC_GATE_OPEN_MIC;
      unsigned vol = 50;
      unsigned vad = 400;
      int mon = 0;
      unsigned ptt = RETROK_v;

      var.key = "virtualjaguar_voice_chat";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value
          && strcmp(var.value, "enabled") == 0)
         want = 1;

      var.key = "virtualjaguar_voice_chat_gate";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value
          && strcmp(var.value, "push_to_talk") == 0)
         gate = VC_GATE_PTT;

      var.key = "virtualjaguar_voice_chat_ptt_key";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value)
         ptt = voicechat_ptt_key_from_str(var.value);

      var.key = "virtualjaguar_voice_chat_volume";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value)
         vol = (unsigned)atoi(var.value);

      var.key = "virtualjaguar_voice_chat_vad";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value)
         vad = (unsigned)atoi(var.value);

      var.key = "virtualjaguar_voice_chat_monitor";
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value
          && strcmp(var.value, "enabled") == 0)
         mon = 1;

      vj_voice_want = want;
      vj_voice_monitor = mon;
      VoiceChatSetEnabled(want);
      VoiceChatSetGate(gate);
      VoiceChatSetPTTKey(ptt);
      VoiceChatSetVolume(vol);
      VoiceChatSetVadThreshold(vad);
      VoiceChatSetMonitor(mon);
      VoiceChatSetMicRead(voicechat_mic_read);
      JLinkNPSetVoiceWant(want);

      if (want)
         voicechat_ensure_mic();
      else
         voicechat_close_mic();
   }

   /* Boot ROM and video standard are latched at content load (#858).
    * retro_load_game() resolves vjs.useJaguarBIOS after this read (GPU-only
    * cart autodetect, CD boot mode -> bootConfig.showBootROM), and the DSP
    * reads it at runtime; PAL feeds the clock macros, but AV timing is only
    * negotiated at load.  Re-applying either on a later option change (any
    * option change re-runs this function) would undo the resolution or
    * half-apply the standard, so after load only log the restart notice. */
   var.key = "virtualjaguar_bios";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      bool bios_want = (strcmp(var.value, "enabled") == 0);
      if (!content_loaded)
      {
         vjs.useJaguarBIOS = bios_want;
         bios_option_at_load = bios_want;
         bios_restart_notice_logged = 0;
      }
      else if (bios_want == bios_option_at_load)
         bios_restart_notice_logged = 0;
      else if (!bios_restart_notice_logged)
      {
         LOG_INF("[BIOS] boot ROM option change to %s takes effect on restart\n",
                 var.value);
         bios_restart_notice_logged = 1;
      }
   }

   var.key = "virtualjaguar_bios_type";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "m") == 0)
         vjs.biosType = BT_M_SERIES;
      else if (strcmp(var.value, "custom") == 0)
         vjs.biosType = BT_CUSTOM;
      else if (strcmp(var.value, "open") == 0)
         vjs.biosType = BT_OPEN;
      else
         vjs.biosType = BT_K_SERIES;
   }

   var.key = "virtualjaguar_pal";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      bool ntsc_want = (strcmp(var.value, "enabled") != 0);
      if (!content_loaded)
      {
         vjs.hardwareTypeNTSC = ntsc_want;
         ntsc_option_at_load = ntsc_want;
         pal_restart_notice_logged = 0;
      }
      else if (ntsc_want == ntsc_option_at_load)
         pal_restart_notice_logged = 0;
      else if (!pal_restart_notice_logged)
      {
         LOG_INF("[VIDEO] PAL option change to %s takes effect on restart\n",
                 var.value);
         pal_restart_notice_logged = 1;
      }
   }

   var.key = "virtualjaguar_memory_track";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
      opt_memory_track = (strcmp(var.value, "disabled") != 0);

   /* Jaguar GameDrive: mode is latched here; activation happens at
    * content load (JGDLoadROM), so mid-game toggles apply on restart. */
   var.key = "virtualjaguar_jgd";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "enabled") == 0)
         JGDSetMode(JGD_MODE_ENABLED);
      else if (strcmp(var.value, "disabled") == 0)
         JGDSetMode(JGD_MODE_DISABLED);
      else
         JGDSetMode(JGD_MODE_AUTO);
   }
   else
      JGDSetMode(JGD_MODE_AUTO);

   /* GameDrive SD card (#783): a host folder acting as the card.  Access
    * can change live -- turning it off closes every open handle. */
   var.key = "virtualjaguar_jgd_sd";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "disabled") == 0)
         JGDFSSetAccess(JGDFS_ACCESS_OFF);
      else if (strcmp(var.value, "readonly") == 0)
         JGDFSSetAccess(JGDFS_ACCESS_READONLY);
      else
         JGDFSSetAccess(JGDFS_ACCESS_READWRITE);
   }
   else
      JGDFSSetAccess(JGDFS_ACCESS_READWRITE);

   var.key = "virtualjaguar_cd_bios_type";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "dev") == 0)
         vjs.cdBiosType = CDBIOS_DEV;
      else
         vjs.cdBiosType = CDBIOS_RETAIL;
   }

   var.key = "virtualjaguar_cd_boot_mode";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "hle") == 0)
         vjs.cdBootMode = CDBOOT_HLE;
      else if (strcmp(var.value, "bios") == 0)
         vjs.cdBootMode = CDBOOT_BIOS;
      else
         vjs.cdBootMode = CDBOOT_AUTO;
   }

   var.key = "virtualjaguar_cd_read_speed";
   var.value = NULL;

   if (get_variable_pertitle(&var) && var.value)
   {
      if (strcmp(var.value, "1x") == 0)
         vjs.cdReadSpeed = CDSPEED_1X;
      else if (strcmp(var.value, "4x") == 0)
         vjs.cdReadSpeed = CDSPEED_4X;
      else if (strcmp(var.value, "8x") == 0)
         vjs.cdReadSpeed = CDSPEED_8X;
      else if (strcmp(var.value, "instant") == 0)
         vjs.cdReadSpeed = CDSPEED_INSTANT;
      else
         vjs.cdReadSpeed = CDSPEED_2X;
   }
   else
      vjs.cdReadSpeed = CDSPEED_2X;

   /* Port 2 controller type (#429).  Precedence, per the design spec:
    *   1. a device the frontend explicitly set via
    *      retro_set_controller_port_device wins until it changes it again;
    *   2. otherwise this option;
    *   3. "auto" resolves through the per-title DB, and falls back to
    *      "pad" -- which is bit-identical to a core without this feature.
    * No titledb row ships in this PR, so "auto" is "pad" for every title
    * today and the mouse is strictly opt-in.
    *
    * Port 1 (#436) follows the same precedence, but offers pad or rotary
    * only and will never get a titledb row -- see p1_device_from_option. */
   {
      bool tap1 = false, tap2 = false;
      InputDevType p1 = p1_device_from_option(&tap1);
      InputDevType p2 = p2_device_from_option(&tap2);

      if (port_device_forced[1])
      {
         p2   = port_device_frontend[1];
         tap2 = port_teamtap_frontend[1];
      }

      apply_port_device(1, p2, tap2);

      if (port_device_forced[0])
      {
         p1   = port_device_frontend[0];
         tap1 = port_teamtap_frontend[0];
      }

      apply_port_device(0, p1, tap1);
   }

   /* Pro Controller preset (#514).  Independent of the frontend-forced
    * precedence above -- no RETRO_DEVICE subclass currently asks for a
    * Pro Controller, so this is core-option-only -- but still gated on
    * the port actually being a standard pad: a port the frontend or
    * option has moved to the mouse/rotary/analog/driving/paddle/lightgun
    * device has no RetroPad-to-Jaguar-key mapping for this preset to
    * affect. */
   pro_controller[0] = (port_device_active[0] == INPUTDEV_PAD)
                        && p1_pro_controller_from_option();
   pro_controller[1] = (port_device_active[1] == INPUTDEV_PAD)
                        && p2_pro_controller_from_option();

   var.key   = "virtualjaguar_mouse_sensitivity";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      /* Percent -> Q8 (256 == 1.0).  Clamp BEFORE the multiply: the
       * option value comes from the frontend's config file, which a user
       * can hand-edit to anything, and InputDevSetScale's own clamp fires
       * only after this multiply has already overflowed a signed int.
       * 1600% is InputDevSetScale's 4096 ceiling expressed as a percent
       * (4096 * 100 / 256), so nothing reachable is lost. */
      int pct = atoi(var.value);
      if (pct < 1)
         pct = 100;
      if (pct > 1600)
         pct = 1600;
      mouse_scale_q8 = (int32_t)((pct * 256) / 100);
   }
   else
      mouse_scale_q8 = 256;

   var.key   = "virtualjaguar_rotary_sensitivity";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      /* Same pre-multiply clamp as the mouse ladder above, for the same
       * hand-edited-config reason. */
      int pct = atoi(var.value);
      if (pct < 1)
         pct = 100;
      if (pct > 1600)
         pct = 1600;
      rotary_scale_q8 = (int32_t)((pct * 256) / 100);
   }
   else
      rotary_scale_q8 = 256;

   /* Per-axis tuning (#439).  Read unconditionally: every one of these
    * defaults to the identity, so a build where nobody touched the menu
    * resolves to exactly the pre-#439 numbers. */
   mouse_deadzone[0]    = read_tune_units("virtualjaguar_mouse_deadzone_x");
   mouse_deadzone[1]    = read_tune_units("virtualjaguar_mouse_deadzone_y");
   mouse_offset[0]      = read_tune_units("virtualjaguar_mouse_offset_x");
   mouse_offset[1]      = read_tune_units("virtualjaguar_mouse_offset_y");
   mouse_exponent_q8[0] = read_tune_exponent("virtualjaguar_mouse_exponent_x");
   mouse_exponent_q8[1] = read_tune_exponent("virtualjaguar_mouse_exponent_y");

   rotary_deadzone      = read_tune_units("virtualjaguar_rotary_deadzone");
   rotary_offset        = read_tune_units("virtualjaguar_rotary_offset");
   rotary_exponent_q8   = read_tune_exponent("virtualjaguar_rotary_exponent");

   /* Analog / driving ladder (#437); units are ADC counts, see the
    * statics.  AxisTuneSet() owns the bounds, same as the others. */
   analog_deadzone[0]    = read_tune_units("virtualjaguar_analog_deadzone_x");
   analog_deadzone[1]    = read_tune_units("virtualjaguar_analog_deadzone_y");
   analog_offset[0]      = read_tune_units("virtualjaguar_analog_offset_x");
   analog_offset[1]      = read_tune_units("virtualjaguar_analog_offset_y");
   analog_exponent_q8[0] = read_tune_exponent("virtualjaguar_analog_exponent_x");
   analog_exponent_q8[1] = read_tune_exponent("virtualjaguar_analog_exponent_y");

   /* One scale and one tuning set per port, picked by what is actually
    * plugged into it -- the two ladders are separate options because a
    * spinner and a mouse want very different multipliers. */
   {
      unsigned port;

      for (port = 0; port < 2; port++)
         apply_port_tuning((int)port);
   }

   var.key   = "virtualjaguar_rotary_id";
   var.value = NULL;
   {
      int reports = (get_variable_pertitle(&var) && var.value
                     && !strcmp(var.value, "rotary")) ? 1 : 0;

      InputDevSetRotaryID(0, reports);
      InputDevSetRotaryID(1, reports);
   }

   var.key = "virtualjaguar_alt_inputs";
   var.value = NULL;
   if (get_variable_pertitle(&var) && var.value)
   {
      if (!strcmp(var.value, "enabled"))
         enable_alt_inputs = true;
      else
         enable_alt_inputs = false;
   }

   for (i = 0; i < 2; i++)
   {
      unsigned j;
      char key[64];

      /* Initialize all retropad mappings to BUTTON_NONE so unmapped
       * entries don't accidentally trigger BUTTON_U (index 0). */
      for (j = 0; j < RETROPAD_INPUT_COUNT; j++)
         jag_retropad[i][j] = BUTTON_NONE;

      build_port_option_key(key, sizeof(key), i, "_numpad_to_kb");
      var.key   = key;
      var.value = NULL;
      if (get_variable_pertitle(&var) && var.value)
      {
         if (!strcmp(var.value, "disabled"))
            numpad_to_kb[i] = 0;
         else if (!strcmp(var.value, "numbers"))
            numpad_to_kb[i] = 1;
         else if (!strcmp(var.value, "keypad"))
            numpad_to_kb[i] = 2;
      }

      for (j = 0; j < ARRAY_SIZE(retropad_option_map); j++)
      {
         build_port_option_key(key, sizeof(key), i, retropad_option_map[j].suffix);
         var.key   = key;
         var.value = NULL;
         if (get_variable_pertitle(&var) && var.value)
            jag_retropad[i][retropad_option_map[j].id] = get_button_id(var.value);
      }
   }

   /* Voice chat pulls exactly one field's worth of mic audio per retro_run
    * (see VoiceChatSetMicFrameRate), so it needs the same field rate the
    * core advertises.  Set here at the end rather than in the voice block
    * above, because the NTSC/PAL option this derives from is read further
    * down in this same function. */
   VoiceChatSetMicFrameRate((unsigned)(JaguarGetFieldRateHz() * 1000.0
                                       + 0.5));

   update_option_visibility();

   /* Option explanations (#841): re-push the sublabels only when this
    * option change altered the amendment set.  Not on the load path, which
    * calls it once at the end when blit-memo is resolved (see
    * perf_warn_idle_skip_suppressed above), and never from the
    * update-display callback. */
   if (content_loaded)
      explain_update();
}

/* Enhancement profile (P9) runtime demotion: the 'auto' watch measured a
 * sustained frame-budget overrun early in the session, so drop the
 * titledb-sourced enhancement defaults NOW, once, at a frame boundary
 * (called from retro_run() between the frameskip verdict and the pre-render
 * geometry latch -- no halfline is mid-render there).
 *
 * True color re-resolves live through the check_variables() below, exactly
 * like a user toggling the option.  Internal resolution is normally
 * restart-only because SET_GEOMETRY cannot GROW past the advertised
 * maximum (see the load-time latch in retro_load_game), but a demotion
 * only ever SHRINKS 2x -> 1x, which stays inside the session's advertised
 * maximum: ShadowHiresSetN(1) tears the hi-res arena down (the same
 * teardown the load-time allocation-failure fallback uses), the memo cache
 * is flushed because its recorded post-states are sized N*N, and zeroing
 * videoWidth/videoHeight forces the existing pre-render geometry block in
 * retro_run() to re-latch pitch + SET_GEOMETRY from TOM's current stock
 * size before the next frame renders.  Presentation-only throughout:
 * emulation state, savestates, run-ahead and netplay are unaffected.
 *
 * Only a DB-sourced 2x is dropped (hires_from_titledb): a user's explicit
 * 2x is out of reach, per the profile's contract. */
static void enhancement_auto_demote(void)
{
   enhancement_auto_demoted = 1;
   LOG_WRN("[perf] enhancement profile 'auto': the audio buffer reported "
           "underrun danger for %u consecutive frames -- dropping the "
           "per-title enhancement defaults for this session (measured "
           "frame-budget overrun). Set the Enhancement Profile option to "
           "'quality' to keep them regardless.\n",
           (unsigned)ENH_DEMOTE_UNDERRUN_FRAMES);
   if (hires_from_titledb && shadowHiresN > 1)
   {
      LOG_WRN("[perf] internal resolution: per-title default %dx -> 1x\n",
              shadowHiresN);
      BlitMemoFlush();
      ShadowHiresSetN(1);
      /* Force the pre-render geometry block in retro_run() to re-latch
       * game_width/game_height, the screen pitch and SET_GEOMETRY from
       * TOM's current stock size. */
      videoWidth  = 0;
      videoHeight = 0;
   }
   /* Re-resolve every option with the suppression now active: true color
    * (and any future live-applied enhancement default) falls back to the
    * user's own value on this same code path a menu toggle would take. */
   check_variables();
}

/* Team Tap sockets 1-3 (#513).
 *
 * Everything behind the adapter is an ordinary standard pad, so this is
 * the plain default RetroPad layout -- byte for byte the mapping the
 * non-remapped socket-0 branch below uses.
 *
 * FIXED, and deliberately so.  The per-port remap tables
 * (jag_retropad[2][...], enable_alt_inputs) and the numpad-to-keyboard
 * option (numpad_to_kb[2]) are indexed by PORT and exist because
 * RetroArch's own Controls menu cannot reach four of the keypad keys (7,
 * 8, 9 and the two symbol keys).  Growing them to eight sockets would
 * mean eight copies of every per-port remap option in
 * libretro_core_options.h for a device most users will never plug in;
 * pads 3-8 remap through the frontend's Controls menu instead, which
 * reaches everything in this table.  Documented in
 * docs/input-devices-user-guide.md. */
static const struct { unsigned char id; unsigned char slot; } teamtap_map[] = {
   { RETRO_DEVICE_ID_JOYPAD_UP,     BUTTON_U },
   { RETRO_DEVICE_ID_JOYPAD_DOWN,   BUTTON_D },
   { RETRO_DEVICE_ID_JOYPAD_LEFT,   BUTTON_L },
   { RETRO_DEVICE_ID_JOYPAD_RIGHT,  BUTTON_R },
   { RETRO_DEVICE_ID_JOYPAD_A,      BUTTON_A },
   { RETRO_DEVICE_ID_JOYPAD_B,      BUTTON_B },
   { RETRO_DEVICE_ID_JOYPAD_Y,      BUTTON_C },
   { RETRO_DEVICE_ID_JOYPAD_SELECT, BUTTON_PAUSE },
   { RETRO_DEVICE_ID_JOYPAD_START,  BUTTON_OPTION },
   { RETRO_DEVICE_ID_JOYPAD_X,      BUTTON_0 },
   { RETRO_DEVICE_ID_JOYPAD_L,      BUTTON_1 },
   { RETRO_DEVICE_ID_JOYPAD_R,      BUTTON_2 },
   { RETRO_DEVICE_ID_JOYPAD_L2,     BUTTON_3 },
   { RETRO_DEVICE_ID_JOYPAD_R2,     BUTTON_4 },
   { RETRO_DEVICE_ID_JOYPAD_L3,     BUTTON_5 },
   { RETRO_DEVICE_ID_JOYPAD_R3,     BUTTON_6 }
};

/* Which frontend port drives which (Jaguar port, tap socket).
 *
 * Ports 1 and 2 keep their existing meaning -- socket 0 of Jaguar port 1
 * and 2 -- so nothing an existing user has bound moves.  The extra
 * sockets are appended after them, port 1's first.  With one tap on
 * Jaguar port 1 the four players are therefore on FRONTEND ports 1, 3, 4
 * and 5, which is the sort of thing that generates a bug report unless
 * it is written down: docs/input-devices-user-guide.md carries the
 * table. */
static const unsigned teamtap_user[2][3] = { { 2, 3, 4 }, { 5, 6, 7 } };

static void update_teamtap_input(void)
{
   unsigned port, socket, i;

   for (port = 0; port < 2; port++)
   {
      uint8_t *buttons;

      if (!JoystickGetTeamTap((int)port))
         continue;

      buttons = joypad_buttons[port];

      for (socket = 1; socket < JOYPAD_SOCKETS; socket++)
      {
         unsigned  user = teamtap_user[port][socket - 1];
         uint8_t  *slot = buttons + socket * JOYPAD_SOCKET_SLOTS;
         /* Unsigned, unlike the int16_t the socket-0 path carries: R3 is
          * bit 15, so a signed accumulator would go negative there and
          * the comparison below would be reasoning about sign extension
          * for no reason. */
         uint32_t  ret  = 0;

         if (libretro_supports_bitmasks)
            ret = (uint32_t)(uint16_t)input_state_cb(user, RETRO_DEVICE_JOYPAD,
                                                     0,
                                                     RETRO_DEVICE_ID_JOYPAD_MASK);
         else
         {
            for (i = RETRO_DEVICE_ID_JOYPAD_B;
                 i <= RETRO_DEVICE_ID_JOYPAD_R3; ++i)
               if (input_state_cb(user, RETRO_DEVICE_JOYPAD, 0, i))
                  ret |= (uint32_t)1 << i;
         }

         for (i = 0; i < ARRAY_SIZE(teamtap_map); i++)
            if (ret & ((uint32_t)1 << teamtap_map[i].id))
               slot[teamtap_map[i].slot] = 0xff;
      }
   }
}

static void update_input(void)
{
   unsigned i;
   int16_t ret[2];
   unsigned player;
   /* Keyboard fallback polls run only once a keyboard has proven itself
    * (kb_event_seen) -- or unconditionally, exactly as before, when the
    * frontend declined the keyboard callback and no proof is possible. */
   bool kb_poll = !kb_callback_registered || kb_event_seen;
   if (!input_poll_cb)
      return;

   ret[0] = ret[1] = 0;
   input_poll_cb();

   /* Clear ALL FOUR SOCKETS per port, unconditionally -- not just the
    * socket-0 slots [0..20] this loop used to cover, and not gated on
    * whether a tap is currently attached.  A conditional clear would
    * leave a pad in socket 2 latching its last press forever the moment
    * the adapter was detached, and would give the feature two clear
    * paths to keep in step.  Still bit-identical with no tap selected:
    * the decode never reads above slot 20 then. */
   for (i = 0; i < JOYPAD_BUTTON_SLOTS; i++){
       joypad0Buttons[i] = 0x00;
       joypad1Buttons[i] = 0x00;
   }

   if (libretro_supports_bitmasks)
   {
      for (player = 0; player < 2; player++)
         ret[player] = input_state_cb(player, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
   }
   else
   {
      for (player = 0; player < 2; player++)
      {
         for (i=RETRO_DEVICE_ID_JOYPAD_B; i <= RETRO_DEVICE_ID_JOYPAD_R3; ++i)
            if (input_state_cb(player, RETRO_DEVICE_JOYPAD, 0, i))
               ret[player] |= (1 << i);
      }
   }

   if (enable_alt_inputs)
   {
      int16_t analog_val[2][4];

      for (player = 0; player < 2; player++)
      {
         // for buttons remapped to analogs
         analog_val[player][0] = input_state_cb(player, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
         analog_val[player][1] = input_state_cb(player, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
         analog_val[player][2] = input_state_cb(player, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
         analog_val[player][3] = input_state_cb(player, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);

         for (i = RETRO_DEVICE_ID_JOYPAD_B; i <= RETRO_DEVICE_ID_JOYPAD_RR; i++)
         {
            if (jag_retropad[player][i] == BUTTON_NONE)
               continue;

            if (i < RETRO_DEVICE_ID_JOYPAD_LU) // dpad, buttons and triggers
            {
               if (ret[player] & (1 << i))
                  joypad_buttons[player][jag_retropad[player][i]] = 0xff;
            }
            else if (i > RETRO_DEVICE_ID_JOYPAD_R3) // analogs
            {
               switch (i)
               {
                  case RETRO_DEVICE_ID_JOYPAD_LU:
                     if (analog_val[player][0] < -ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_LU]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_LD:
                     if (analog_val[player][0] > ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_LD]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_LL:
                     if (analog_val[player][1] < -ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_LL]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_LR:
                     if (analog_val[player][1] > ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_LR]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_RU:
                     if (analog_val[player][2] < -ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_RU]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_RD:
                     if (analog_val[player][2] > ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_RD]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_RL:
                     if (analog_val[player][3] < -ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_RL]] = 0xff;
                     break;
                  case RETRO_DEVICE_ID_JOYPAD_RR:
                     if (analog_val[player][3] > ANALOG_THRESHOLD)
                        joypad_buttons[player][jag_retropad[player][RETRO_DEVICE_ID_JOYPAD_RR]] = 0xff;
                     break;
               }
            }
         }

         // numpad buttons to keyboard
         if (numpad_to_kb[player] == 1)
         {
            for (i = 0; i < 12; i++)
               if (input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, number_keys[i]))
                  joypad_buttons[player][i + 4] = 0xff; // i + 4 because numpad enums start at 4
         }
         else if (numpad_to_kb[player] == 2)
         {
            for (i = 0; i < 12; i++)
               if (input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, keypad_keys[i]))
                  joypad_buttons[player][i + 4] = 0xff;
         }
      }
   }
   else
   {
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_UP))
         joypad0Buttons[BUTTON_U] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_DOWN))
         joypad0Buttons[BUTTON_D] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_LEFT))
         joypad0Buttons[BUTTON_L] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT))
         joypad0Buttons[BUTTON_R] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_A))
         joypad0Buttons[BUTTON_A] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_B))
         joypad0Buttons[BUTTON_B] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_Y))
         joypad0Buttons[BUTTON_C] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_SELECT))
         joypad0Buttons[BUTTON_PAUSE] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_START))
         joypad0Buttons[BUTTON_OPTION] = 0xff;
      /* Pro Controller preset (#514): X/L1/R1/L2/R2 target the five
       * aliased keypad slots (9/4/6/8/7 -- docs/teamtap-procontroller-
       * spike.md section 9.4/9.5) instead of the legacy Numpad 0-4
       * bindings below.  pro_controller[player] defaults false, so the
       * else branch is verbatim the pre-existing mapping -- byte-
       * identical output with the preset off.  The keyboard fallbacks
       * (0-4 keys) are split out unchanged directly below: they are a
       * literal keypad-digit shortcut, not an alias of these RetroPad
       * buttons, so they keep hitting BUTTON_0..BUTTON_4 regardless of
       * the preset. */
      if (pro_controller[0])
      {
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
            joypad0Buttons[BUTTON_9] = 0xff;   /* Pro X -- keypad 9 */
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_L))
            joypad0Buttons[BUTTON_4] = 0xff;   /* Pro Left shoulder -- keypad 4 */
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_R))
            joypad0Buttons[BUTTON_6] = 0xff;   /* Pro Right shoulder -- keypad 6 */
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_L2))
            joypad0Buttons[BUTTON_8] = 0xff;   /* Pro Y -- keypad 8 */
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_R2))
            joypad0Buttons[BUTTON_7] = 0xff;   /* Pro Z -- keypad 7 */
      }
      else
      {
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
            joypad0Buttons[BUTTON_0] = 0xff;
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_L))
            joypad0Buttons[BUTTON_1] = 0xff;
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_R))
            joypad0Buttons[BUTTON_2] = 0xff;
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_L2))
            joypad0Buttons[BUTTON_3] = 0xff;
         if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_R2))
            joypad0Buttons[BUTTON_4] = 0xff;
      }
      /* Keyboard fallbacks below are latch-gated (kb_poll): 24 frontend
       * round trips per frame otherwise, all returning 0 on any device
       * without a keyboard (#569/P8). */
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_0))
         joypad0Buttons[BUTTON_0] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_1))
         joypad0Buttons[BUTTON_1] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_2))
         joypad0Buttons[BUTTON_2] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_3))
         joypad0Buttons[BUTTON_3] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_4))
         joypad0Buttons[BUTTON_4] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_L3) || (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_5)? 1 : 0))
         joypad0Buttons[BUTTON_5] = 0xff;
      if (ret[0] & (1 << RETRO_DEVICE_ID_JOYPAD_R3) || (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_6)? 1 : 0))
         joypad0Buttons[BUTTON_6] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_7)? 1 : 0))
         joypad0Buttons[BUTTON_7] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_8)? 1 : 0))
         joypad0Buttons[BUTTON_8] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_9)? 1 : 0))
         joypad0Buttons[BUTTON_9] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_MINUS)? 1 : 0))
         joypad0Buttons[BUTTON_s] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_EQUALS)? 1 : 0))
         joypad0Buttons[BUTTON_d] = 0xff;

      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_UP))
         joypad1Buttons[BUTTON_U] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_DOWN))
         joypad1Buttons[BUTTON_D] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_LEFT))
         joypad1Buttons[BUTTON_L] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT))
         joypad1Buttons[BUTTON_R] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_A))
         joypad1Buttons[BUTTON_A] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_B))
         joypad1Buttons[BUTTON_B] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_Y))
         joypad1Buttons[BUTTON_C] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_SELECT))
         joypad1Buttons[BUTTON_PAUSE] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_START))
         joypad1Buttons[BUTTON_OPTION] = 0xff;
      /* Pro Controller preset (#514) -- port 2, same shape as port 1
       * above.  Keyboard fallbacks (p/q/w/e/r) keep hitting the literal
       * keypad digits regardless of the preset, same reasoning as port 1. */
      if (pro_controller[1])
      {
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
            joypad1Buttons[BUTTON_9] = 0xff;   /* Pro X -- keypad 9 */
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_L))
            joypad1Buttons[BUTTON_4] = 0xff;   /* Pro Left shoulder -- keypad 4 */
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_R))
            joypad1Buttons[BUTTON_6] = 0xff;   /* Pro Right shoulder -- keypad 6 */
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_L2))
            joypad1Buttons[BUTTON_8] = 0xff;   /* Pro Y -- keypad 8 */
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_R2))
            joypad1Buttons[BUTTON_7] = 0xff;   /* Pro Z -- keypad 7 */
      }
      else
      {
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
            joypad1Buttons[BUTTON_0] = 0xff;
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_L))
            joypad1Buttons[BUTTON_1] = 0xff;
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_R))
            joypad1Buttons[BUTTON_2] = 0xff;
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_L2))
            joypad1Buttons[BUTTON_3] = 0xff;
         if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_R2))
            joypad1Buttons[BUTTON_4] = 0xff;
      }
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_p))
         joypad1Buttons[BUTTON_0] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_q))
         joypad1Buttons[BUTTON_1] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_w))
         joypad1Buttons[BUTTON_2] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_e))
         joypad1Buttons[BUTTON_3] = 0xff;
      if (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_r))
         joypad1Buttons[BUTTON_4] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_L3) || (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_t)? 1 : 0))
         joypad1Buttons[BUTTON_5] = 0xff;
      if (ret[1] & (1 << RETRO_DEVICE_ID_JOYPAD_R3) || (kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_y)? 1 : 0))
         joypad1Buttons[BUTTON_6] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_u)? 1 : 0))
         joypad1Buttons[BUTTON_7] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_i)? 1 : 0))
         joypad1Buttons[BUTTON_8] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_o)? 1 : 0))
         joypad1Buttons[BUTTON_9] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_LEFTBRACKET)? 1 : 0))
         joypad1Buttons[BUTTON_s] = 0xff;
      if ((kb_poll && input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, RETROK_RIGHTBRACKET)? 1 : 0))
         joypad1Buttons[BUTTON_d] = 0xff;
   }

   /* ---- non-pad devices (#428/#429) --------------------------------
    *
    * Runs after every retropad fill path so it cannot be bypassed by one
    * of them.  There are three (the plain bitmask branch, the
    * enable_alt_inputs remap branch including its analog-as-button cases,
    * and the numpad_to_kb sub-path that writes slots 4-15 straight from
    * RETRO_DEVICE_KEYBOARD) and missing any one of them would keep
    * injecting host presses into a port with no pad plugged into it.
    *
    * A mouse port takes NOTHING from the retropad: physically there is no
    * pad there, and leaving the host contribution would let a gamepad and
    * a mouse drive the same six lines at once.
    *
    * The suppression is deferred until the mouse is LIVE -- see
    * inputdev_live: reading the frontend's mouse state first and
    * suppressing only once it has been non-zero guarantees that selecting
    * a mouse can never leave the port with no working input at all.
    *
    * A ROTARY PORT IS DIFFERENT, and this is the branch that matters most
    * to a real user.  A rotary is a modified standard controller: it
    * really does have A, B, C, Option, Pause and the keypad, and those
    * stay wired to the retropad.  Only Up/Down/Left/Right are withheld,
    * because on that controller those four lines ARE the encoder (Up and
    * Down do not exist; Left/Right are Phase 0/Phase 1) -- so the withhold
    * is unconditional here, with no inputdev_live deferral, for the reason
    * spelled out at inputdev_live itself.
    *
    * Keeping the buttons is not a nicety.  Tempest 2000's rotary support
    * is hidden behind an unlock that requires pressing PAUSE ON BOTH
    * CONTROLLERS SIMULTANEOUSLY from the Options screen, and the unlock
    * is persisted in the game's EEPROM save.  Zero the whole array for a
    * rotary port and the user can never turn the feature on at all. */
   if (InputDevAnyAttached())
   {
      for (player = 0; player < 2; player++)
      {
         InputDevType t = InputDevGetType((int)player);
         int32_t  dx, dy;
         uint32_t buttons;

         if (t == INPUTDEV_PAD)
            continue;

         /* Paddle / early-board ADC stick (#505): an ABSOLUTE device like
          * the two below, but it drives the motherboard converter at
          * $F17C00 and nothing on the $F14000 matrix, so this branch is
          * the whole integration -- no liveness latch and no pad
          * suppression.
          *
          * NO LIVENESS LATCH is the deliberate difference from the branch
          * below.  That one exists because an engaged analog controller
          * STEALS the port's matrix from a pad the frontend may really be
          * routing; the paddle steals nothing (the pots are separate
          * connector pins, so the digital pad on this port stays fully
          * live).  And gating on a deflection would break the one shipped
          * consumer: BattleSphere's calibrator asks the player to align a
          * crosshair with the stick CENTRED, which an un-engaged device
          * reading the $00 rail could never satisfy.  A frontend with no
          * analog routed reports 0/0, which is centre -- exactly what a
          * plugged-in, untouched stick reads.
          *
          * Buttons are not read here at all: the paddle's switches are
          * the ordinary pad's, already decoded by joystick.c. */
         if (t == INPUTDEV_PADDLE)
         {
            InputDevFeedPaddle((int)player,
                               (int32_t)input_state_cb(player,
                                  RETRO_DEVICE_ANALOG,
                                  RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                  RETRO_DEVICE_ID_ANALOG_X),
                               (int32_t)input_state_cb(player,
                                  RETRO_DEVICE_ANALOG,
                                  RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                  RETRO_DEVICE_ID_ANALOG_Y));
            continue;
         }

         /* 6D controller (#538): TR10's three-bank advanced controller,
          * six analog DOF and seven buttons plus Rezero.
          *
          * SIX DOF ONTO A RETROPAD.  A RetroPad exposes exactly six
          * analog signals a frontend can reasonably route -- two sticks
          * and the two analog-capable shoulder pairs -- so the mapping is
          * one-to-one with nothing doubled up:
          *
          *   left stick X   -> X   (translate left / right)
          *   left stick Y   -> Y   (translate up / down)
          *   R2 - L2        -> Z   (translate fore / aft, "thrust")
          *   right stick X  -> TX  (yaw, per TR10's naming)
          *   R  - L         -> TY  (roll)
          *   right stick Y  -> TZ  (pitch)
          *
          * The two shoulder pairs are read through
          * RETRO_DEVICE_INDEX_ANALOG_BUTTON, which yields a real analog
          * value on a frontend that has one and a clean 0 / 32767 on one
          * that does not -- so the device degrades to digital roll and
          * thrust rather than losing two DOF.  The bipolar difference is
          * the same shape the driving skin already uses for its
          * accelerator / brake pair.
          *
          * The pairing of DOF to host axis is a CHOICE, not a spec: TR10
          * defines what the six values mean to the machine and says
          * nothing about what a human holds.  Anyone testing this should
          * expect to want it different.
          *
          * LIVENESS: same guardrail as the analog controller -- inert,
          * and bit-identical to a pad, until some axis deflects past the
          * shared threshold, because a centred stick is indistinguishable
          * from "no analog routed at all".
          *
          * PAUSE AND OPTION ARE UNREACHABLE while this device is engaged,
          * and that is the hardware, not an omission: the 6D bank tables
          * have no Pause and no Option bit. TR10's answer is a physical
          * joypad in the controller's DB15 passthrough, which has no
          * emulated equivalent (inputdev.h). */
         if (t == INPUTDEV_6D)
         {
            int32_t  ax[INPUTDEV_6D_AXES];
            int32_t  sh[4];   /* L2, R2, L, R -- see the fallback below */
            uint32_t sw = 0;
            int      i;
            static const unsigned sh_id[4] = {
               RETRO_DEVICE_ID_JOYPAD_L2, RETRO_DEVICE_ID_JOYPAD_R2,
               RETRO_DEVICE_ID_JOYPAD_L,  RETRO_DEVICE_ID_JOYPAD_R
            };

            ax[INPUTDEV_6D_X]  = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
                     RETRO_DEVICE_ID_ANALOG_X);
            ax[INPUTDEV_6D_Y]  = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
                     RETRO_DEVICE_ID_ANALOG_Y);
            ax[INPUTDEV_6D_TX] = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                     RETRO_DEVICE_ID_ANALOG_X);
            ax[INPUTDEV_6D_TZ] = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                     RETRO_DEVICE_ID_ANALOG_Y);
            /* The two shoulder pairs, read as ANALOG BUTTONS so a
             * frontend with real pressure gives proportional thrust and
             * roll.  DIGITAL FALLBACK, and it is not optional: a
             * frontend that does not implement analog-button reads
             * answers 0 for a shoulder that is being held, which would
             * leave Z and TY permanently at rest -- two of the six DOF
             * silently dead, not merely non-proportional.  So a zero
             * analog read on a button the digital mask says is DOWN is
             * promoted to full scale.  Same shape as the driving skin's
             * `if (r2 || l2)` fallback. */
            for (i = 0; i < 4; i++)
            {
               sh[i] = (int32_t)input_state_cb(player, RETRO_DEVICE_ANALOG,
                          RETRO_DEVICE_INDEX_ANALOG_BUTTON, sh_id[i]);
               if (sh[i] == 0 && (ret[player] & (1 << sh_id[i])))
                  sh[i] = 32767;
            }

            ax[INPUTDEV_6D_Z]  = sh[1] - sh[0];   /* R2 - L2 */
            ax[INPUTDEV_6D_TY] = sh[3] - sh[2];   /* R  - L  */

            for (i = 0; i < INPUTDEV_6D_AXES; i++)
            {
               if (ax[i] > ANALOG_THRESHOLD || ax[i] < -ANALOG_THRESHOLD)
               {
                  if (!inputdev_live[player])
                  {
                     inputdev_live[player] = true;
                     LOG_INF("[input] port %d: 6D controller is live, "
                             "RetroPad released\n", player + 1);
                  }
                  break;
               }
            }

            if (inputdev_live[player])
            {
               /* A-D on the same four face slots the analog controller
                * uses; E / F on the stick clicks; G and Rezero on
                * Start / Select, which are otherwise dead here because
                * the device has no Pause or Option bit at all. */
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_A))
                  sw |= INPUTDEV_SW_A;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_B))
                  sw |= INPUTDEV_SW_B;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_Y))
                  sw |= INPUTDEV_SW_C;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
                  sw |= INPUTDEV_SW_D;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_L3))
                  sw |= INPUTDEV_SW_E;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_R3))
                  sw |= INPUTDEV_SW_F;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_START))
                  sw |= INPUTDEV_SW_G;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_SELECT))
                  sw |= INPUTDEV_SW_REZERO;

               memset(joypad_buttons[player], 0x00, BUTTON_LAST + 1);
               InputDevFeed6D((int)player, ax, sw);
            }
            continue;
         }

         /* Analog / driving controller (#437): an ABSOLUTE device fed
          * from RETRO_DEVICE_ANALOG, not the relative mouse path below.
          *
          * LIVENESS: same rule as the mouse, adapted to an absolute
          * source.  A centred stick is indistinguishable from "no analog
          * routed at all", so the port keeps its RetroPad -- and the
          * device stays entirely inert, controller-type probes included
          * (inputdev.h, ENGAGEMENT) -- until a deflection past the
          * existing stick-to-dpad threshold proves the frontend is
          * routing analog state.  Button presses deliberately do NOT
          * count: they are ambiguous with pad presses.  Once live, the
          * whole pad is suppressed (the physical device has no keypad /
          * Pause / Option -- TR10 gives it A-D, a hat and two axes). */
         if (inputdev_is_analog_type(t))
         {
            int32_t  ax, ay;
            uint32_t sw = 0;

            ax = (int32_t)input_state_cb(player, RETRO_DEVICE_ANALOG,
                                         RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                         RETRO_DEVICE_ID_ANALOG_X);
            ay = (int32_t)input_state_cb(player, RETRO_DEVICE_ANALOG,
                                         RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                         RETRO_DEVICE_ID_ANALOG_Y);

            if (t == INPUTDEV_DRIVING)
            {
               /* Driving skin: steering on stick X; accelerator / brake
                * on the R2 / L2 analog triggers when the frontend
                * reports them (0..32767 each), stick Y otherwise.  The
                * feed convention is +y DOWN (host), which the device
                * flips to TR10's +accelerator, so accel must arrive
                * negative here. */
               int32_t r2 = (int32_t)input_state_cb(player,
                               RETRO_DEVICE_ANALOG,
                               RETRO_DEVICE_INDEX_ANALOG_BUTTON,
                               RETRO_DEVICE_ID_JOYPAD_R2);
               int32_t l2 = (int32_t)input_state_cb(player,
                               RETRO_DEVICE_ANALOG,
                               RETRO_DEVICE_INDEX_ANALOG_BUTTON,
                               RETRO_DEVICE_ID_JOYPAD_L2);

               if (r2 || l2)
                  ay = l2 - r2;
            }

            if (!inputdev_live[player]
                && (ax > ANALOG_THRESHOLD || ax < -ANALOG_THRESHOLD
                    || ay > ANALOG_THRESHOLD || ay < -ANALOG_THRESHOLD))
            {
               inputdev_live[player] = true;
               LOG_INF("[input] port %d: analog controller is live, "
                       "RetroPad released\n", player + 1);
            }

            if (inputdev_live[player])
            {
               /* A/B/C from the same RetroPad slots the pad maps them to
                * (A/B/Y); D -- TR10's fourth button -- on X.  Hat (gear
                * shift Up/Down on the driving skin) from the d-pad. */
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_A))
                  sw |= INPUTDEV_SW_A;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_B))
                  sw |= INPUTDEV_SW_B;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_Y))
                  sw |= INPUTDEV_SW_C;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_X))
                  sw |= INPUTDEV_SW_D;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_UP))
                  sw |= INPUTDEV_SW_UP;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_DOWN))
                  sw |= INPUTDEV_SW_DOWN;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_LEFT))
                  sw |= INPUTDEV_SW_LEFT;
               if (ret[player] & (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT))
                  sw |= INPUTDEV_SW_RIGHT;

               memset(joypad_buttons[player], 0x00, BUTTON_LAST + 1);
               InputDevFeedAnalog((int)player, ax, ay, sw);
            }
            continue;
         }

         /* A LIGHT GUN IS AN ABSOLUTE POINTER, so it shares nothing with
          * the two relative-motion devices below and returns early.
          *
          * The whole hi-res guardrail (#400) is the two divisions here.
          * RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X/Y are normalised over the
          * frame this core REPORTS, and retro_run publishes
          * game_width = tomWidth * shadowHiresN.  Dividing back down to
          * tomWidth/tomHeight is what makes a 2x session latch the same
          * LPH/LPV as a 1x one; without it every shot would land at
          * roughly twice its intended position.  Nothing downstream of
          * here knows the internal-resolution option exists. */
         if (t == INPUTDEV_LIGHTGUN)
         {
            int32_t nat_w = (shadowHiresN > 0)
                          ? (int32_t)(game_width  / shadowHiresN) : 0;
            int32_t nat_h = (shadowHiresN > 0)
                          ? (int32_t)(game_height / shadowHiresN) : 0;
            int32_t gx    = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_LIGHTGUN, 0,
                     RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X);
            int32_t gy    = (int32_t)input_state_cb(player,
                     RETRO_DEVICE_LIGHTGUN, 0,
                     RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y);
            int32_t col   = 0;
            int32_t rowpx = 0;
            int      off;

            buttons = 0;
            if (input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                               RETRO_DEVICE_ID_LIGHTGUN_TRIGGER))
               buttons |= INPUTDEV_GUN_TRIGGER;
            if (input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                               RETRO_DEVICE_ID_LIGHTGUN_AUX_A))
               buttons |= INPUTDEV_GUN_AUX_A;
            if (input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                               RETRO_DEVICE_ID_LIGHTGUN_AUX_B))
               buttons |= INPUTDEV_GUN_AUX_B;
            if (input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                               RETRO_DEVICE_ID_LIGHTGUN_START))
               buttons |= INPUTDEV_GUN_START;
            if (input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                               RETRO_DEVICE_ID_LIGHTGUN_SELECT))
               buttons |= INPUTDEV_GUN_SELECT;

            /* Off-screen is the "photodiode sees no light" case: no LP
             * pulse, so LPH/LPV keep their last value while the trigger
             * still reports normally (the pin is electrically the same
             * wherever the barrel points).  A frame before the first
             * geometry is published, or a coordinate outside the frame,
             * is treated the same way rather than clamped to an edge --
             * clamping would invent an aim point the player never made. */
            off = input_state_cb(player, RETRO_DEVICE_LIGHTGUN, 0,
                                 RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN)
                  ? 1 : 0;

            if (nat_w <= 0 || nat_h <= 0)
               off = 1;
            else
            {
               col   = ((gx + 0x8000) * nat_w) / 0x10000;
               rowpx = ((gy + 0x8000) * nat_h) / 0x10000;
               if (col < 0 || col >= nat_w || rowpx < 0 || rowpx >= nat_h)
                  off = 1;
            }

            InputDevFeedLightgun((int)player, col, rowpx, off, buttons);
            continue;
         }

         dx = (int32_t)input_state_cb(player, RETRO_DEVICE_MOUSE, 0,
                                      RETRO_DEVICE_ID_MOUSE_X);
         dy      = 0;
         buttons = 0;

         if (t == INPUTDEV_ROTARY)
         {
            /* Withhold only the four direction slots; everything from
             * BUTTON_s (4) up is a real switch on a real rotary.  The
             * phases are published into BUTTON_L / BUTTON_R by
             * InputDevClock() on each $F14000 row-0 read. */
            joypad_buttons[player][BUTTON_U] = 0x00;
            joypad_buttons[player][BUTTON_D] = 0x00;
            joypad_buttons[player][BUTTON_L] = 0x00;
            joypad_buttons[player][BUTTON_R] = 0x00;
         }
         else
         {
            dy = (int32_t)input_state_cb(player, RETRO_DEVICE_MOUSE, 0,
                                         RETRO_DEVICE_ID_MOUSE_Y);
            if (input_state_cb(player, RETRO_DEVICE_MOUSE, 0,
                               RETRO_DEVICE_ID_MOUSE_LEFT))
               buttons |= INPUTDEV_BTN_LEFT;
            if (input_state_cb(player, RETRO_DEVICE_MOUSE, 0,
                               RETRO_DEVICE_ID_MOUSE_RIGHT))
               buttons |= INPUTDEV_BTN_RIGHT;

            if (dx || dy || buttons)
            {
               if (!inputdev_live[player])
               {
                  inputdev_live[player] = true;
                  LOG_INF("[input] port %d: mouse is live, RetroPad released\n",
                          player + 1);
               }
            }

            if (inputdev_live[player])
               memset(joypad_buttons[player], 0x00, BUTTON_LAST + 1);
         }

         InputDevFeed((int)player, dx, dy, buttons);
      }
   }

   /* Team Tap sockets 1-3 (#513).  LAST, after every socket-0 path
    * including the non-pad suppression above, because those paths clear
    * socket 0 wholesale (BUTTON_LAST + 1 bytes) and this must not be
    * undone by one of them.  Inert unless a tap is attached, and
    * apply_port_device() guarantees a tap and a non-pad device are never
    * attached to the same port. */
   update_teamtap_input();
}

/************************************
 * libretro implementation
 ************************************/

static struct retro_system_av_info g_av_info;

void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name     = "Virtual Jaguar";
   info->library_version  = CORE_VERSION;
   info->need_fullpath    = false;
   info->valid_extensions = JAGUAR_VALID_EXTENSIONS;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   memset(info, 0, sizeof(*info));
   /* Advertised timing (issue #392).  The field rate is derived from the
    * field the core actually paces -- JaguarGetFieldRateHz(), defined
    * once in jaguar.h with its JTRM citations -- instead of the rounded
    * 60/50 that used to be hard-coded here.  A non-interlaced NTSC field
    * is 524 halflines x 31.7778 us = 60.05445 Hz; PAL is 624 x 32.0 us =
    * 50.08013 Hz.  (NOT 59.94 Hz: that is the 262.5-line INTERLACED rate,
    * and 525 halflines would put TOM into interlace -- JTRM Rev 8 p.15.)
    *
    * The declared sample rate has to follow, because retro_run hands the
    * frontend a FIXED batch of BUFNTSC/BUFPAL samples -- 800 / 960 stereo
    * pairs -- exactly once per field, so the true output rate IS
    * pairs x field rate (48043.6 Hz NTSC / 48076.9 Hz PAL).  Advertising
    * a flat 48000 against the corrected fps would over-deliver by ~0.09%
    * forever, draining/overfilling the frontend's audio buffer: the
    * underrun-pop class that test_audio_rate gates at 5 samples/sec.
    * Before this change, 60 x 800 and 50 x 960 were both exactly 48000 --
    * self-consistent only because both numbers were wrong together.
    *
    * 48000 remains the DAC's internal resample target (DAC_AUDIO_RATE);
    * it cancels out of the pitch math (the per-output phase step is
    * ring-samples-captured / output-pairs), so this is an advertised-value
    * change only, with no effect on emulated state or emitted samples. */
   info->timing.fps            = JaguarGetFieldRateHz();
   info->timing.sample_rate    = (double)(vjs.hardwareTypeNTSC
                                          ? (BUFNTSC / 2) : (BUFPAL / 2))
                                 * info->timing.fps;
   info->geometry.base_width   = game_width;
   info->geometry.base_height  = game_height;
   /* Hi-res: the maxima scale by the (load-time-fixed) internal
    * resolution factor; shadowHiresN is 1 when the option is off. */
   info->geometry.max_width    = TOM_MAX_VIDEO_WIDTH * shadowHiresN; /* PWIDTH=2 width of the visible window (#1191) */
   /* Must bound every height the core can emit, not the nominal active
    * display.  VDB/VDE are game-programmable, so a title can open a window
    * taller than the nominal 240 NTSC lines (yarc programs VDB=25/VDE=507 =
    * 241 lines), and TOMGetVideoModeHeight() accepts anything up to 256.
    * Advertising 240 for NTSC let the core submit frames taller than the
    * declared maximum, which some video drivers clip or drop.  The nominal
    * size is carried by base_height above; this is the allocation bound. */
   info->geometry.max_height   = 256 * shadowHiresN;
   /* Aspect ratio is 4/3 by construction (Nx changes pixel count, not
    * picture shape) unless the widescreen option (#530) overrides the
    * metadata for a cosmetic 16/9 stretch. Presentation-only: the
    * framebuffer pixels this frame emits are identical either way, only
    * how the frontend letterboxes/stretches them changes. */
   info->geometry.aspect_ratio = widescreen_enabled ? (16.0 / 9.0)
                                                     : (4.0 / 3.0);
}

void retro_set_controller_port_device(unsigned port, unsigned device)
{
   InputDevType type = INPUTDEV_PAD;
   bool teamtap      = false;

   /* Ports 2-7 are the Team Tap's extra sockets (#513).  They carry
    * nothing but standard pads and the core reads them straight from
    * input_state_cb, so there is no per-port device state for them --
    * and every array in this file is sized 2.  The guard stays. */
   if (port > 1)
      return;

   switch (device)
   {
      case RETRO_DEVICE_JAG_TEAMTAP:
         /* The pad in socket 0 is still an ordinary pad. */
         type    = INPUTDEV_PAD;
         teamtap = true;
         break;
      case RETRO_DEVICE_JAG_MOUSE_ST:
      case RETRO_DEVICE_MOUSE:  /* a plain mouse means the ST wiring */
         type = INPUTDEV_MOUSE_ST;
         break;
      case RETRO_DEVICE_JAG_MOUSE_AMIGA:
         type = INPUTDEV_MOUSE_AMIGA_ON_ST;
         break;
      case RETRO_DEVICE_JAG_MOUSE_AMIGA_AD:
         type = INPUTDEV_MOUSE_AMIGA_ADAPTER;
         break;
      case RETRO_DEVICE_JAG_ROTARY:
         type = INPUTDEV_ROTARY;
         break;
      case RETRO_DEVICE_JAG_ANALOG:
         type = INPUTDEV_ANALOG;
         break;
      case RETRO_DEVICE_JAG_DRIVING:
         type = INPUTDEV_DRIVING;
         break;
      case RETRO_DEVICE_JAG_PADDLE:
         type = INPUTDEV_PADDLE;
         break;
      case RETRO_DEVICE_JAG_6D:
         type = INPUTDEV_6D;
         break;
      /* A plain RETRO_DEVICE_ANALOG falls through to the pad on purpose
       * -- see the subclass definitions. */
      case RETRO_DEVICE_JAG_LIGHTGUN:
         type = INPUTDEV_LIGHTGUN;
         break;
      default:
         type = INPUTDEV_PAD;
         break;
   }

   /* A frontend that sets JOYPAD/NONE is releasing its claim, so the core
    * option takes over again -- IMMEDIATELY, not "on the next
    * check_variables()".  Nothing schedules one: check_variables() runs
    * from retro_load_game() and from retro_run() only behind
    * GET_VARIABLE_UPDATE.  RetroArch issues a per-port controller init
    * right after load, so forcing PAD here used to detach the mouse the
    * core option had just attached, for the whole session -- which is why
    * the feature was never seen working in a frontend. */
   port_device_frontend[port]  = type;
   port_teamtap_frontend[port] = teamtap;
   /* A Team Tap claim is as much a claim as a mouse: without it in this
    * predicate, selecting the tap from the frontend's Controls menu would
    * fall straight through to the option below and be discarded. */
   port_device_forced[port]    = (type != INPUTDEV_PAD || teamtap);

   if (!port_device_forced[port])
      type = (port == 1) ? p2_device_from_option(&teamtap)
                         : p1_device_from_option(&teamtap);

   apply_port_device((int)port, type, teamtap);
   update_option_visibility();
}

size_t retro_serialize_size(void)
{
   return STATE_SIZE;
}

bool retro_serialize(void *data, size_t size)
{
   uint8_t *buf, *start;
   size_t written;
   uint32_t magic, version, flags, reserved;
   enum retro_savestate_context ss_ctx;
   extern uint8_t jerry_ram_8[];
   extern bool lowerField;

   if (!data || size < STATE_SIZE)
      return false;

   start = (uint8_t *)data;
   buf   = start;

   /* Header */
   magic    = STATE_MAGIC;
   version  = STATE_VERSION;
   flags    = 0;
   reserved = 0;
   STATE_SAVE_VAR(buf, magic);
   STATE_SAVE_VAR(buf, version);
   STATE_SAVE_VAR(buf, flags);
   STATE_SAVE_VAR(buf, reserved);

   /* Large memory blocks */
   STATE_SAVE_BUF(buf, jaguarMainRAM, 0x200000);  /* 2 MB main RAM */
   STATE_SAVE_BUF(buf, tomRam8, 0x4000);           /* 16 KB TOM registers */

   STATE_SAVE_BUF(buf, jerry_ram_8, 0x10000);      /* 64 KB JERRY registers */

   /* Jaguar misc state */
   STATE_SAVE_VAR(buf, lowerField);

   /* Module state */
   buf += M68KStateSave(buf);
   buf += GPUStateSave(buf);
   buf += DSPStateSave(buf);
   buf += BlitterStateSave(buf);
   buf += EventStateSave(buf);
   buf += EepromStateSave(buf);
   buf += JERRYStateSave(buf);
   buf += TOMStateSave(buf);
   buf += CDROMStateSave(buf);
   buf += JoystickStateSave(buf);
   buf += MTStateSave(buf);
   buf += NVMBiosStateSave(buf);
   buf += DACStateSave(buf);
   buf += UARTStateSave(buf);

   /* v7: bus-arbiter accumulators (68K DRAM self-cost carry, refresh
    * carry, OP occupancy accumulator, 68K pending-stall deduction). */
   STATE_SAVE_VAR(buf, busArbiter.m68k_sysclk_carry);
   STATE_SAVE_VAR(buf, busArbiter.refresh_clk_carry);
   STATE_SAVE_VAR(buf, busArbiter.op_clk_accum);
   STATE_SAVE_VAR(buf, busArbiter.m68k_pending_stall);
   {
      uint32_t blitterBusy = BlitterTimingGetBusy();
      STATE_SAVE_VAR(buf, blitterBusy);
   }

   /* v8: Jaguar GameDrive chunk (bank pages + SPI engine; all-zero for
    * non-GD content). */
   buf += JGDStateSave(buf);

   /* v11: hi-res shadow-surface epoch (issue #400).  Its wrap clears
    * every cached supersampled block, which is visible in the presented
    * frame, so the wrap phase has to survive a rollback. */
   {
      uint32_t hiresEpoch = ShadowHiresGetEpoch();
      STATE_SAVE_VAR(buf, hiresEpoch);
   }

   /* v12: input-device chunk (src/jerry/inputdev.c).  The quadrature
    * accumulator and phase are machine-visible -- the phase IS what the
    * game reads at $F14000 -- so a state restored without them replays
    * different motion. */
   buf += InputDevStateSave(buf);

   /* Paddle ADC chunk (#505): the latched MUX address and the completed
    * conversion, which together decide what the next $F17C00 read
    * returns.  Trailing, so a state written before it existed reads the
    * zero fill below -- see paddle.h for why that needs no version bump. */
   buf += PaddleStateSave(buf);

   /* v13: Team Tap sockets 1-3 (#513).  What a pad behind the adapter
    * holds is machine-visible at $F14000/$F14002 the instant the title
    * selects that socket's row code, so a state without it replays
    * different input -- the same class of bug as #400 and #479.
    *
    * STRICTLY LAST, and after the paddle chunk: the paddle landed first
    * (#544) so every v12 blob develop already writes ends with it.
    * Appending here keeps those loadable; interleaving would desync the
    * blob for every state, silently. */
   buf += JoystickTeamTapStateSave(buf);

   /* v13 (extended in place, #552): negotiated wire-speedup Effective
    * value.  It is machine-affecting the instant a peer has confirmed it
    * -- it changes UARTFrameUsec(), which schedules the UART TX/RX
    * event-queue deadlines via SetCallbackTime() -- so a state saved
    * mid-negotiation must restore it, or the reload silently reverts to
    * stock timing while the option still reads "auto" and the peer (if
    * still connected) keeps running the negotiated rate: exactly the
    * DAC-registers-at-$F1A148 / hi-res-epoch class of silent determinism
    * bug this project has shipped twice before.  Config Intent is NOT
    * saved here, same as NTSC/PAL -- see uart.h.
    *
    * STRICTLY LAST, after Team Tap: same reasoning as Team Tap's own
    * comment above -- every v12 AND pre-#552 v13 blob develop has
    * written ends at the paddle or Team Tap chunk respectively, so
    * appending here (rather than interleaving) keeps all of them
    * loadable. */
   buf += UARTWireSpeedupStateSave(buf);

   /* v14: mounted-disc identity + image index (#651).  Disk control lets a
    * frontend swap the disc mid-session, so a state and the mounted disc
    * can now disagree -- which they never could before, when the disc was
    * fixed at load.  All three identity words come from accessors that
    * already exist (cdintf.h); zero when no disc is mounted.
    *
    * STRICTLY LAST, after the wire-speedup chunk: same reasoning as Team
    * Tap's comment above -- appending keeps every v12/v13 blob loadable,
    * interleaving would silently desync all of them. */
   {
      uint32_t disc_sessions = jaguar_cd_mode ? CDIntfGetNumSessions() : 0;
      uint32_t disc_tracks   = jaguar_cd_mode ? CDIntfGetNumTracks() : 0;
      uint32_t disc_sectors  = jaguar_cd_mode ? CDIntfGetDiscTotalSectors() : 0;
      uint32_t disc_index    = disk_index;

      STATE_SAVE_VAR(buf, disc_sessions);
      STATE_SAVE_VAR(buf, disc_tracks);
      STATE_SAVE_VAR(buf, disc_sectors);
      STATE_SAVE_VAR(buf, disc_index);
   }

   /* v15 (extended in place, #787): HLE CD streaming state -- the
    * in-flight CD_read the HLE BIOS delivers at drive rate, plus its
    * CD_poll bookkeeping.  Outside the blob, a rollback replayed frames
    * against a transfer that had already advanced (run-ahead divergence
    * on every HLE CD title measured mid-stream).
    *
    * STRICTLY LAST, after the disc identity: appending keeps every older
    * blob loadable, and the chunk's own magic word tells a pre-#787 v15
    * blob (zero-filled tail) from one that carries it. */
   /* Check room BEFORE writing (Kimi review on #803): the chunk is ~2.4 KB
    * and the size check below only runs after the bytes are already out. */
   if ((size_t)(buf - start) + JaguarCDHLEStateSize() > STATE_SIZE)
      return false;
   buf += JaguarCDHLEStateSave(buf);

   /* v16 (#804): real-BIOS CD path.  Two trailing chunks, each behind its
    * own magic word: the boot-stub-injected flag (jagcd_bios.c) and the
    * CD drive-timing statics (cdrom.c: FIFO refill accumulator, IRQ edge
    * detector).  Outside the blob, run-ahead replayed a real-BIOS load
    * against a flag/phase the replay had already advanced (Hover Strike,
    * warmup 400: video diverged 44 frames after the rollback).
    *
    * STRICTLY LAST, after the HLE chunk: appending keeps every v15 and
    * older blob loadable.  Room is checked BEFORE writing, as above. */
   if ((size_t)(buf - start) + JaguarCDBiosStateSize() > STATE_SIZE)
      return false;
   buf += JaguarCDBiosStateSave(buf);

   if ((size_t)(buf - start) + CDROMStateExtSize() > STATE_SIZE)
      return false;
   buf += CDROMStateExtSave(buf);

   /* v16, extended in place (#800): the sticky "blitter hung" flag -- a
    * blit hardware never finishes leaves the blitter busy until reset.
    * Its own magic ("BLH1"), STRICTLY after CDX1; room checked first. */
   if ((size_t)(buf - start) + BlitterHungStateSize() > STATE_SIZE)
      return false;
   buf += BlitterHungStateSave(buf);

   /* v17 (#783): GameDrive SD-card handles ("JGF1") -- card-relative path,
    * access and position per open file/dir.  STRICTLY after BLH1. */
   if ((size_t)(buf - start) + JGDFSStateSize() > STATE_SIZE)
      return false;
   buf += JGDFSStateSave(buf);

   /* v17, extended in place: measured DRAM timing's row and RISC-traffic
    * state ("BAM1", bus_arbiter.c).  STRICTLY after JGF1. */
   if ((size_t)(buf - start) + bus_arbiter_measured_state_size() > STATE_SIZE)
      return false;
   buf += bus_arbiter_measured_state_save(buf);

   /* v17, extended in place: JaguarRand's state ("RND1").  STRICTLY after
    * BAM1. */
   if ((size_t)(buf - start) + JaguarRandStateSize() > STATE_SIZE)
      return false;
   buf += JaguarRandStateSave(buf);

   written = (size_t)(buf - start);
   if (written > STATE_SIZE)
      return false;

   /* One-shot headroom report.  The trailing chunks in this function grow
    * every release and the only backstop is the hard fail above, so make
    * the margin visible in a log rather than assumed. */
   {
      if (!headroom_logged)
      {
         headroom_logged = true;
         LOG_INF("[state] v%u payload %lu / %lu bytes (%lu free)\n",
                 (unsigned)STATE_VERSION, (unsigned long)written,
                 (unsigned long)STATE_SIZE,
                 (unsigned long)(STATE_SIZE - written));
      }
   }

   /* Zero-fill remaining bytes for deterministic save states.  Skip
    * only for same-session run-ahead (SAME_INSTANCE / SAME_BINARY):
    * those buffers never leave the process, are never compared, and
    * serialize every frame.  Keep the memset for NORMAL (on-disk) and
    * ROLLBACK_NETPLAY -- libretro.h 5718-5730: a rollback state "will
    * almost certainly be loaded by a separate binary, device, and
    * address space" and peers may CRC-compare the blob for desync
    * detection.  Query per call: RetroArch's savestate context is not
    * session-stable (run-ahead and a user save interleave).  A frontend
    * that does not implement GET_SAVESTATE_CONTEXT leaves ss_ctx at
    * NORMAL and keeps the zero-fill. */
   if (written < STATE_SIZE)
   {
      ss_ctx = RETRO_SAVESTATE_CONTEXT_NORMAL;
      if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ss_ctx)
            && (ss_ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE
                || ss_ctx == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_BINARY)))
         memset(buf, 0, STATE_SIZE - written);
   }

   return true;
}

bool retro_unserialize(const void *data, size_t size)
{
   const uint8_t *buf;
   uint32_t magic, version, flags, reserved;
   extern uint8_t jerry_ram_8[];
   extern bool lowerField;

   /* Floor at the smallest layout any accepted version can occupy; the
    * exact floor for the declared version is enforced below, once the
    * header has been read.  A flat `size < STATE_SIZE` here would
    * reject every state written before the v9 size increase. */
   if (!data || size < STATE_SIZE_V8)
      return false;

   buf = (const uint8_t *)data;

   /* Validate header */
   STATE_LOAD_VAR(buf, magic);
   STATE_LOAD_VAR(buf, version);
   STATE_LOAD_VAR(buf, flags);
   STATE_LOAD_VAR(buf, reserved);

   /* Accept older layouts down to STATE_MIN_VERSION so a core update does
    * not invalidate the user's existing states; per-module loaders skip
    * fields the older version did not carry.  We always WRITE
    * STATE_VERSION, and states newer than we understand are refused. */
   if (magic != STATE_MAGIC
       || version < STATE_MIN_VERSION || version > STATE_VERSION)
      return false;

   if (version >= STATE_VERSION_DAC_I2S_RING && size < STATE_SIZE)
      return false;

   /* Before the first retro_run the save RAM is not unpacked yet.  Do it
    * now: the state overrides it, except for what older states lack. */
   if (save_data_needs_unpack)
   {
      save_data_needs_unpack = false;
      if (jaguarMainROMCRC32 != 0xFDF37F47)
         eeprom_unpack_save_buf();
   }

   /* Large memory blocks */
   STATE_LOAD_BUF(buf, jaguarMainRAM, 0x200000);
   STATE_LOAD_BUF(buf, tomRam8, 0x4000);

   STATE_LOAD_BUF(buf, jerry_ram_8, 0x10000);

   /* Jaguar misc state */
   STATE_LOAD_VAR(buf, lowerField);

   /* Module state */
   buf += M68KStateLoad(buf);
   buf += GPUStateLoad(buf);
   buf += DSPStateLoad(buf);
   buf += BlitterStateLoad(buf);
   buf += EventStateLoad(buf);
   buf += EepromStateLoad(buf);
   buf += JERRYStateLoad(buf);
   buf += TOMStateLoad(buf);
   buf += CDROMStateLoad(buf, version);
   buf += JoystickStateLoad(buf);
   buf += MTStateLoad(buf, version);
   if (version >= STATE_VERSION_MEMTRACK_OVERRIDE)
      buf += NVMBiosStateLoad(buf);
   else
      NVMBiosReset();
   buf += DACStateLoad(buf, version);
   if (version >= STATE_VERSION_JERRY_UART)
      buf += UARTStateLoad(buf, version);

   if (version >= STATE_VERSION_BUS_ARBITER)
   {
      STATE_LOAD_VAR(buf, busArbiter.m68k_sysclk_carry);
      STATE_LOAD_VAR(buf, busArbiter.refresh_clk_carry);
      STATE_LOAD_VAR(buf, busArbiter.op_clk_accum);
      STATE_LOAD_VAR(buf, busArbiter.m68k_pending_stall);

      if (version >= STATE_VERSION_BLITTER_TIMING)
      {
         uint32_t blitterBusy;
         STATE_LOAD_VAR(buf, blitterBusy);
         BlitterTimingSetBusy(blitterBusy);
      }
      else
         BlitterTimingSetBusy(0);
   }
   else
   {
      busArbiter.m68k_sysclk_carry = 0;
      busArbiter.refresh_clk_carry = 0;
      busArbiter.op_clk_accum = 0;
      busArbiter.m68k_pending_stall = 0;
      BlitterTimingSetBusy(0);
   }

   if (version >= STATE_VERSION_JAGGD)
      buf += JGDStateLoad(buf);
   else
      /* Pre-v8 states carry no GameDrive chunk: reset mapping (identity
       * pages, write protect, idle SPI) — the game re-installs. */
      JGDReset();

   /* v11: hi-res shadow-surface epoch (issue #400).  Applied here rather
    * than after ShadowHiresInvalidate() below only for locality — the
    * invalidate drops cache entries and deliberately leaves the epoch
    * alone, so the order of the two does not matter.  Pre-v11 states
    * carry no epoch: start from a fixed phase so an old state at least
    * replays the same way every time it is loaded. */
   if (version >= STATE_VERSION_HIRES_EPOCH)
   {
      uint32_t hiresEpoch;
      STATE_LOAD_VAR(buf, hiresEpoch);
      ShadowHiresSetEpoch(hiresEpoch);
   }
   else
      ShadowHiresSetEpoch(0);

   /* v12: input-device chunk.  Older states load with the encoders reset
    * and no button held, which is exactly what a pre-v12 core was: the
    * device type itself is option-derived and never serialized, so the
    * user's currently selected mouse stays attached either way. */
   if (version >= STATE_VERSION_INPUT_DEVICES)
      buf += InputDevStateLoad(buf);
   else
      InputDevReset();

   /* Paddle ADC chunk (#505), mirroring retro_serialize.  Guarded by the
    * same version as the input-device chunk it trails: on an older layout
    * neither is present, and the converter is reset instead.  A v12 state
    * written before this chunk existed reads the serializer's zero fill --
    * MUX 0, result 0 -- which is what PaddleReset() would have set
    * anyway. */
   if (version >= STATE_VERSION_INPUT_DEVICES)
      buf += PaddleStateLoad(buf);
   else
      PaddleReset();

   /* v13: Team Tap sockets 1-3.  Older states carry none, so the pads
    * behind the adapter come back released -- exactly what a pre-v13
    * core was.  The adapter's own presence is never serialized (it is
    * user configuration, see joystick.h), so a state saved with a tap
    * loads into whatever the current session has selected.
    *
    * Order mirrors retro_serialize exactly -- paddle, then this.  A v12
    * blob (which develop writes) stops after the paddle chunk and takes
    * the reset branch here. */
   if (version >= STATE_VERSION_TEAMTAP)
      buf += JoystickTeamTapStateLoad(buf);
   else
      JoystickTeamTapStateReset();

   /* v13 (extended in place, #552): negotiated wire-speedup Effective
    * value -- see the matching comment on the save side.  Older states
    * (including a pre-#552 v13 blob, e.g. one written between the Team
    * Tap merge and this one) carry no such field; falling back to stock
    * here is exactly what a pre-#552 core was, and jlink.c's own
    * per-frame reconciliation (JLinkNegTick) will re-derive the real
    * value within one frame regardless -- this call only avoids running
    * one frame on a stale Effective left over from whatever the session
    * was doing before the load. */
   if (version >= STATE_VERSION_TEAMTAP)
      buf += UARTWireSpeedupStateLoad(buf);
   else
      UARTSetWireSpeedupEffective(1);

   /* v14: mounted-disc identity (#651) -- see the matching save comment.
    * Refuse a state taken on a different disc rather than resuming a
    * machine whose CD state points at content that is not mounted. States
    * written before v14 carry no identity and load unchanged, exactly as
    * they did when the disc could not change mid-session. */
   if (version >= STATE_VERSION_DISK_CONTROL)
   {
      uint32_t disc_sessions, disc_tracks, disc_sectors, disc_index;

      STATE_LOAD_VAR(buf, disc_sessions);
      STATE_LOAD_VAR(buf, disc_tracks);
      STATE_LOAD_VAR(buf, disc_sectors);
      STATE_LOAD_VAR(buf, disc_index);

      if (jaguar_cd_mode
          && (disc_sessions != CDIntfGetNumSessions()
              || disc_tracks != CDIntfGetNumTracks()
              || disc_sectors != CDIntfGetDiscTotalSectors()))
      {
         LOG_ERR("[CD] refusing savestate: taken on a different disc "
                 "(state: %u sessions / %u tracks / %u sectors; mounted: "
                 "%u / %u / %u)\n",
                 (unsigned)disc_sessions, (unsigned)disc_tracks,
                 (unsigned)disc_sectors,
                 (unsigned)CDIntfGetNumSessions(),
                 (unsigned)CDIntfGetNumTracks(),
                 (unsigned)CDIntfGetDiscTotalSectors());
         return false;
      }

      if (disc_index < disk_num_images)
         disk_index = disc_index;
   }

   /* v15 (extended in place, #787): HLE CD streaming state -- see the
    * matching save comment.  Older layouts end before it; a v15 blob
    * written before #787 ends with a zero-filled tail, which the chunk's
    * magic word rejects.  Either way the in-flight transfer is dropped
    * rather than inherited from whatever this session was doing. */
   if (version >= STATE_VERSION_HLE_CD_STREAM)
      buf += JaguarCDHLEStateLoad(buf);
   else
      JaguarCDHLEStateReset();

   /* v16 (#804): real-BIOS CD chunks -- see the matching save comment.
    * v15 and older end before them.  For those the live session's values
    * are LEFT ALONE, exactly as v3.7.0 did: users save mid-game, after the
    * boot stub is in, so forcing "not injected" would re-arm the $005E40
    * GPU-magic stomp (and the $050176 re-injection) over the game's own
    * RAM -- corrupting a state that loads fine today.  A fresh core holds
    * the defaults anyway. */
   if (version >= STATE_VERSION_BIOS_CD_BOOT)
   {
      buf += JaguarCDBiosStateLoad(buf);
      buf += CDROMStateExtLoad(buf);
      /* #800: hung-blitter chunk.  A v16 blob written before it existed
       * ends in the zero-filled tail here: wrong magic -> not hung. */
      buf += BlitterHungStateLoad(buf);
   }
   else
      BlitterHungStateReset();   /* older states: not hung */

   /* v17 (#783): GameDrive SD handles.  Older states carry none, so every
    * handle closes (a missing magic does the same). */
   if (version >= STATE_VERSION_JGD_SD)
   {
      buf += JGDFSStateLoad(buf);
      /* "BAM1": a v17 blob written before it existed ends in the
       * zero-filled tail here -- wrong magic -> idle. */
      buf += bus_arbiter_measured_state_load(buf);
      /* "RND1": left alone when missing. */
      buf += JaguarRandStateLoad(buf);
   }
   else
   {
      JGDFSCloseAll();
      busArbiter.m68k_row = 0xFFFFFFFFu;
      busArbiter.risc_accum_x100 = 0;
      bus_arbiter_irq_reset();
   }

   /* tomRam8 was restored raw above; recompute the DRAM/refresh timing
    * that bus_arbiter derives from MEMCON1/MEMCON2 so it matches the
    * loaded state (dram_row_miss/rom_clocks/dram_refresh_clks from
    * MEMCON1, refrate from MEMCON2 — none of those derived fields are
    * themselves serialized, see bus_arbiter.h). */
   bus_arbiter_update_memcon(TOMGetMEMCON1());
   bus_arbiter_update_memcon2(TOMGetMEMCON2());

   JaguarApplyHLEBIOSState();

   /* The true-color shadow framebuffer is a derived cache over RAM
    * contents that were just replaced wholesale; drop every entry
    * (never serialized -- see shadowfb.h).  Ditto the hi-res shadow
    * surface: invalidation cost is per stock word, independent of N. */
   ShadowFBInvalidate();
   ShadowHiresInvalidate();

   /* The blit memo is likewise a derived cache over RAM that was just
    * replaced wholesale (never serialized). */
   BlitMemoFlush();

   /* The 68K->RISC-RAM 16-bit-port latch is deliberately not serialized
    * (see jaguar.c): dropping an unpaired low word is what hardware does.
    * But it must actually be dropped here, or a pending pre-load word
    * could commit against a partner write issued after the load. */
   M68KResetRiscWordLatch();

   /* The frontend's save RAM now holds the state's EEPROM. */
   if (jaguarMainROMCRC32 != 0xFDF37F47)
      eeprom_pack_save_buf();

   /* The bus timeline's frame in progress, waiting charges and cursors
    * are on the clock before the load: record again from the next whole
    * frame (observation only, never serialized). */
   bus_timeline_state_loaded();

   /* The deadlock report's streaks and fired latch, and a pending DSP
    * store of the bus checks, describe the run before the load (never
    * serialized).  Dropped for a user load only: run-ahead and netplay
    * rollback load a state every frame, and clearing then would keep the
    * report from ever building a 300-frame streak.  Same context query as
    * retro_serialize; a frontend without it reads as a user load. */
   {
      enum retro_savestate_context ld_ctx = RETRO_SAVESTATE_CONTEXT_NORMAL;
      if (!(environ_cb
            && environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &ld_ctx)
            && ld_ctx != RETRO_SAVESTATE_CONTEXT_NORMAL))
         CrashDetectStateLoaded();
   }

   return true;
}

/* Cheat codes — the parser and list management live in src/core/cheat.c so
 * they can be unit-tested without the rest of the emulator. Here we just
 * bind them to the Jaguar memory bus and re-apply every frame so games
 * that continuously overwrite the patched location are held to the
 * cheat value. */
static cheat_list_t cheat_list;

static void cheat_write_jaguar(uint32_t addr, uint32_t value,
                               uint8_t size, void *user)
{
   (void)user;
   switch (size)
   {
      case 1: JaguarWriteByte(addr, (uint8_t)value,  UNKNOWN); break;
      case 2: JaguarWriteWord(addr, (uint16_t)value, UNKNOWN); break;
      case 4: JaguarWriteLong(addr, value,           UNKNOWN); break;
      default:
         LOG_WRN("[Virtual Jaguar] cheat: unsupported write size %u at 0x%06X\n",
               (unsigned)size, (unsigned)(addr & 0xFFFFFFU));
         break;
   }
}

void retro_cheat_reset(void)
{
   cheat_list_reset(&cheat_list);
}

void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
   cheat_list_set(&cheat_list, index, enabled, code);
}

static void cheat_apply_all(void)
{
   cheat_list_apply(&cheat_list, cheat_write_jaguar, NULL);
}

/* Case-insensitive extension test on a path. */
static bool has_extension(const char *path, const char *ext)
{
   const char *dot;
   if (!path || !ext)
      return false;
   dot = strrchr(path, '.');
   if (!dot)
      return false;
   return strcasecmp(dot + 1, ext) == 0;
}

/* CRC32s of known-good 256 KB CD BIOS dumps.  The developer BIOS has
 * $FFFFFFFF at the $404 run-address slot, so it can only be recognized
 * by checksum -- a header check alone always rejects it. */
#define CD_BIOS_CRC_RETAIL 0x687068D5u
#define CD_BIOS_CRC_DEV    0x55A0669Cu

/* Path of the external BIOS file the last successful try_load_*() accepted,
 * for the VJ_EVT_BIOS_STAGED event.  Overwritten on every success, read only
 * straight after one, so it needs no reset. */
static char last_bios_path[4096];

/* Tell an answering frontend (the standalone app) which BIOS image the core
 * is about to run, and where it came from.  One never-taken branch under
 * RetroArch.  src: VJ_BIOS_SRC_*; name: file path or built-in image name. */
static void bios_staged_event(unsigned role, const uint8_t *img,
                              unsigned len, unsigned src, const char *name)
{
   if (!VJExtActive())
      return;
   VJExtEmit(VJ_EVT_BIOS_STAGED, role,
             (unsigned)crc32_calcCheckSum((unsigned char *)img, len),
             src, 0, name);
}

/* Try to load a 256 KB CD BIOS image from the given path.
 * Returns true on success and sets cd_bios_loaded_externally.
 * A file that exists but fails validation bumps *rejected so the
 * caller's final warning can distinguish "no file" from "bad file". */
static bool try_load_cd_bios_file(const char *path, int *rejected)
{
   RFILE   *f;
   int64_t  size;
   uint32_t run_addr;
   uint32_t crc;

   f = rfopen(path, "rb");
   if (!f)
      return false;

   rfseek(f, 0, SEEK_END);
   size = rftell(f);
   rfseek(f, 0, SEEK_SET);

   if (size != 0x40000)
   {
      LOG_DBG("[CD-BIOS]   wrong size (%lld, need 262144): %s\n",
              (long long)size, path);
      rfclose(f);
      (*rejected)++;
      return false;
   }

   if (rfread(external_cd_bios, 1, 0x40000, f) != 0x40000)
   {
      LOG_DBG("[CD-BIOS]   short read (need 262144): %s\n", path);
      rfclose(f);
      (*rejected)++;
      return false;
   }
   rfclose(f);
   snprintf(last_bios_path, sizeof(last_bios_path), "%s", path);

   /* Known dumps are accepted by checksum, no header check needed. */
   crc = (uint32_t)crc32_calcCheckSum(external_cd_bios, 0x40000);
   if (crc == CD_BIOS_CRC_RETAIL)
   {
      LOG_INF("[CD-BIOS] using external %s (recognized retail CD BIOS, crc32=%08X)\n",
              path, (unsigned)crc);
      cd_bios_loaded_externally = true;
      return true;
   }
   if (crc == CD_BIOS_CRC_DEV)
   {
      LOG_INF("[CD-BIOS] using external %s (recognized developer CD BIOS, crc32=%08X)\n",
              path, (unsigned)crc);
      cd_bios_loaded_externally = true;
      return true;
   }

   /* Unknown checksum: fall back to the header sanity check so genuine
    * revisions/regions we don't have CRCs for still load. */
   run_addr = ((uint32_t)external_cd_bios[0x404] << 24)
            | ((uint32_t)external_cd_bios[0x405] << 16)
            | ((uint32_t)external_cd_bios[0x406] <<  8)
            |  (uint32_t)external_cd_bios[0x407];

   if (run_addr < 0x800000 || run_addr > 0x840000)
   {
      LOG_DBG("[CD-BIOS]   bad run addr $%08X (crc32=%08X): %s\n",
              (unsigned)run_addr, (unsigned)crc, path);
      (*rejected)++;
      return false;
   }

   LOG_WRN("[CD-BIOS] %s is an unrecognized CD BIOS revision "
           "(crc32=%08X, plausible run=$%06X) -- accepting it, but if boot "
           "black-screens right after this line, this file is the prime "
           "suspect: verify it is a genuine Jaguar CD BIOS dump\n",
           path, (unsigned)crc, (unsigned)run_addr);
   LOG_INF("[CD-BIOS] using external %s (run=$%06X)\n",
           path, (unsigned)run_addr);
   cd_bios_loaded_externally = true;
   return true;
}

/* Search common CD BIOS filenames in the system directory (and a handful
 * of well-known sub-directories used by Provenance/RetroArch front-ends). */
static bool load_external_cd_bios(void)
{
   /* Filenames conventionally used for each 'CD BIOS Type', plus generic
    * names that could hold either image.  The name drives the SEARCH ORDER
    * only; the contents are validated by try_load_cd_bios_file(), which
    * checksums the image and logs which revision it actually is.  So a
    * mislabelled file is still loaded (its name only decided when it was
    * tried), but the log names the real revision rather than the label.
    *
    * The selected type's names are searched FIRST.  The previous code used
    * one flat list with the retail names ahead of the developer ones, so a
    * user with both files installed always got retail no matter what the
    * option said. */
   static const char *retail_names[] = {
      "[BIOS] Atari Jaguar CD (World).j64",
      "[BIOS] Atari Jaguar CD (World).rom",
      "[BIOS] Atari Jaguar CD (World).bin",
      NULL
   };
   static const char *dev_names[] = {
      "[BIOS] Atari Jaguar Developer CD (World).j64",
      "[BIOS] Atari Jaguar Developer CD (World).rom",
      "[BIOS] Atari Jaguar Developer CD (World).bin",
      NULL
   };
   static const char *generic_names[] = {
      "jaguarcd_bios.bin",
      "jagcd_bios.bin",
      "jaguarcd.bin",
      "jagcd.bin",
      "Jaguar CD BIOS.rom",
      "Jaguar CD BIOS.bin",
      NULL
   };
   const char **name_groups[3];
   static const char *sub_dirs[] = {
      "",
      "Atari - Jaguar",
      "Atari - Jaguar CD",
      "jaguar",
      "jaguarcd",
      NULL
   };
   const char *system_dir = NULL;
   int s, i, g;
   int rejected = 0;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir)
       || !system_dir)
   {
      LOG_WRN("[CD-BIOS] No system directory available\n");
      return false;
   }

   /* Selected type first, generic names second, the other type last (a
    * lone file of the "wrong" type still beats falling back to embedded —
    * the user put it there on purpose). */
   if (vjs.cdBiosType == CDBIOS_DEV)
   {
      name_groups[0] = dev_names;
      name_groups[2] = retail_names;
   }
   else
   {
      name_groups[0] = retail_names;
      name_groups[2] = dev_names;
   }
   name_groups[1] = generic_names;

   LOG_INF("[CD-BIOS] Searching for CD BIOS in: %s (preferring %s)\n",
           system_dir, (vjs.cdBiosType == CDBIOS_DEV) ? "developer" : "retail");

   for (g = 0; g < 3; g++)
   {
      for (s = 0; sub_dirs[s]; s++)
      {
         for (i = 0; name_groups[g][i]; i++)
         {
            char path[4096];
            if (sub_dirs[s][0])
               snprintf(path, sizeof(path), "%s/%s/%s",
                        system_dir, sub_dirs[s], name_groups[g][i]);
            else
               snprintf(path, sizeof(path), "%s/%s",
                        system_dir, name_groups[g][i]);

            if (try_load_cd_bios_file(path, &rejected))
               return true;
         }
      }
   }

   if (rejected > 0)
      LOG_WRN("[CD-BIOS] no usable CD BIOS in %s: %d candidate file(s) "
              "rejected (size or header); using embedded BIOS\n",
              system_dir, rejected);
   else
      LOG_WRN("[CD-BIOS] CD BIOS not found in %s\n", system_dir);
   return false;
}

/* Stage the CD BIOS for the real-BIOS boot path.  Order:
 *   1. the file an answering frontend names (VJ_ENV_GET_BIOS_PATH) -- the
 *      standalone app's "use this BIOS"; validated like any external file;
 *   2. an external ROM file from the system directory (users may carry a
 *      different BIOS revision);
 *   3. an embedded CD BIOS, so real-BIOS boot works with zero files.  Which
 *      embedded image is used follows the 'CD BIOS Type' option: retail
 *      (default) or the developer BIOS, which skips some of the retail
 *      BIOS's disc checks.
 *
 * Under RetroArch step 1 does not exist.  An external file always wins over
 * the embedded images -- it is the user explicitly supplying a revision, so
 * the type selection does not override it. */
static void stage_cd_bios(void)
{
   char fpath[4096];
   int  rejected = 0;

   if (VJExtBiosPath(VJ_BIOS_CD, fpath, sizeof(fpath)))
   {
      if (try_load_cd_bios_file(fpath, &rejected))
      {
         bios_staged_event(VJ_BIOS_CD, external_cd_bios, 0x40000,
                           VJ_BIOS_SRC_FRONTEND, fpath);
         return;
      }
      LOG_WRN("[CD-BIOS] the frontend-selected CD BIOS %s is unusable "
              "(missing, not exactly 262144 bytes, or not a CD BIOS); "
              "searching the system directory instead\n", fpath);
      VJExtEmit(VJ_EVT_BIOS_REJECTED, VJ_BIOS_CD, 0, 0, 0, fpath);
   }

   if (load_external_cd_bios())
   {
      bios_staged_event(VJ_BIOS_CD, external_cd_bios, 0x40000,
                        VJ_BIOS_SRC_SYSTEM, last_bios_path);
      return;
   }

   if (vjs.cdBiosType == CDBIOS_DEV)
   {
      memcpy(external_cd_bios, jaguarDevCDBootROM, 0x40000);
      cd_bios_loaded_externally = true;
      LOG_INF("[CD-BIOS] using embedded developer CD BIOS\n");
      bios_staged_event(VJ_BIOS_CD, external_cd_bios, 0x40000,
                        VJ_BIOS_SRC_BUILTIN, "developer CD BIOS");
      return;
   }

   memcpy(external_cd_bios, jaguarCDBootROM, 0x40000);
   cd_bios_loaded_externally = true;
   LOG_INF("[CD-BIOS] using embedded retail CD BIOS\n");
   bios_staged_event(VJ_BIOS_CD, external_cd_bios, 0x40000,
                     VJ_BIOS_SRC_BUILTIN, "retail CD BIOS");
}

static void cart_bios_type_from_path(const char *path)
{
   const char *base;
   const char *slash;
   const char *bslash;
   size_t n;

   if (!path || !path[0])
      return;
   slash = strrchr(path, '/');
   bslash = strrchr(path, '\\');
   if (bslash && (!slash || bslash > slash))
      slash = bslash;
   base = slash ? slash + 1 : path;
   n = strlen(base);
   if (n == 6 && (base[0] == 'v' || base[0] == 'V') &&
         (base[1] == 'j' || base[1] == 'J'))
      vjs.biosType = BT_K_SERIES;
   else if (n >= 7 && base[n - 6] == '_' &&
         (base[n - 5] == 'M' || base[n - 5] == 'm'))
      vjs.biosType = BT_M_SERIES;
   else if (n >= 7 && base[n - 6] == '_' &&
         (base[n - 5] == 'K' || base[n - 5] == 'k'))
      vjs.biosType = BT_K_SERIES;
}

static void apply_cart_bios_autodetect(const struct retro_game_info *info)
{
   struct retro_variable var;
   const char *def;

   if (!info)
      return;
   /* info->data is guaranteed for cart content: retro_get_system_info
    * sets need_fullpath=false, and CD content -- the only path-loaded
    * class (CONTENT_INFO_OVERRIDE) -- takes the is_cd_content branch and
    * never reaches here (test_memory_map asserts both).  The NULL check
    * is defensive against non-compliant frontends only.
    *
    * The BIOS enable is forced even over an explicit user 'HLE' setting:
    * a GPU-only/jagcrypt cart has no 68K program at $802000 for HLE to
    * start, so honouring 'HLE' would be a guaranteed black screen.  The
    * K/M *type* hint below, by contrast, does defer to user/titledb
    * values. */
   if (info->data && info->size > 0 &&
         JaguarCartNeedsBIOS((const uint8_t *)info->data,
            (uint32_t)info->size))
   {
      vjs.useJaguarBIOS = true;
      /* Filename K/M hint only when bios_type is still at its registered
       * default (or unset). User-set and titledb values already applied
       * via check_variables() / get_variable_pertitle() win. */
      var.key = "virtualjaguar_bios_type";
      var.value = NULL;
      def = core_option_default(var.key);
      if (!get_variable_pertitle(&var) || !var.value ||
            !def || strcmp(var.value, def) == 0)
         cart_bios_type_from_path(info->path);
      LOG_INF("[BOOT] GPU-only cart -- real boot ROM enabled (jagcrypt)\n");
      /* budboot verifies a boot block's signature at most; it never runs
       * the decrypted GPU program, and that program is the whole cart
       * here.  Only an Atari boot ROM can start one. */
      if (vjs.biosType == BT_OPEN)
      {
         vjs.biosType = BT_K_SERIES;
         LOG_WRN("[BOOT] the open boot ROM (budboot) cannot start a "
                 "GPU-only cart -- using Series K for this cart\n");
      }
   }

   /* budboot enters the cartridge through the long at $800404 and does not
    * check it.  A raw image that starts at $800000, an erased header and
    * an Alpine image have no start address there, so budboot would jump
    * into unmapped space and park.  Series K halts on the raw layout too
    * (it rejects the cart); the HLE path is the one that starts these (the
    * loader picks $800000 or $802000 for it), so use it for this cart. */
   if (vjs.useJaguarBIOS && vjs.biosType == BT_OPEN &&
         info->data && info->size > 0 &&
         !JaguarCartHasEntryVector((const uint8_t *)info->data,
            (uint32_t)info->size))
   {
      vjs.useJaguarBIOS = false;
      LOG_WRN("[BOOT] this cart has no start address at $800404 for the "
              "open boot ROM (budboot) to jump through -- using HLE for "
              "this cart\n");
   }
}

/* Try to load a 128 KB cart boot ROM image from the given path directly
 * into the boot ROM window at $E00000.  Returns true on success.  Any
 * checksum is accepted -- unlike the CD BIOS loader, a custom cart boot
 * ROM has no header sanity check to fall back on, and "load whatever the
 * user pointed us at" is the whole point of the 'Custom' option.  The
 * identification is purely informational (logged), never a gate. */
static bool try_load_cart_boot_rom_file(const char *path)
{
   RFILE   *f;
   int64_t  size;
   uint32_t crc;
   const char *name;

   f = rfopen(path, "rb");
   if (!f)
      return false;

   rfseek(f, 0, SEEK_END);
   size = rftell(f);
   rfseek(f, 0, SEEK_SET);

   if (size != 0x20000)
   {
      LOG_DBG("[BOOT]   wrong size (%lld, need 131072): %s\n",
              (long long)size, path);
      rfclose(f);
      return false;
   }

   if (rfread(jagMemSpace + 0xE00000, 1, 0x20000, f) != 0x20000)
   {
      LOG_DBG("[BOOT]   short read (need 131072): %s\n", path);
      rfclose(f);
      return false;
   }
   rfclose(f);

   name = BIOSDBIdentify(jagMemSpace + 0xE00000, 0x20000, &crc);
   if (name == BIOSDB_UNKNOWN_NAME)
      LOG_WRN("[BOOT] %s is an unrecognized cart boot ROM image "
              "(crc %08x) -- loading anyway, custom images are the point\n",
              path, (unsigned)crc);
   LOG_INF("[BOOT] external cart boot ROM %s: %s (crc %08x)\n",
           path, name, (unsigned)crc);
   snprintf(last_bios_path, sizeof(last_bios_path), "%s", path);
   return true;
}

/* Search common cart boot ROM filenames in the system directory (and a
 * handful of well-known sub-directories), for 'Cart BIOS Type' = Custom.
 * Mirrors load_external_cd_bios()'s sub-directory list minus the
 * CD-specific entries.  Filename priority is the outer loop -- a
 * jagboot.rom several sub-directories down still beats a boot0.rom in the
 * system directory root, because the filename is the user's explicit
 * signal of which image they mean for us to use. */
static bool load_external_cart_boot_rom(void)
{
   static const char *names[] = {
      "jagboot.rom",
      "boot.rom",
      "boot0.rom",
      "[BIOS] Atari Jaguar (World).j64",
      "[BIOS] Atari Jaguar Stubulator '94 (World).j64",
      "[BIOS] Atari Jaguar Stubulator '93 (World).j64",
      NULL
   };
   static const char *sub_dirs[] = {
      "",
      "Atari - Jaguar",
      "jaguar",
      NULL
   };
   const char *system_dir = NULL;
   int i, s;

   if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir)
       || !system_dir)
   {
      LOG_WRN("[BOOT] No system directory available for custom cart boot ROM search\n");
      return false;
   }

   for (i = 0; names[i]; i++)
   {
      for (s = 0; sub_dirs[s]; s++)
      {
         char path[4096];
         if (sub_dirs[s][0])
            snprintf(path, sizeof(path), "%s/%s/%s",
                     system_dir, sub_dirs[s], names[i]);
         else
            snprintf(path, sizeof(path), "%s/%s", system_dir, names[i]);

         if (try_load_cart_boot_rom_file(path))
            return true;
      }
   }

   return false;
}

static void stage_cart_boot_rom(void)
{
   const uint8_t *src;
   const char *system_dir;
   RFILE *f;
   char path[4096];

   /* A file the frontend named (VJ_ENV_GET_BIOS_PATH) beats everything below,
    * 'Cart BIOS Type' included: it is an explicit pick of one image.  It only
    * matters when the boot ROM actually runs (BIOS (Cartridges) = Real, a
    * GPU-only cart, or a no-content boot), but staging it is harmless when
    * it does not.  Anything but exactly 128 KB is refused and we carry on. */
   if (VJExtBiosPath(VJ_BIOS_CART_BOOT, path, sizeof(path)))
   {
      if (try_load_cart_boot_rom_file(path))
      {
         bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000, 0x20000,
                           VJ_BIOS_SRC_FRONTEND, path);
         return;
      }
      LOG_WRN("[BOOT] the frontend-selected cart boot ROM %s is unusable "
              "(missing or not exactly 131072 bytes); using the usual "
              "search instead\n", path);
      VJExtEmit(VJ_EVT_BIOS_REJECTED, VJ_BIOS_CART_BOOT, 0, 0, 0, path);
   }

   if (vjs.biosType == BT_CUSTOM)
   {
      if (load_external_cart_boot_rom())
      {
         bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000, 0x20000,
                           VJ_BIOS_SRC_SYSTEM, last_bios_path);
         return;
      }

      LOG_WRN("[BOOT] Custom cart boot ROM selected but no usable file "
              "found -- falling back to embedded Series K\n");
      memcpy(jagMemSpace + 0xE00000, jaguarBootROM, 0x20000);
      LOG_INF("[BOOT] cart boot ROM: Series K (fallback)\n");
      bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000, 0x20000,
                        VJ_BIOS_SRC_BUILTIN, "Series K boot ROM");
      return;
   }

   if (vjs.biosType == BT_OPEN)
   {
      BudbootStage(jagMemSpace + 0xE00000);
      LOG_INF("[BOOT] cart boot ROM: Open (budboot)\n");
      bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000, 0x20000,
                        VJ_BIOS_SRC_BUILTIN, "budboot open boot ROM");
      return;
   }

   src = (vjs.biosType == BT_M_SERIES) ? jaguarBootROM_M : jaguarBootROM;
   system_dir = NULL;
   f = NULL;

   if (vjs.biosType == BT_M_SERIES &&
         environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) &&
         system_dir)
   {
      snprintf(path, sizeof(path), "%s/jagboot_m.rom", system_dir);
      f = rfopen(path, "rb");
      if (f)
      {
         if (rfread(jagMemSpace + 0xE00000, 1, 0x20000, f) == 0x20000)
         {
            rfclose(f);
            LOG_INF("[BOOT] using external Model-M boot ROM %s\n", path);
            bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000,
                              0x20000, VJ_BIOS_SRC_SYSTEM, path);
            return;
         }
         rfclose(f);
      }
   }

   memcpy(jagMemSpace + 0xE00000, src, 0x20000);
   LOG_INF("[BOOT] cart boot ROM: %s\n",
         (vjs.biosType == BT_M_SERIES) ? "Model M" : "Series K");
   bios_staged_event(VJ_BIOS_CART_BOOT, jagMemSpace + 0xE00000, 0x20000,
                     VJ_BIOS_SRC_BUILTIN,
                     (vjs.biosType == BT_M_SERIES) ? "Model M boot ROM"
                                                   : "Series K boot ROM");
}

/* Fill the entire framebuffer allocation with opaque black.
 *
 * TOM only writes the rows of the presented frame that fall inside its
 * visible window, and the border-fill path in TOMExecHalfline writes
 * `tomWidth` pixels -- which is 0 until the game programs a TOM video
 * register ($F00028-$F0004F).  Until then, any presented row above VDB gets
 * no pixels written at all, so whatever this buffer holds is what the
 * frontend displays.  It has to be a defined value, and opaque black is the
 * correct one: it is both what a display shows with no signal and what the
 * border colour resolves to in that window (TOMReset zeroes BORD1/BORD2, and
 * any write that makes them non-zero also makes tomWidth non-zero, so the
 * border path is live by then).
 *
 * Fill the entire allocation rather than videoWidth * videoHeight: the
 * geometry can grow to a wider stride later (320x240 -> 326x240), and rows
 * re-laid-out at the larger pitch reach past the smaller region.  Covering
 * all of it keeps every presentable pixel defined and the X byte consistent
 * no matter which geometry is in force.
 *
 * Both retro_load_game and retro_reset go through here: a reset re-enters
 * exactly the same window (TOMReset puts tomWidth back to 0), so the two
 * must agree on the value. */
static void video_buffer_blank(void)
{
   int i;

   if (!videoBuffer)
      return;

   for (i = 0; i < video_buffer_alloc_pixels; ++i)
      videoBuffer[i] = 0xFF000000;
}

typedef enum
{
   DISC_BOOT_OK = 0,
   DISC_BOOT_OPEN_FAILED,       /* CDIntfOpenImage refused the image */
   DISC_BOOT_NO_BIOS_FOR_AUDIO  /* audio disc, real CD BIOS unavailable */
} disc_boot_status;

/* Defined below, next to retro_load_game: the disk-control insert path
 * and the load path share it (#651). */
static disc_boot_status open_disc_and_resolve_boot(const char *path);

/* Per-title DB key for a disc (issue #747): CRC32 of its boot stub.
 * Probes the image on its own -- open, extract, close -- so it can run
 * BEFORE the option reads on the load path (check_variables() and the
 * internal-resolution latch both precede open_disc_and_resolve_boot()),
 * giving disc rows the same reach as cart rows.  The close leaves CDIntf
 * exactly as an unopened drive; open_disc_and_resolve_boot() reopens.
 * No image or no extractable stub (audio-only, damaged CDI V2 rip) is
 * simply "no key".  The CRC is logged either way so a row author can take
 * the key straight from the RetroArch log. */
static void titledb_probe_disc(const char *path)
{
   static uint8_t stub[600 * 1024];   /* same bound as jagcd_hle.c */
   uint32_t load_addr = 0, length = 0, crc = 0;

   if (path && path[0] && CDIntfOpenImage(path))
   {
      if (CDIntfExtractBootStub(stub, sizeof(stub), &load_addr, &length)
          && length > 0)
         crc = (uint32_t)crc32_calcCheckSum(stub, (unsigned int)length);
      CDIntfCloseImage();
      CDIntfClearLastReadVirtualPregap();
   }

   TitleDBSetDisc(crc);
   if (crc == 0)
      LOG_INF("[titledb] disc has no extractable boot stub -- no per-title "
              "key\n");
   else if (TitleDBTitleName())
      LOG_INF("[titledb] disc boot stub CRC32 $%08X: %s\n",
              (unsigned)crc, TitleDBTitleName());
   else
      LOG_INF("[titledb] disc boot stub CRC32 $%08X: no per-title entry\n",
              (unsigned)crc);
}

/* ---------------------------------------------------------------------
 * Disk control callbacks (#651)
 *
 * The emulated CD unit has no tray: src/cd/ models no disc-present line
 * and no "medium not present" error, so eject is a frontend-level FLAG
 * and the mounted image stays readable until an insert replaces it.
 * Documented limitation -- nothing but the frontend can reach the window
 * between an eject and the next insert.
 * ------------------------------------------------------------------ */

static bool disk_get_eject_state(void)
{
   return disk_ejected;
}

static unsigned disk_get_image_index(void)
{
   return disk_index;
}

static unsigned disk_get_num_images(void)
{
   return disk_num_images;
}

/* Closing the tray is the only disk-control entry point that touches the
 * emulated machine.  It re-runs boot resolution against the newly selected
 * disc and dispatches the resolved strategy, because the boot strategy is
 * DERIVED FROM THE DISC (session count decides HLE vs real BIOS) and
 * retro_reset() re-resolves nothing.
 *
 * This is a restart, not a continuous swap: real hardware would have the
 * running CD BIOS notice a new disc, which depends on disc-presence
 * polling we have not verified.  Documented in the user-facing CD notes.
 *
 * A failed insert must leave no partial-mount state, so bootConfig and
 * jaguar_cd_mode are snapshotted and restored, and the previously mounted
 * image is reopened on a best-effort basis -- CDIntfOpenImage() closes the
 * current image before parsing the new one, so by the time an open fails
 * the old disc is already gone from the drive. */
static bool disk_set_eject_state(bool ejected)
{
   struct BootConfig saved_boot;
   char              saved_path[sizeof(cd_image_path)];
   bool              saved_cd_mode;
   disc_boot_status  st;

   if (ejected)
   {
      /* Eject is a FLAG: src/cd/ models no tray and no disc-present line,
       * so the mounted image stays readable until an insert replaces it. */
      disk_ejected = true;
      return true;
   }

   if (!disk_ejected)
      return true;                    /* already closed -- nothing to do */

   if (disk_num_images == 0 || disk_image_path[disk_index][0] == '\0')
   {
      LOG_WRN("[CD] disk control: nothing to insert (image list is "
              "empty)\n");
      return false;
   }

   saved_boot    = bootConfig;
   saved_cd_mode = jaguar_cd_mode;
   memcpy(saved_path, cd_image_path, sizeof(saved_path));

   /* Per-title DB (#747): key the new disc, then re-read the options so a
    * disc row (cd_boot_mode above all) reaches the boot resolution below.
    * Nothing else re-runs check_variables() on an insert.  Load-latched
    * options keep their load-time value, exactly as for a user change. */
   titledb_probe_disc(disk_image_path[disk_index]);
   check_variables();

   st = open_disc_and_resolve_boot(disk_image_path[disk_index]);

   /* NOT a bare JaguarReset(): bios_boot() copies the CD BIOS to $800000
    * and sets jaguarRunAddress from $800404 before resetting, so a plain
    * reset would restart the PREVIOUS program.  NULL is safe here -- both
    * CD strategies ignore info (hle_strategy_boot does `(void)info;`);
    * only cart_boot reads it, and cart is never resolved on this path.
    *
    * A damaged rip reaches HERE, not the branch above: the image parses
    * and resolves fine, and it is the boot itself that fails (several CDI
    * V2 rips in circulation are missing their boot header entirely).  So
    * both failures share one restore -- an early version restored only on
    * the resolve failure and left a half-configured machine behind on the
    * far more likely one. */
   if (st != DISC_BOOT_OK
       || !bootConfig.strategy
       || !bootConfig.strategy->boot(NULL))
   {
      if (st == DISC_BOOT_OPEN_FAILED)
         LOG_ERR("[CD] disk control: insert failed -- image could not be "
                 "opened\n");
      else if (st == DISC_BOOT_NO_BIOS_FOR_AUDIO)
         LOG_ERR("[CD] disk control: insert failed -- audio disc needs the "
                 "real CD BIOS and it is unavailable\n");
      else
         LOG_ERR("[CD] disk control: insert failed -- the boot strategy "
                 "refused this disc (a damaged rip will do this)\n");

      bootConfig     = saved_boot;
      jaguar_cd_mode = saved_cd_mode;
      memcpy(cd_image_path, saved_path, sizeof(cd_image_path));
      /* Back to the previous disc's per-title row (#747), before the
       * reopen below -- the probe closes the image it opens. */
      titledb_probe_disc(cd_image_path[0] != '\0' ? cd_image_path : NULL);
      check_variables();
      if (cd_image_path[0] != '\0' && !CDIntfOpenImage(cd_image_path))
         LOG_ERR("[CD] disk control: could not reopen the previous disc "
                 "either -- the drive is now empty\n");

      LOG_WRN("[CD] disk control: tray stays open, previous disc "
              "restored\n");
      return false;                   /* disk_ejected stays true */
   }

   /* The boot just reset RAM, which wipes the Memory Track NVM BIOS module
    * (the '_NVM' cookie + dispatcher stub) that no-content load installed.
    * retro_load_game and retro_reset reinstall it after their boot for the
    * same reason; without this, a game started by an insert sees the Memory
    * Track cart but no NVM BIOS behind it, so the saves #810 exposes would
    * never be written (#810). */
   NVMBiosReset();
   if (jaguarMemTrackInserted)
      NVMBiosInstall();

   LOG_INF("[CD] disk control: inserted '%s', booting via '%s'\n",
           cd_image_path,
           bootConfig.strategy->name ? bootConfig.strategy->name : "?");
   disk_ejected = false;
   return true;
}

/* Routed through the eject/insert pair so there is exactly one way to
 * mount a disc, not two that can drift apart. */
static bool disk_set_image_index(unsigned index)
{
   if (index >= disk_num_images)
      return false;

   if (!disk_ejected)
   {
      disk_index = index;
      return disk_set_eject_state(true) && disk_set_eject_state(false);
   }

   disk_index = index;
   return true;
}

static bool disk_replace_image_index(unsigned index,
                                     const struct retro_game_info *info)
{
   unsigned i;

   if (index >= disk_num_images)
      return false;

   if (!info || !info->path)
   {
      /* Removing an entry: shuffle the tail down so the list stays dense
       * (the frontend addresses images by position). */
      for (i = index; i + 1 < disk_num_images; i++)
         memcpy(disk_image_path[i], disk_image_path[i + 1],
                sizeof(disk_image_path[i]));
      disk_num_images--;
      if (disk_num_images > 0 && disk_index >= disk_num_images)
         disk_index = disk_num_images - 1;
      else if (disk_num_images == 0)
         disk_index = 0;
      return true;
   }

   strncpy(disk_image_path[index], info->path,
           sizeof(disk_image_path[index]) - 1);
   disk_image_path[index][sizeof(disk_image_path[index]) - 1] = '\0';
   return true;
}

static bool disk_add_image_index(void)
{
   if (disk_num_images >= DISK_MAX_IMAGES)
   {
      LOG_WRN("[CD] disk control: image list full (%u), refusing add\n",
              (unsigned)DISK_MAX_IMAGES);
      return false;
   }
   disk_image_path[disk_num_images][0] = '\0';
   disk_num_images++;
   return true;
}

static bool disk_set_initial_image(unsigned index, const char *path)
{
   /* Recorded and applied when the list is first populated.  Effectively
    * inert today -- it exists because the frontend only restores a
    * last-used disk index when set_initial_image AND get_image_path are
    * both implemented. */
   (void)path;
   disk_initial_index = index;
   return true;
}

static bool disk_get_image_path(unsigned index, char *path, size_t len)
{
   if (index >= disk_num_images || !path || len == 0)
      return false;
   strncpy(path, disk_image_path[index], len - 1);
   path[len - 1] = '\0';
   return true;
}

static bool disk_get_image_label(unsigned index, char *label, size_t len)
{
   const char *base;

   if (index >= disk_num_images || !label || len == 0)
      return false;
   base = strrchr(disk_image_path[index], '/');
   base = base ? base + 1 : disk_image_path[index];
   strncpy(label, base, len - 1);
   label[len - 1] = '\0';
   return true;
}

/* Registered from retro_load_game UNCONDITIONALLY, including the
 * info == NULL no-content path -- that is the case the whole feature
 * exists for (#646 gave the core no-content boot; without disk control a
 * frontend has no way to hand it a disc afterwards).
 *
 * The callback structs are static because the frontend keeps the pointer
 * it is given long after this call returns. */
static void register_disk_control(void)
{
   static struct retro_disk_control_ext_callback ext;
   static struct retro_disk_control_callback     legacy;
   unsigned version = 0;

   ext.set_eject_state     = disk_set_eject_state;
   ext.get_eject_state     = disk_get_eject_state;
   ext.get_image_index     = disk_get_image_index;
   ext.set_image_index     = disk_set_image_index;
   ext.get_num_images      = disk_get_num_images;
   ext.replace_image_index = disk_replace_image_index;
   ext.add_image_index     = disk_add_image_index;
   ext.set_initial_image   = disk_set_initial_image;
   ext.get_image_path      = disk_get_image_path;
   ext.get_image_label     = disk_get_image_label;

   if (environ_cb(RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION,
                  &version)
       && version >= 1
       && environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE, &ext))
   {
      LOG_INF("[CD] disk control: ext interface v%u registered\n", version);
      return;
   }

   legacy.set_eject_state     = disk_set_eject_state;
   legacy.get_eject_state     = disk_get_eject_state;
   legacy.get_image_index     = disk_get_image_index;
   legacy.set_image_index     = disk_set_image_index;
   legacy.get_num_images      = disk_get_num_images;
   legacy.replace_image_index = disk_replace_image_index;
   legacy.add_image_index     = disk_add_image_index;

   if (environ_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &legacy))
      LOG_INF("[CD] disk control: legacy interface registered "
              "(no ext support)\n");
   else
      LOG_WRN("[CD] disk control: frontend accepted neither interface -- "
              "inserting a disc after launch will not be possible\n");
}

/* Open a disc image and derive the boot configuration FROM THAT DISC.
 *
 * Shared by retro_load_game() and the disk-control insert path (#651).
 * Both must pick the boot strategy from the mounted disc, and
 * retro_reset() is a bare JaguarReset() -- it re-resolves nothing, so an
 * insert that only reset would run against the PREVIOUS disc's boot
 * config, silently, and look like it had worked.
 *
 * Allocates nothing and frees nothing.  The two callers have opposite
 * cleanup policies -- load tears the whole session down and returns
 * false, insert must leave the running machine untouched and merely
 * report the failure to the frontend -- so cleanup stays with them. */
static disc_boot_status open_disc_and_resolve_boot(const char *path)
{
   uint32_t effective_cd_boot_mode;

   jaguar_cd_mode         = true;
   /* Hardware has the Memory Track cart plugged in alongside the CD unit
    * (user-selectable; some titles behave differently with one present). */
   jaguarMemTrackInserted = opt_memory_track;
   strncpy(cd_image_path, path, sizeof(cd_image_path) - 1);
   cd_image_path[sizeof(cd_image_path) - 1] = '\0';
   effective_cd_boot_mode = vjs.cdBootMode;

   LOG_INF("[CD] Opening disc image: %s\n", cd_image_path);
   if (!CDIntfOpenImage(cd_image_path))
   {
      LOG_ERR("[CD] CDIntfOpenImage failed for: %s\n", cd_image_path);
      return DISC_BOOT_OPEN_FAILED;
   }
   LOG_INF("[CD] Disc image opened OK\n");

   /* Audio-only (Red Book) disc: exactly one session, versus the two
    * sessions (game data in session 2) every Jaguar CD data disc has.
    * All Jaguar CD tracks are typed AUDIO in CUE sheets regardless of
    * actual content, so session count -- not track type -- is the correct
    * discriminator; see the comment on CDIntfIsSession2Sector() in
    * src/cd/cdintf.c.  HLE synthesizes its boot stub from session-2 game
    * data, which an audio-only disc has none of by construction, so HLE
    * can never produce a boot for this content.  The retail CD BIOS's own
    * player front-end handles audio discs natively (Virtual Light
    * Machine, issues #291/#300/#325).  Force the real-BIOS path for THIS
    * disc only -- the global 'CD Boot Mode' option (and its HLE-only 'CD
    * Read Speed' knob) stay untouched for every other disc, including the
    * known-damaged CDI rips, which still fail the same clear way they
    * always have: their CDI container header declares numSessions=2
    * regardless of the corruption in their session-2 boot data, so this
    * check never sees them. */
   if (CDIntfGetNumSessions() == 1)
   {
      LOG_INF("[CD] Audio-only disc detected (1 session) -- forcing "
              "real CD BIOS boot path regardless of CD Boot Mode "
              "setting\n");
      effective_cd_boot_mode = CDBOOT_BIOS;
   }

   if (effective_cd_boot_mode != CDBOOT_HLE)
      stage_cd_bios();

   ResolveBootConfig(&bootConfig, jaguar_cd_mode, cd_bios_loaded_externally,
                     effective_cd_boot_mode, vjs.useJaguarBIOS);
   vjs.useJaguarBIOS = bootConfig.showBootROM;

   /* Defensive check for the audio-only override above: stage_cd_bios()
    * always has an embedded CD BIOS to fall back to, so this should be
    * unreachable in practice -- but if some future change to BIOS staging
    * ever leaves it unsatisfied, fail loudly here rather than silently
    * falling through to an HLE boot that is guaranteed to fail anyway (no
    * session-2 game data to synthesize a stub from). */
   if (CDIntfGetNumSessions() == 1
       && bootConfig.strategy != &cd_boot_strategy_bios)
   {
      LOG_ERR("[CD] Audio-only disc requires the real CD BIOS boot path "
              "and it could not be staged -- refusing this disc rather "
              "than attempting an HLE boot that cannot succeed\n");
      CDIntfCloseImage();
      return DISC_BOOT_NO_BIOS_FOR_AUDIO;
   }

   return DISC_BOOT_OK;
}

bool retro_load_game(const struct retro_game_info *info)
{
   enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
   bool is_cd_content;
   /* Effective boot-mode fed to ResolveBootConfig() below -- normally just
    * vjs.cdBootMode, but forced to CDBOOT_BIOS for an audio-only disc
    * (issue #657).  Kept separate from vjs.cdBootMode itself so the
    * override never touches the persisted option value: the next CD
    * loaded in this frontend session still gets whatever the user
    * actually configured. */

   struct retro_input_descriptor desc[] = {
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,  "D-Pad Left" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,    "D-Pad Up" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,  "D-Pad Down" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,     "B" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,     "A" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,     "Numpad 0" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,     "C" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,     "Numpad 1" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,    "Numpad 3" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,    "Numpad 5" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,     "Numpad 2" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,    "Numpad 4" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,    "Numpad 6" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Pause" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Option" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X,  "Left Analog X" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y,  "Left Analog Y" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Right Analog X" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Right Analog Y" },

      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,  "D-Pad Left" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,    "D-Pad Up" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,  "D-Pad Down" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,     "B" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,     "A" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,     "Numpad 0" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,     "C" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,     "Numpad 1" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,    "Numpad 3" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,    "Numpad 5" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,     "Numpad 2" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,    "Numpad 4" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,    "Numpad 6" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Pause" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Option" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X,  "Left Analog X" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y,  "Left Analog Y" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Right Analog X" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Right Analog Y" },

      /* Team Tap sockets (#513), frontend ports 3-8.  Joypad only: the
       * adapter carries standard controllers, and the analog rows above
       * exist for the bank-switching device, which cannot be reached
       * through a tap.  Labels match teamtap_map[] exactly -- the fixed
       * default layout, since the per-port remap options are socket-0
       * only (see teamtap_map). */
#define JAG_TAP_DESC(p) \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,   "D-Pad Left" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,     "D-Pad Up" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,   "D-Pad Down" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT,  "D-Pad Right" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,      "B" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,      "A" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,      "Numpad 0" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,      "C" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L,      "Numpad 1" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2,     "Numpad 3" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3,     "Numpad 5" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R,      "Numpad 2" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2,     "Numpad 4" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,     "Numpad 6" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Pause" }, \
      { p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START,  "Option" }

      JAG_TAP_DESC(2),
      JAG_TAP_DESC(3),
      JAG_TAP_DESC(4),
      JAG_TAP_DESC(5),
      JAG_TAP_DESC(6),
      JAG_TAP_DESC(7),
#undef JAG_TAP_DESC

      { 0 },
   };

   /* info == NULL is a no-content boot (RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME,
    * issue #646): the bare console, no cartridge.  Handled by threading the
    * NULL through every info-dependent branch below (is_cd_content is
    * unconditionally false; apply_cart_bios_autodetect() already NULL-checks
    * info on its own) rather than an early return. */
   is_cd_content = info && info->path && (has_extension(info->path, "cue")
                                  || has_extension(info->path, "cdi")
                                  || has_extension(info->path, "chd")
                                  || has_extension(info->path, "iso"));

   /* A load that failed after the bus profiler started never reaches
    * retro_unload_game(): close that run so this one starts clean. */
   bus_timeline_shutdown();
   bus_profile_shutdown();
   hotspot_shutdown();
   instr_trace_shutdown();   /* same, and frame 1 is this load's first */
   bus_trace_shutdown();
   perf_advisor_shutdown();

   environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);

   /* Report that save states are deterministic (no quirks).
    * This enables run-ahead and netplay in RetroArch. */
   {
      uint64_t serialization_quirks = 0;
      environ_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &serialization_quirks);
   }

   if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt))
   {
      //fprintf(stderr, "Pixel format XRGB8888 not supported by platform, cannot use.\n");
      return false;
   }

   /* Feed the per-title DB the loaded content so option reads below (and in
    * check_variables()) can match by CRC (issue #368). On a frontend that
    * honours the env-65 content-info override set up in retro_set_environment,
    * CD content (.cue/.cdi/.chd) arrives here with info->data == NULL -- it is
    * path-loaded, not read into memory -- so the info->data guard below
    * already excludes it. On a frontend without env 65, CD content instead
    * arrives with info->data holding the whole disc image; the explicit
    * !is_cd_content guard covers that fallback so the CRC is never computed
    * over disc bytes either way. v1 only covers cartridge CRCs, and hashing
    * a disc image would find nothing this table knows about while risking a
    * collision handing a CD title some cartridge's per-title overrides. */
   if (info && info->data && !is_cd_content)
   {
      TitleDBSetContent((const uint8_t *)info->data, info->size);
      /* A patched ROM (RetroArch soft patching, or a pre-patched dump)
       * hashes differently from its retail base, so it matches no row and
       * silently loses that title's enhancement defaults.  Say so (#409). */
      if (!TitleDBTitleName())
         LOG_INF("[titledb] no per-title entry for CRC32 $%08X -- patched or "
                 "unlisted content; enhancement defaults not applied (see "
                 "docs/rom-patches.md)\n", (unsigned)TitleDBContentCRC());
   }
   else
   {
      TitleDBSetContent(NULL, 0);
      /* Disc rows (#747) are keyed by boot-stub CRC, never by hashing the
       * image -- see titledb_probe_disc(). */
      if (is_cd_content)
         titledb_probe_disc(info->path);
   }

   /* Texture dump (#369): dumps land under the system directory, keyed
    * by the content CRC the DB just latched.  The path is set here once
    * so a mid-session enable via check_variables() has somewhere to
    * write without needing environ_cb of its own. */
   {
      const char *texdump_sys_dir = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &texdump_sys_dir)
          && texdump_sys_dir)
         TexDumpSetBasePath(texdump_sys_dir);
      else
         TexDumpSetBasePath(NULL);
      /* Texture replacement (#369 deliverable 2): same base, packs read
       * from <system dir>/vj_texpacks/<CRC32>/.  ContentLoaded probes
       * availability (option visibility) and performs the one-off pack
       * load if the option was already on; a loaded pack then forces
       * the shadow framebuffer it presents through. */
      TexReplaceSetBasePath(texdump_sys_dir);
      TexReplaceContentLoaded();
      if (texReplaceEnabled)
         ShadowFBSetEnabled(1);
   }

   /* GameDrive SD card root (#783): <save dir>/jaggd-sd, falling back to
    * the system directory.  Created lazily on first use.  A frontend that
    * bypasses libretro.c (Provenance) calls JGDFSSetRoot itself. */
   {
      const char *sd_base = NULL;
      char sd_root[1024];
      if (!(environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &sd_base)
            && sd_base && sd_base[0]))
      {
         sd_base = NULL;
         if (!(environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sd_base)
               && sd_base && sd_base[0]))
            sd_base = NULL;
      }
      if (sd_base
          && strlcpy(sd_root, sd_base, sizeof(sd_root)) < sizeof(sd_root)
          && strlcat(sd_root, "/jaggd-sd", sizeof(sd_root)) < sizeof(sd_root))
         JGDFSSetRoot(sd_root);
      else
         JGDFSSetRoot(NULL);
   }

   /* Raw gate read (never through get_variable_pertitle()) so the hires
    * read just below -- which runs before check_variables() -- is already
    * gated correctly even on a frontend that hasn't called
    * check_variables() yet. */
   {
      struct retro_variable gate_var;
      gate_var.key = "virtualjaguar_pertitle_defaults";
      gate_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &gate_var) && gate_var.value)
         pertitle_enabled = (strcmp(gate_var.value, "disabled") != 0);
      else
         pertitle_enabled = true;
   }

   /* Enhancement profile (P9): per-load state reset, then a raw read for
    * the same reason the gate above is raw -- the hires latch below runs
    * before check_variables() and already consults the profile. */
   enhancement_profile_reset();
   enhancement_profile_read();
   /* Option explanations (#841): this load observes its own presets. */
   explain_reset(0);

   /* Enhancement-hook gate (issue #370), latched HERE and nowhere else.
    * Read raw for the same reason the gate above is: otherwise a DB row
    * could carry {"virtualjaguar_enhancement_hooks","enabled"} in its own
    * pairs[] and defeat "off by default" for its own title.  Defaults to
    * disabled, including on a frontend that does not answer the query, so
    * headless callers and tests get stock behaviour unless they ask.
    * check_variables() only compares-and-logs; it must never re-latch, or a
    * mid-session toggle would change what a later read sees. */
   {
      struct retro_variable hook_var;
      hook_var.key = "virtualjaguar_enhancement_hooks";
      hook_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &hook_var) && hook_var.value)
         TitleHookSetEnabled(strcmp(hook_var.value, "enabled") == 0);
      else
         TitleHookSetEnabled(0);
      hook_restart_notice_logged = 0;

      /* User-supplied hooks (#637): <system_dir>/vj_hooks.txt, the same
       * shape and location as vj_netlink.txt.  Path only -- the file is
       * read inside TitleHookApplyROM(), AFTER this gate, so a file can
       * never switch on its own gate (the reason the gate above is read
       * raw).  No system directory means no user hooks, which is the
       * normal headless case. */
      {
         const char *sysdir = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sysdir)
             && sysdir && *sysdir)
         {
            char hookpath[1024];
            snprintf(hookpath, sizeof(hookpath), "%s/vj_hooks.txt", sysdir);
            TitleHookSetUserFilePath(hookpath);
         }
         else
            TitleHookSetUserFilePath(NULL);
      }
   }

   /* GDB remote debug stub (issue #652): same raw-read reasoning as the
    * enhancement-hook gate immediately above -- a developer-facing
    * "Restart" gate must not be settable by a per-title DB row. */
   gdb_stub_reset();
   {
      struct retro_variable gdb_var;
      struct retro_variable port_var;
      struct retro_variable wait_var;
      struct retro_variable timeout_var;
      int halt_timeout_seconds = 0;

      /* Bind scope (issue #652).  Latched ONCE here, alongside the gate
       * and for the same raw-read reason: a per-title DB row must never
       * be able to widen the debug socket beyond loopback.  Anything but
       * an explicit "lan" resolves to loopback inside
       * GDBSockSetBindMode(), so an absent or garbled value fails
       * closed. */
      {
         struct retro_variable bind_var;
         bind_var.key   = "virtualjaguar_gdb_bind";
         bind_var.value = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &bind_var)
             && bind_var.value && !strcmp(bind_var.value, "lan"))
            GDBSockSetBindMode(GDB_BIND_LAN);
         else
            GDBSockSetBindMode(GDB_BIND_LOOPBACK);
      }

      gdb_var.key   = "virtualjaguar_gdb_stub";
      gdb_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &gdb_var) && gdb_var.value)
         gdb_stub_enabled = (strcmp(gdb_var.value, "enabled") == 0);

      port_var.key   = "virtualjaguar_gdb_port";
      port_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &port_var) && port_var.value)
      {
         /* The core-options UI only ever offers the four listed ports, so
          * this only matters for a hand-edited config. atoi() on garbage
          * returns 0, which GDBSockOpen() would take as "ask the OS for an
          * ephemeral port" while the banner below kept reporting the
          * bogus requested number -- reject it instead and keep the
          * documented default. */
         int parsed_port = atoi(port_var.value);
         if (parsed_port > 0 && parsed_port <= 65535)
            gdb_stub_port = parsed_port;
      }

      /* virtualjaguar_gdb_wait: halt at the very first 68K instruction so
       * a developer can attach before anything has run -- see the design
       * doc's note that debugging a boot-time fault is impossible if the
       * machine has already run past it. Read here (not latched
       * separately) since it only matters once, at this same load. */
      wait_var.key   = "virtualjaguar_gdb_wait";
      wait_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &wait_var) && wait_var.value)
         gdb_stub_wait_at_boot = (strcmp(wait_var.value, "enabled") == 0);

      /* virtualjaguar_gdb_halt_timeout: "off" (0) by default -- silently
       * resuming a debugged machine is worse than a freeze for this
       * audience, per the design doc. */
      timeout_var.key   = "virtualjaguar_gdb_halt_timeout";
      timeout_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &timeout_var) && timeout_var.value
            && strcmp(timeout_var.value, "off") != 0)
      {
         int parsed_timeout = atoi(timeout_var.value);
         if (parsed_timeout > 3600)
            parsed_timeout = 3600;   /* free-form value: one hour is plenty */
         if (parsed_timeout > 0)
            halt_timeout_seconds = parsed_timeout;
      }

      if (gdb_stub_enabled)
      {
         if (GDBSockOpen(gdb_stub_port) == 0)
         {
            char gdb_msg_text[160];  /* both warnings fit in LAN mode */

            gdb_stub_socket_open = true;
            GDBTargetOpen();
            GDBTargetSetHaltTimeout(halt_timeout_seconds);
            if (gdb_stub_wait_at_boot)
               GDBTargetArmWaitAtBoot();

            {
               /* Say WHICH address, never a hardcoded 127.0.0.1 -- the
                * bind scope is now a user choice, and a banner that lies
                * about it is worse than no banner. */
               int lan = (GDBSockGetBindMode() == GDB_BIND_LAN);
               const char *host = lan ? "0.0.0.0" : "127.0.0.1";

               /* The freeze warning applies in BOTH modes -- binding
                * scope changes who can reach the stub, not what a halt
                * does to the frontend. An earlier revision dropped it
                * from the LAN banner, which made the banner say less
                * exactly when more is at stake. */
               snprintf(gdb_msg_text, sizeof(gdb_msg_text),
                        "GDB stub listening on %s:%d%s -- halts freeze this "
                        "frontend", host, gdb_stub_port,
                        lan ? " OPEN TO YOUR NETWORK;" : "");
               gdb_stub_show_banner(gdb_msg_text);

               if (lan)
                  /* WRN, not INF: this is the one configuration where an
                   * unattended core is remotely controllable, and the RSP
                   * protocol has no authentication.  It must be visible in
                   * a log someone skims. */
                  LOG_WRN("[GDB] stub listening on %s:%d -- REACHABLE FROM "
                          "YOUR LOCAL NETWORK. The GDB protocol has no "
                          "authentication: anyone who can reach this port "
                          "can read/write emulated memory and control "
                          "execution. Public (non-private) peers are refused. "
                          "Set GDB Stub: Network Binding back to 'loopback' "
                          "when you are done.%s%s\n",
                          host, gdb_stub_port,
                          gdb_stub_wait_at_boot ? " (halting at boot)" : "",
                          halt_timeout_seconds > 0
                             ? " (halt-timeout armed)" : "");
               else
                  LOG_INF("[GDB] stub listening on %s:%d%s%s\n", host,
                          gdb_stub_port,
                          gdb_stub_wait_at_boot ? " (halting at boot)" : "",
                          halt_timeout_seconds > 0
                             ? " (halt-timeout armed)" : "");
            }
         }
         else
         {
            /* Bind failure (port in use, a second core instance under
             * run-ahead, or no BSD sockets on this target) is logged once
             * and the stub stays disabled for this session -- it must
             * never fail content load. */
            gdb_stub_enabled = false;
            LOG_WRN("[GDB] stub enabled but failed to open port %d -- "
                    "disabled for this session\n", gdb_stub_port);
         }
      }
   }

   /* Known-bad (#464) warning latch: a fresh load starts with none warned,
    * even in-process on a platform that cannot dlclose (iOS). */
   titledb_reset_negative_warnings();
   /* Compounding-settings (#595) warning latch: same reasoning, same reset. */
   perf_conflict_reset();
   /* Widescreen (#530/#605): clear BEFORE the check_variables() below, so
    * this load latches its own aspect rather than inheriting the previous
    * title's on a core that was never dlclosed. */
   widescreen_reset();

   /* Internal resolution (hi-res Stage 1, see shadowfb.h): read ONCE at
    * content load -- SET_GEOMETRY cannot grow past the advertised maximum,
    * so N is fixed for the session and mid-game option changes only apply
    * on restart (design section 7.1). */
   {
      struct retro_variable hires_var;
      int hires_n = 1;
      int hires_raw_2x = 0;
      /* Raw read first, so a DB-substituted 2x is distinguishable from a
       * user-set one: the enhancement-profile 'auto' runtime demotion may
       * only ever drop the DB's 2x, never the user's (P9). */
      hires_var.key = "virtualjaguar_internal_resolution";
      hires_var.value = NULL;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &hires_var)
          && hires_var.value && strcmp(hires_var.value, "2x") == 0)
         hires_raw_2x = 1;
      hires_var.value = NULL;
      if (get_variable_pertitle(&hires_var)
          && hires_var.value && strcmp(hires_var.value, "2x") == 0)
         hires_n = 2;
      hires_from_titledb = (hires_n == 2 && !hires_raw_2x);
      ShadowHiresSetN(hires_n);
      hires_restart_notice_logged = 0;
   }

   videoWidth           = 320;
   videoHeight          = 240;
   video_buffer_alloc_pixels =
      VIDEO_BUFFER_PIXELS * shadowHiresN * shadowHiresN;
   videoBuffer  = (uint32_t *)calloc(sizeof(uint32_t), video_buffer_alloc_pixels);
   if (!videoBuffer && shadowHiresN > 1)
   {
      /* Nx framebuffer allocation failed: log and run at 1x (scope
       * fence: allocation failure -> log + run at 1x). */
      LOG_WRN("[HIRES] %dx framebuffer allocation failed; running at 1x\n",
              shadowHiresN);
      ShadowHiresShutdown();
      video_buffer_alloc_pixels = VIDEO_BUFFER_PIXELS;
      videoBuffer = (uint32_t *)calloc(sizeof(uint32_t), video_buffer_alloc_pixels);
   }
   sampleBuffer = (uint16_t *)malloc(BUFMAX * sizeof(uint16_t));

   if (!videoBuffer || !sampleBuffer)
   {
      free(videoBuffer);
      free(sampleBuffer);
      videoBuffer = NULL;
      sampleBuffer = NULL;
      TitleDBSetContent(NULL, 0);
      return false;
   }
   memset(sampleBuffer, 0, BUFMAX * sizeof(uint16_t));

   game_width           = 320 * shadowHiresN;
   game_height          = 240 * shadowHiresN;

   // Emulate BIOS
   vjs.hardwareTypeNTSC = true;
   vjs.useJaguarBIOS    = false;
   vjs.biosType         = BT_K_SERIES;
   vjs.cdBiosType       = CDBIOS_RETAIL;
   vjs.cdBootMode       = CDBOOT_HLE;
   vjs.cdReadSpeed      = CDSPEED_2X;

   check_variables();

   /* Always identify the exact build in the frontend log: version, short
    * git rev (+"-dirty" for uncommitted trees), and timestamp for DEBUG
    * builds.  Answers "which binary is this?" in every bug report and
    * stops test runs against a stale core from going unnoticed. */
   LOG_INF("[Virtual Jaguar] build: %s\n", CORE_VERSION);

   /* Register EEPROM dirty callback so the save buffer stays in sync.
    * Memory Track latches a dirty flag instead -- packing 128 KB per
    * AT29C010 byte write is the F2 amplification. */
   eeprom_dirty_cb = eeprom_pack_save_buf;
   mt_dirty_cb     = mt_mark_save_dirty;

   /* Disk control (#651): register before the content branch, so it is
    * registered on the no-content path too -- that is the case the
    * feature exists for. */
   register_disk_control();

   /* Detect CD content (CUE/CDI/CHD/ISO) and pick a boot strategy from the
    * disc itself.  The CD branch lives in open_disc_and_resolve_boot() so
    * the disk-control insert path (#651) can re-run exactly the same
    * sequence; the cart and no-content branches keep their own
    * ResolveBootConfig() calls, which is why this is a restructure and not
    * a lift of a contiguous block. */
   jaguar_cd_mode            = false;
   jaguarMemTrackInserted    = false;
   cd_image_path[0]          = '\0';
   cd_bios_loaded_externally = false;

   if (is_cd_content)
   {
      disc_boot_status st = open_disc_and_resolve_boot(info->path);

      if (st != DISC_BOOT_OK)
      {
         free(videoBuffer);
         videoBuffer = NULL;
         free(sampleBuffer);
         sampleBuffer = NULL;
         TitleDBSetContent(NULL, 0);
         bus_timeline_shutdown();
         bus_profile_shutdown();
         hotspot_shutdown();
         instr_trace_shutdown();
         bus_trace_shutdown();
         perf_advisor_shutdown();
         return false;
      }
   }
   else if (!info)
   {
      /* No-content boot (issue #646, corrected for #726): come up in the
       * CD BIOS, not on an empty cart slot.
       *
       * cd_boot_strategy_none models a bare console -- the boot ROM running
       * against a zeroed cart window.  That is authentic for a Jaguar with
       * no CD unit attached, but it is a dead end for the feature this path
       * exists to serve: the CD BIOS is what offers "insert a disc", and it
       * is mapped as a cartridge at $800000, so nothing reachable from the
       * empty-slot screen can ever get to it.  Booting bare in order to
       * insert a disc afterwards -- the whole point of #646 plus disk
       * control (#651) -- was therefore unreachable, which is what #726
       * reported as "red logo, and you cannot boot into CD".
       *
       * ResolveBootConfig() is still not usable here (it only knows about
       * cart/CD content), so this mirrors its CDBOOT_BIOS arm by hand:
       * showBootROM is forced on because the real CD BIOS path requires it.
       *
       * Neither call below can fail for want of a file.  stage_cd_bios()
       * prefers an external ROM from the system directory and otherwise
       * copies an embedded image, and bios_boot() needs no disc -- it
       * memcpys the staged BIOS, takes the run address from $800404 and
       * resets -- so the BIOS comes up on its own insert-disc screen with
       * zero files present. */
      if (VJExtBootTarget() == VJ_BOOT_CART_BOOT_ROM)
      {
         /* An answering frontend (the standalone app's "Boot" on a cart boot
          * ROM) asked for the other no-content boot: the cartridge boot ROM
          * against an empty slot -- cd_boot_strategy_none, the pre-#726
          * behaviour.  The boot ROM shows its animation and then sits, like a
          * Jaguar with nothing in the slot.  No CD unit, so no Memory Track
          * (it plugs into the CD unit) and jaguar_cd_mode stays false.
          * Nothing here runs under RetroArch: it never answers HELLO. */
         vjs.useJaguarBIOS          = true;
         bootConfig.isCDGame        = false;
         bootConfig.showBootROM     = true;
         bootConfig.cdBiosAvailable = false;
         bootConfig.strategy        = &cd_boot_strategy_none;
         LOG_INF("[BOOT] no-content boot: cartridge boot ROM, empty slot "
                 "(frontend request)\n");
      }
      else
      {
         stage_cd_bios();

         /* The CD unit is attached -- that is WHY the BIOS is running -- so
          * this is CD mode with nothing in the tray, not cartridge mode.
          * Both flags mirror open_disc_and_resolve_boot(); only the disc is
          * missing.  Without them a machine sitting in the CD BIOS gets the
          * options menu inverted against it (update_option_visibility() keys
          * both gates off jaguar_cd_mode, so CD Boot Mode / CD BIOS Type
          * would be HIDDEN and the cartridge-BIOS option shown), and the
          * Memory Track cart -- which plugs into the CD unit and is present
          * whether or not a disc is -- would stay absent until the first
          * insert.  Safe with no disc: the three disc-identity accessors
          * return zero when nothing is mounted (see the savestate chunk),
          * and the MT save-buffer paths only touch mtMem. */
         jaguar_cd_mode             = true;
         jaguarMemTrackInserted     = opt_memory_track;

         vjs.useJaguarBIOS          = true;
         bootConfig.isCDGame        = false;
         bootConfig.showBootROM     = true;
         bootConfig.cdBiosAvailable = true;
         bootConfig.strategy        = &cd_boot_strategy_bios;
      }
   }
   else
   {
      apply_cart_bios_autodetect(info);
      ResolveBootConfig(&bootConfig, jaguar_cd_mode,
                        cd_bios_loaded_externally, vjs.cdBootMode,
                        vjs.useJaguarBIOS);
      vjs.useJaguarBIOS = bootConfig.showBootROM;
   }

   /* check_variables() ran above, before bootConfig existed, so the blit
    * memo could not tell cartridge from CD content then.  Re-apply the
    * requested mode now that it can: BlitMemoSetMode() forces CD content
    * back to OFF, which keeps blitMemoMode zero and short-circuits the
    * write hooks instead of charging CD titles for a memo that can never
    * hit. */
   BlitMemoSetMode(blit_memo_requested);

   /* Now that every input to the idle-skip gate is resolved, report a
    * combination that silently cancels the biggest speed lever (#595).
    * check_variables() skipped this on the load path for exactly this
    * reason; the latch keeps later option reads from repeating it. */
   perf_warn_idle_skip_suppressed();

   /* Widescreen (#605): the check_variables() above latched this load's
    * aspect, and the frontend queries retro_get_system_av_info() after
    * retro_load_game() returns -- so it already has the right geometry.
    * Leaving the flag armed made the first retro_run() fire a
    * value-identical SET_GEOMETRY on the very frame that submits the
    * first video_cb, which is the frontend-reallocates-and-drops-a-frame
    * case the geometry-change comment in retro_run() warns about.  Only
    * a genuine mid-session toggle should notify. */
   widescreen_geometry_pending = false;

   /* The disc image (if any) is already open at this point -- see the
    * CDIntfOpenImage() call above, moved ahead of ResolveBootConfig() for
    * issue #657.  It still ran before JaguarInit(), just earlier than
    * before, so CDROMInit -> CDIntfInit -> CDIntfIsImageLoaded below
    * still sees the disc and haveCDGoodness is still set correctly. */

   JaguarInit();                                             // set up hardware
   CrashDetectReset();                                       // zero per-game watchdog state
   /* budboot starts cartridges and nothing else: it has no CD start, and
    * with an empty slot it would jump through a blank cartridge header.
    * The Atari boot ROM stays in charge of both. */
   if (vjs.biosType == BT_OPEN && (!info || jaguar_cd_mode))
   {
      vjs.biosType = BT_K_SERIES;
      LOG_INF("[BOOT] the open boot ROM (budboot) only starts cartridges "
              "-- using Series K here\n");
   }
   stage_cart_boot_rom();

   JaguarSetScreenPitch(videoWidth * shadowHiresN);
   JaguarSetScreenBuffer(videoBuffer);

   /* Seed the framebuffer.  See video_buffer_blank() for why opaque black
    * and why the whole allocation. */
   video_buffer_blank();

   /* Dispatch through the selected boot strategy (cart / HLE / real BIOS).
    * The cart strategy handles the existing JaguarLoadFile + JaguarReset
    * flow; the CD strategies handle their own boot sequencing. */
   if (!bootConfig.strategy || !bootConfig.strategy->boot(info))
   {
      LOG_ERR("[Virtual Jaguar] unsupported or invalid content format\n");
      if (jaguar_cd_mode)
         CDIntfCloseImage();
      JaguarDone();
      free(videoBuffer);
      videoBuffer = NULL;
      free(sampleBuffer);
      sampleBuffer = NULL;
      TitleDBSetContent(NULL, 0);
      bus_timeline_shutdown();
      bus_profile_shutdown();
      hotspot_shutdown();
      instr_trace_shutdown();
      bus_trace_shutdown();
      perf_advisor_shutdown();
      return false;
   }

   /* For RAM-loaded executables (.abs/.cof/JagServer), JaguarReset()
    * randomizes RAM and destroys the loaded program.  The cart and CD
    * boot strategies handle their own JaguarReset() ordering internally
    * so the post-boot state is preserved.  We only need to do an extra
    * reset+reload here for the RAM-loaded path. */
   if (info && !jaguarCartInserted && !jaguar_cd_mode)
   {
      JaguarReset();
      if (!JaguarLoadFile((uint8_t*)info->data, info->size))
      {
         LOG_ERR("[Virtual Jaguar] failed to reload RAM-loaded content\n");
         JaguarDone();
         free(videoBuffer);
         videoBuffer = NULL;
         free(sampleBuffer);
         sampleBuffer = NULL;
         TitleDBSetContent(NULL, 0);
         bus_timeline_shutdown();
         bus_profile_shutdown();
         hotspot_shutdown();
         instr_trace_shutdown();
         bus_trace_shutdown();
         perf_advisor_shutdown();
         return false;
      }
   }

   /* Per-title enhancement hooks (issue #370): the single trigger.  Both
    * boot strategies have finished (JaguarLoadFile + JaguarReset for the
    * cart path), so the cart window is populated and nothing later
    * rewrites it.  Gated off by default; refuses on anything but a
    * cartridge, and refuses any hook whose expect[] bytes are not present.
    * Cart ROM is not serialized and JaguarReset() never touches it, so
    * this never needs re-applying -- not after retro_reset(), not after
    * unserialize. */
   if (TitleHookApplyROM() > 0)
      JaguarMirrorCart();   /* the repeats of a 1/2/4 MB cart carry the patch (#851) */

   /* Advertise the Jaguar memory map so frontends (RetroArch, etc.) can
    * resolve emulated addresses to host buffers. Required for rcheevos.
    *
    * rcheevos defines one logical system-RAM region for RC_CONSOLE_ATARI_JAGUAR:
    * $000000-$1FFFFF (see rcheevos consoleinfo). RetroAchievements addresses for
    * Jaguar are authored in that space. GPU-style paths mirror 2 MiB within
    * $000000-$7FFFFF in JaguarReadByte, but M68K direct access in this core is
    * only linear $000000-$1FFFFF without those mirrors (m68k_read_memory_*). */
   {
      static struct retro_memory_descriptor descs[1];
      static struct retro_memory_map memmap;

      memset(descs, 0, sizeof(descs));
      descs[0].flags     = RETRO_MEMDESC_SYSTEM_RAM | RETRO_MEMDESC_BIGENDIAN;
      descs[0].ptr       = jaguarMainRAM;
      descs[0].start     = 0x000000;
      descs[0].len       = 0x200000;
      descs[0].addrspace = "RAM";

      memmap.descriptors     = descs;
      memmap.num_descriptors = 1;
      environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &memmap);
   }

   /* The frontend will load .srm data into our save buffer (returned by
    * retro_get_memory_data) after this function returns but before the
    * first retro_run(). We unpack it on the first frame. */
   save_data_needs_unpack = true;

   /* Content type is now known — refresh which options apply to it. */
   content_loaded = true;
   no_game_active = (info == NULL);
   update_option_visibility();
   /* The app's debug interface may peek/poke from here on. */
   VJDebugSetLoaded(1);

   /* Every option is resolved (and blit-memo can finally tell cart from
    * CD): tell the player which settings the core chose for them (#841). */
   explain_update();

   /* Memory Track NVM BIOS module: on hardware the CD BIOS boot installs
    * it in RAM before the game runs; do the same after the boot strategy
    * has set RAM up. */
   NVMBiosReset();
   if (jaguarMemTrackInserted)
      NVMBiosInstall();

   return true;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
   (void)game_type;
   (void)info;
   (void)num_info;
   return false;
}

void retro_unload_game(void)
{
   retro_cheat_reset();
   CDIntfCloseImage();
   jaguar_cd_mode    = false;
   jaguarMemTrackInserted = false;
   cd_image_path[0]  = '\0';
   memset(disk_image_path, 0, sizeof(disk_image_path));
   disk_num_images    = 0;
   disk_index         = 0;
   disk_initial_index = 0;
   disk_ejected       = false;
   /* Content type is unknown again — restore the full option list. */
   content_loaded    = false;
   no_game_active    = false;
   update_option_visibility();
   /* Close the bus profile: writes its summary and closes the file. */
   bus_timeline_shutdown();
   bus_profile_shutdown();
   hotspot_shutdown();
   instr_trace_shutdown();
   bus_trace_shutdown();
   perf_advisor_shutdown();
   JaguarDone();

#ifdef VJ_TRACE
   /* Next title's frame 1 must be ring/field-CSV frame 1, not a
    * continuation of this session's count (see vjt_frame's decl). */
   vjt_frame = 0;
#endif

   if (videoBuffer)
      free(videoBuffer);
   videoBuffer = NULL;
   if (sampleBuffer)
      free(sampleBuffer);
   sampleBuffer = NULL;

   /* Reset all module state so a subsequent retro_load_game in the same
    * process (iOS cannot dlclose cores) starts clean. */
   videoWidth = 0;
   videoHeight = 0;
   game_width = 0;
   game_height = 0;

   /* Hi-res: N is per-load; drop the shadow surface so the next load
    * re-reads the option from scratch (see shadowfb.h). */
   ShadowHiresShutdown();
   /* Texture dump (#369): dumps are keyed by content CRC, so a title
    * boundary closes the manifest and logs the session summary; the
    * next load's check_variables() re-enables (and re-allocates) if the
    * option is still on. */
   TexDumpShutdown();
   /* Texture replacement (#369): packs are per-CRC too -- free the map
    * and log the session summary; the next load's check_variables() +
    * TexReplaceContentLoaded() reload if the option is still on. */
   TexReplaceShutdown();
   /* Voice chat (#485): close mic and clear host-side buffers. */
   voicechat_close_mic();
   VoiceChatReset();
   JLinkNPSetVoiceWant(0);
   vj_voice_want = 0;
   vj_voice_monitor = 0;
   vj_mic_unavailable_logged = 0;
   vj_mic_read_fail_logged = 0;
   vj_mic_query_ms = 0;
   vj_voice_np_state_logged = -1;
   vj_voice_tx_logged = 0;
   video_buffer_alloc_pixels = VIDEO_BUFFER_PIXELS;
   hires_restart_notice_logged = 0;

   /* The next option read must not see the previous title's CRC/match. */
   TitleDBSetContent(NULL, 0);
   /* Same for the hook gate and any test-installed hook array: the next
    * load re-latches the gate from the option (iOS cannot dlclose cores,
    * so statics must be reset here, not left to process teardown). */
   TitleHookSetEnabled(0);
   TitleDBSetHooksForTest(NULL, 0);
   hook_restart_notice_logged = 0;
   /* GDB stub (#652): close the listener/client and disarm every
    * breakpoint/watchpoint/step (GDBTargetClose(), src/debug/
    * gdbtarget.c) so a stale socket -- or worse, an armed breakpoint at
    * an address that means nothing in the next title -- never lingers
    * into the next load. Re-latch the gate from the next load's option
    * instead of carrying this session's state forward. */
   VJDebugReset();   /* drop an attached app host, the OP snapshot and the blit log */
   GDBSockClose();
   GDBTargetClose();
   gdb_stub_reset();
   /* Known-bad negative entries (#464): same reasoning, same reset. */
   TitleDBSetNegativeForTest(NULL, 0);
   titledb_reset_negative_warnings();
   /* Synthetic positive row (#590) and the compounding-settings (#595)
    * warning latch: same reasoning, same reset. */
   TitleDBSetPairsForTest(NULL, 0);
   perf_conflict_reset();
   /* Enhancement profile (P9): the runtime-demotion latch and its watch
    * are title-scoped like everything above -- the next load re-evaluates
    * from scratch. */
   enhancement_profile_reset();
   /* Option explanations (#841): forget this title's notes and put the
    * original option definitions back in the frontend. */
   explain_reset(1);
   /* Widescreen (#530) is title-scoped like everything above and was
    * missed when it landed (#605).  iOS never dlcloses the core, so
    * leaving these set lets a 16:9 title hand its aspect ratio to the
    * next one: retro_get_system_av_info() can be called before the new
    * session's first check_variables(), and that is the negotiation
    * that sizes the frontend's first render target. */
   widescreen_reset();

   eeprom_dirty_cb = NULL;
   mt_dirty_cb     = NULL;
   mt_save_buf_dirty = 0;
   save_data_needs_unpack = false;
   memset(eeprom_save_buf, 0, sizeof(eeprom_save_buf));

   memset(jag_retropad, 0, sizeof(jag_retropad));
   memset(jag_numpad, 0, sizeof(jag_numpad));
   numpad_to_kb[0] = 0;
   numpad_to_kb[1] = 0;
   show_input_options = true;
   enable_alt_inputs = false;
   content_loaded = false;
   show_cd_options = true;
   show_cart_options = true;
}

unsigned retro_get_region(void)
{
   return vjs.hardwareTypeNTSC ? RETRO_REGION_NTSC : RETRO_REGION_PAL;
}

unsigned retro_api_version(void)
{
   return RETRO_API_VERSION;
}

/* Pack eeprom_ram[] and cdrom_eeprom_ram[] into the save buffer
 * (big-endian byte order).  Called on every EEPROM write via
 * eeprom_dirty_cb so the buffer is always up-to-date for frontends
 * that cache the pointer. */
static void eeprom_pack_save_buf(void)
{
   unsigned i;
   for (i = 0; i < 64; i++)
   {
      eeprom_save_buf[(i * 2) + 0] = eeprom_ram[i] >> 8;
      eeprom_save_buf[(i * 2) + 1] = eeprom_ram[i] & 0xFF;
   }
   /* CD EEPROM follows cart EEPROM in the save buffer */
   for (i = 0; i < 64; i++)
   {
      eeprom_save_buf[EEPROM_SAVE_SIZE + (i * 2) + 0] = cdrom_eeprom_ram[i] >> 8;
      eeprom_save_buf[EEPROM_SAVE_SIZE + (i * 2) + 1] = cdrom_eeprom_ram[i] & 0xFF;
   }
   /* Memory Track NVRAM follows both EEPROM banks (CD content only). */
   if (jaguar_cd_mode)
   {
      memcpy(eeprom_save_buf + MT_SAVE_OFFSET, mtMem, MT_SAVE_SIZE);
      mt_save_buf_dirty = 0;
   }
}

/* Mirror the Memory Track into the save buffer without repacking the EEPROMs
 * -- MT writes are frequent enough during a save that the full pack would be
 * wasteful, and the EEPROM banks are unaffected by them. */
static void mt_pack_save_buf(void)
{
   memcpy(eeprom_save_buf + MT_SAVE_OFFSET, mtMem, MT_SAVE_SIZE);
   mt_save_buf_dirty = 0;
}

static void mt_mark_save_dirty(void)
{
   mt_save_buf_dirty = 1;
}

static void mt_flush_save_buf(void)
{
   if (mt_save_buf_dirty)
      mt_pack_save_buf();
}

/* Unpack the save buffer back into eeprom_ram[] and cdrom_eeprom_ram[].
 * Called once after the frontend loads .srm data. */
static void eeprom_unpack_save_buf(void)
{
   unsigned i;
   for (i = 0; i < 64; i++)
      eeprom_ram[i] = ((uint16_t)eeprom_save_buf[(i * 2) + 0] << 8)
                    | eeprom_save_buf[(i * 2) + 1];
   for (i = 0; i < 64; i++)
      cdrom_eeprom_ram[i] =
            ((uint16_t)eeprom_save_buf[EEPROM_SAVE_SIZE + (i * 2) + 0] << 8)
          |  eeprom_save_buf[EEPROM_SAVE_SIZE + (i * 2) + 1];
   if (jaguar_cd_mode)
      memcpy(mtMem, eeprom_save_buf + MT_SAVE_OFFSET, MT_SAVE_SIZE);
}

/* Does this session have anything for the frontend to persist?
 *
 * Only a no-content boot can answer no.  There, "no cartridge" used to mean
 * "no save media" (#646: don't hand frontends a meaningless .srm for a bare
 * BIOS), but #726 changed what a no-content boot IS: it comes up in the CD
 * BIOS with the CD unit attached and the Memory Track cart plugged in from
 * frame 0.  The Memory Track is real, writable save media whether or not a
 * disc is mounted, so the answer follows it (#810).
 *
 * Deliberately NOT keyed on a disc being mounted.  libretro has no "save RAM
 * changed" notification: frontends size the buffer and copy the .srm into it
 * once, right after retro_load_game (RetroArch also sizes its autosave once,
 * at init), and only re-query at shutdown.  Exposing the buffer for the first
 * time after an insert would therefore be a write without a load -- the
 * session's saves hit disk but are never read back, and each session blindly
 * overwrites the last one's file.  So the answer has to be right at the FIRST
 * query, which is why it keys on the Memory Track and nothing that can change
 * later.  With the Memory Track disabled a no-content session keeps
 * reporting nothing, and an inserted disc does not change that. */
static bool save_ram_available(void)
{
   return !no_game_active || jaguarMemTrackInserted;
}

void *retro_get_memory_data(unsigned type)
{
   if (type == RETRO_MEMORY_SYSTEM_RAM)
      return jaguarMainRAM;
   if (type == RETRO_MEMORY_SAVE_RAM)
   {
      /* No-content boot with no Memory Track and no disc (#646, #810). */
      if (!save_ram_available())
         return NULL;
      /* Memory Track cart uses 128K NVRAM directly */
      if (jaguarMainROMCRC32 == 0xFDF37F47)
         return mtMem;
      /* Regular carts / CD: return the pre-packed save buffer.
       * Flush Memory Track first so a consumer that didn't cache the
       * pointer (or that re-queries after writes this frame) never
       * reads a stale 128 KB tail. */
      mt_flush_save_buf();
      return eeprom_save_buf;
   }
   return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
   if (type == RETRO_MEMORY_SYSTEM_RAM)
      return 0x200000;
   if (type == RETRO_MEMORY_SAVE_RAM)
   {
      /* No-content boot with no Memory Track and no disc (#646, #810):
       * nothing to persist, so don't create a meaningless .srm. */
      if (!save_ram_available())
         return 0;
      if (jaguarMainROMCRC32 == 0xFDF37F47)
         return MT_SAVE_SIZE;
      /* CD discs share the cart EEPROM with their CD-side EEPROM bank
       * (128 + 128 = 256 bytes).  Cart-only loads expose just the cart
       * EEPROM so existing per-game saves remain compatible. */
      /* CD: cart EEPROM + CD EEPROM + Memory Track NVRAM. */
      if (jaguar_cd_mode)
         return CD_SAVE_SIZE;
      return EEPROM_SAVE_SIZE;
   }
   return 0;
}

void retro_init(void)
{
   unsigned level = 18;

   environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);

   /* Per-subsystem timing counters, rendered by the frontend's own
    * performance-counter UI (issue #510).  This is the only profiling route
    * that reaches a device we cannot attach a profiler to -- everything in
    * docs/profiling.md is host-side.  Inert when the frontend declines. */
   VJPerfInit(environ_cb);

   /* Private core -> frontend event channel (src/core/vj_frontend_ext.h).
    * One HELLO per init; any frontend that does not know it (RetroArch,
    * everything else) answers false and the channel stays off for the
    * session, so VJExtEmit() is a single never-taken branch there. */
   VJExtInit(environ_cb, CORE_VERSION);

   if (environ_cb(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL))
      libretro_supports_bitmasks = true;

   /* Keyboard-presence latch (see keyboard_event_cb above).  Registered
    * here, once, rather than per-load: keyboard presence is a host
    * property, not a content property. */
   {
      struct retro_keyboard_callback kb_cb;
      kb_cb.callback = keyboard_event_cb;
      kb_callback_registered =
         environ_cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &kb_cb);
   }

   /* Controller types the frontend may assign per port (#428/#429/#436).
    * Port 1 offers pad or rotary: the ST/Amiga mouse adapter is a
    * vendor-documented PORT 2 device, every title known to read one reads
    * port 2, and a port-1 mouse would be a configuration no software
    * supports -- but TR10 documents the rotary matrix for both ports and
    * Tempest 2000's CONTROLLER TYPE menu carries independent P1 and P2
    * toggles, so the rotary is offered on both.  The light gun (#438)
    * is port 1 only for the mirror-image reason: TR10 wires the light-pen
    * input to that socket and nowhere else.
    *
    * The Team Tap (#513) is offered on both ports, and its extra sockets
    * are advertised as frontend ports 3-8 -- see teamtap_user[] for the
    * mapping and why ports 1 and 2 keep their existing meaning.  Eight
    * ports are advertised STATICALLY rather than re-pushed when a tap is
    * selected: TR10 allows one adapter per port for eight pads total, so
    * eight is the real maximum, and a frontend showing a few unbound
    * ports is a far smaller cost than a dynamic SET_CONTROLLER_INFO that
    * has to be re-pushed from two resolution paths. */
   {
      static const struct retro_controller_description port1_devices[] = {
         { "Standard Joypad", RETRO_DEVICE_JAG_PAD },
         { "Team Tap (4-player adaptor)", RETRO_DEVICE_JAG_TEAMTAP },
         { "Rotary (Tempest)", RETRO_DEVICE_JAG_ROTARY },
         { "Analog Joystick (bank-switching)", RETRO_DEVICE_JAG_ANALOG },
         { "Driving Controller (bank-switching)", RETRO_DEVICE_JAG_DRIVING },
         { "Analog Stick (paddle ADC)", RETRO_DEVICE_JAG_PADDLE },
         { "6D Controller (bank-switching)", RETRO_DEVICE_JAG_6D },
         { "Light Gun", RETRO_DEVICE_JAG_LIGHTGUN },
      };
      static const struct retro_controller_description port2_devices[] = {
         { "Standard Joypad",             RETRO_DEVICE_JAG_PAD },
         { "Team Tap (4-player adaptor)", RETRO_DEVICE_JAG_TEAMTAP },
         { "Atari ST / PS2 Mouse",        RETRO_DEVICE_JAG_MOUSE_ST },
         { "Amiga Mouse (ST adapter)",    RETRO_DEVICE_JAG_MOUSE_AMIGA },
         { "Amiga Mouse (Amiga adapter)", RETRO_DEVICE_JAG_MOUSE_AMIGA_AD },
         { "Rotary (Tempest)",            RETRO_DEVICE_JAG_ROTARY },
         { "Analog Joystick (bank-switching)", RETRO_DEVICE_JAG_ANALOG },
         { "Driving Controller (bank-switching)", RETRO_DEVICE_JAG_DRIVING },
         { "Analog Stick (paddle ADC)",   RETRO_DEVICE_JAG_PADDLE },
         { "6D Controller (bank-switching)", RETRO_DEVICE_JAG_6D },
      };
      /* Team Tap sockets: standard pads only.  TR10 permits an advanced
       * controller behind the adapter but allows only a plain controller
       * READ through it, so the mouse / rotary / analog / gun entries
       * would advertise a configuration the core deliberately does not
       * model (see apply_port_device). */
      static const struct retro_controller_description tap_devices[] = {
         { "Standard Joypad", RETRO_DEVICE_JAG_PAD },
      };
      /* Counts are ARRAY_SIZE, never literals.  Two independent branches
       * (the paddle #505 and this adapter) each appended one entry to
       * these arrays while both carried the same hand-written literal, so
       * a merge kept the literal and silently truncated the last device
       * off each port's list -- a frontend-only symptom no build, lint or
       * headless test can see. */
      static const struct retro_controller_info ports[] = {
         { port1_devices, ARRAY_SIZE(port1_devices) },
         { port2_devices, ARRAY_SIZE(port2_devices) },
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 3: Jag port 1, socket 1 */
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 4: Jag port 1, socket 2 */
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 5: Jag port 1, socket 3 */
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 6: Jag port 2, socket 1 */
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 7: Jag port 2, socket 2 */
         { tap_devices,   ARRAY_SIZE(tap_devices) }, /* port 8: Jag port 2, socket 3 */
         { NULL, 0 },
      };

      environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);
   }

   /* Reset all bus-arbiter state (iOS cannot dlclose cores, so statics
    * persist across loads).  Must run before check_variables() applies
    * the core option — retro_load_game calls that after retro_init. */
   bus_arbiter_init();

   CrashDetectInit();

#ifdef VJ_TRACE
   vjtrace_init();
#endif
}

void retro_deinit(void)
{
   libretro_supports_bitmasks = false;
   kb_callback_registered = false;
   kb_event_seen = false;

   /* Dump totals to the frontend log before going inert.  RetroArch shows
    * the same numbers in its UI, but a log line is what can actually be
    * retrieved from a locked-down tvOS box. */
   VJPerfDeinit();

   /* iOS never dlcloses the core: drop the frontend-extension latch so the
    * next session re-negotiates instead of inheriting this one's answer. */
   VJExtDeinit();

   /* Frontends may deinit without unloading: write the bus profile's
    * summary and close its file here too (a no-op when already closed). */
   bus_timeline_shutdown();
   bus_profile_shutdown();
   hotspot_shutdown();
   instr_trace_shutdown();
   bus_trace_shutdown();
   perf_advisor_shutdown();

   /* Belt-and-suspenders: shut down emulator subsystems if the frontend
    * calls deinit without unload first (videoBuffer != NULL means a game
    * was loaded and never unloaded). */
   if (videoBuffer)
   {
      retro_cheat_reset();
      JaguarDone();
      free(videoBuffer);
   }
   videoBuffer = NULL;
   if (sampleBuffer)
      free(sampleBuffer);
   sampleBuffer = NULL;

   /* Free the true-color and hi-res shadow buffers and reset all module
    * statics (iOS cannot dlclose cores, so statics persist across
    * loads). */
   ShadowFBShutdown();
   ShadowHiresShutdown();
   BlitMemoShutdown();

   /* Disk control statics (#651): same reasoning as the shutdowns above --
    * iOS cannot dlclose the core, so a stale image list would survive into
    * the next load and offer the frontend a disc that is no longer there. */
   memset(disk_image_path, 0, sizeof(disk_image_path));
   disk_num_images    = 0;
   disk_index         = 0;
   disk_initial_index = 0;
   disk_ejected       = false;
   /* Texture dump (#369): close the manifest, log the session summary,
    * free the dedupe set and reset every static. */
   TexDumpShutdown();
   show_texdump_16bpp = true;
   /* Texture replacement (#369): free the pack map, reset every static. */
   TexReplaceShutdown();
   show_texture_replace = true;
   voicechat_close_mic();
   VoiceChatReset();
   JLinkNPSetVoiceWant(0);
   vj_voice_want = 0;
   vj_voice_monitor = 0;
   vj_mic_unavailable_logged = 0;
   vj_mic_read_fail_logged = 0;
   vj_mic_query_ms = 0;
   vj_voice_np_state_logged = -1;
   vj_voice_tx_logged = 0;
   show_voice_chat_opts = true;
   /* Non-pad input devices: encoders, phases, attach mask, armed flag and
    * the option-derived type/scale all go back to their load-time values
    * (iOS cannot dlclose a core). */
   InputDevShutdown();
   PaddleShutdown();
   port_device_frontend[0] = INPUTDEV_PAD;
   port_device_frontend[1] = INPUTDEV_PAD;
   port_device_forced[0]   = false;
   port_device_forced[1]   = false;
   port_device_active[0]   = INPUTDEV_PAD;
   port_device_active[1]   = INPUTDEV_PAD;
   inputdev_live[0]        = false;
   inputdev_live[1]        = false;
   pro_controller[0]       = false;
   pro_controller[1]       = false;
   /* 68K register traceback rings (#540): off is the shipped default and a
    * resident core must go back to it.  A harness that armed the flag
    * cannot dlclose the core on iOS, so leaving it set would make the next
    * game silently pay 16 register stores per emulated 68K instruction
    * with nothing in the log to explain where the frame rate went. */
   startM68KTracing        = false;
   /* Team Tap (#513): same reason -- a resident core would otherwise
    * start the next session with the previous session's adapter still
    * attached, and with port_teamtap_active[] agreeing, so nothing would
    * ever log or clear it.  JoystickSetTeamTap() also releases the pads
    * in sockets 1-3 on the way down. */
   JoystickSetTeamTap(0, false);
   JoystickSetTeamTap(1, false);
   port_teamtap_frontend[0] = false;
   port_teamtap_frontend[1] = false;
   port_teamtap_active[0]   = false;
   port_teamtap_active[1]   = false;
   /* Link-state edge tracker: same reason as the block above -- a resident
    * core would otherwise start the next session believing the previous
    * one's peer was still attached and skip the first UP edge. */
   netlink_was_up          = -1;
   /* #552 wire-speedup edge tracker: same reasoning -- a resident core
    * would otherwise carry the previous session's "already confirmed"
    * state into the next one and stay silent on the first negotiation. */
   netlink_was_speedup     = 1;
   /* OSD narration dedup (task 5, #467): same iOS-no-dlclose reasoning --
    * a resident core would otherwise believe the new session's first
    * mode/device/host is identical to the previous session's last one and
    * stay silent instead of narrating it. */
   netlink_osd_last_mode      = -1;
   netlink_osd_last_device    = -1;
   netlink_osd_last_host[0]   = '\0';
   /* Device-mismatch OSD dedup (fix wave, PR review finding 3): same
    * iOS-no-dlclose reasoning -- a resident core would otherwise believe
    * the new session already warned about a host it has never seen. */
   netlink_mismatch_last_host[0] = '\0';
   /* LAN discovery (#467): close the beacon/listener socket, drop any
    * peers it found (JLinkDiscStop() only closes the socket -- the peer
    * array survives it, and a resident core would otherwise carry stale
    * peers from an unrelated ROM into the next session), and reset the
    * host/port visibility gates -- same iOS-no-dlclose reasoning as the
    * rest of this function. */
   JLinkDiscStop();
   JLinkDiscPeersReset();
   /* Host option value list (task 4, #467): JLinkDiscPeersReset() above
    * clears the runtime peer table, but option_defs_us's live value list
    * is a separate copy this session may have spliced peers into.
    * Without restoring it, a resident core (iOS never dlcloses) would
    * have retro_set_environment() republish last session's stale peers
    * for a fresh session where discovery may not even be running yet. */
   netlink_last_rebuild_ms = 0;
   netlink_peers_dirty     = 0;
   /* One-shot force-push latch (see its declaration comment): a rebuild
    * mid-session could leave it set to 1 if retro_deinit() ran between
    * the flag being set and update_option_visibility() consuming it --
    * not reachable today (netlink_rebuild_host_options() sets and
    * consumes it back-to-back with no yield in between), but resetting
    * it costs nothing and matches every other static in this function. */
   visibility_force_push  = 0;
   if (netlink_host_presets_valid)
   {
      int host_idx = netlink_host_option_index();
      if (host_idx >= 0)
      {
         option_defs_us[host_idx].values[0] = netlink_host_presets[0];
         option_defs_us[host_idx].values[1] = netlink_host_presets[1];
         option_defs_us[host_idx].values[2] = netlink_host_presets[2];
         option_defs_us[host_idx].values[3].value = NULL;
         option_defs_us[host_idx].values[3].label = NULL;
      }
   }
   show_netlink_host       = true;
   show_netlink_port       = true;
   show_mouse_options      = true;
   show_rotary_options     = true;
   mouse_scale_q8          = 256;
   rotary_scale_q8         = 256;
   /* #439's tuning statics go back to the identity here too -- iOS cannot
    * dlclose a core, so anything left set would leak into the next load. */
   mouse_deadzone[0]       = 0;
   mouse_deadzone[1]       = 0;
   mouse_offset[0]         = 0;
   mouse_offset[1]         = 0;
   mouse_exponent_q8[0]    = 256;
   mouse_exponent_q8[1]    = 256;
   rotary_deadzone         = 0;
   rotary_offset           = 0;
   rotary_exponent_q8      = 256;
   analog_deadzone[0]      = 0;
   analog_deadzone[1]      = 0;
   analog_offset[0]        = 0;
   analog_offset[1]        = 0;
   analog_exponent_q8[0]   = 256;
   analog_exponent_q8[1]   = 256;
   show_analog_options     = true;
   headroom_logged         = false;
   video_buffer_alloc_pixels = VIDEO_BUFFER_PIXELS;
   hires_restart_notice_logged = 0;

   /* Per-title enhancement defaults DB (#368): clear the cached CRC match
    * and re-arm the gate for the next load. */
   TitleDBSetContent(NULL, 0);
   pertitle_enabled = true;
   blit_memo_requested = BLIT_MEMO_OFF;

   /* Per-title enhancement hooks (#370): the gate is re-latched from the
    * option on every load, so it re-arms OFF here. */
   TitleHookSetEnabled(0);
   TitleDBSetHooksForTest(NULL, 0);
   hook_restart_notice_logged = 0;
   /* GDB stub (#652): belt-and-suspenders, matching retro_unload_game() --
    * a frontend that calls deinit without unload first must not leave a
    * listener bound, or a breakpoint armed, past process teardown. */
   VJDebugReset();   /* drop an attached app host, the OP snapshot and the blit log */
   GDBSockClose();
   GDBTargetClose();
   gdb_stub_reset();
   /* Known-bad negative entries (#464): same per-load re-arm as above. */
   TitleDBSetNegativeForTest(NULL, 0);
   titledb_reset_negative_warnings();
   /* Synthetic positive row (#590) and the compounding-settings (#595)
    * warning latch: same per-load re-arm as above. */
   TitleDBSetPairsForTest(NULL, 0);
   perf_conflict_reset();
   /* Enhancement profile (P9): same per-load re-arm as above; the option
    * itself is re-read on the next load. */
   enhancement_profile_reset();
   enhancement_profile_opt = 0;
   /* Option explanations (#841): static reset only -- option_defs_us is
    * never mutated, so nothing needs restoring in a dying core. */
   explain_reset(2);
   /* Widescreen (#530/#605): same per-load re-arm as above. */
   widescreen_reset();

   eeprom_dirty_cb = NULL;
   mt_dirty_cb     = NULL;
   mt_save_buf_dirty = 0;
   save_data_needs_unpack = false;
   memset(eeprom_save_buf, 0, sizeof(eeprom_save_buf));
   videoWidth = 0;
   videoHeight = 0;
   game_width = 0;
   game_height = 0;
   memset(jag_retropad, 0, sizeof(jag_retropad));
   memset(jag_numpad, 0, sizeof(jag_numpad));
   numpad_to_kb[0] = 0;
   numpad_to_kb[1] = 0;
   show_input_options = true;
   enable_alt_inputs = false;
   content_loaded = false;
   show_cd_options = true;
   show_cart_options = true;
   option_display_supported = -1;
#ifdef VJ_TRACE
   /* Belt-and-suspenders, matching retro_unload_game() -- see vjt_frame's
    * decl. */
   vjt_frame = 0;
   /* Paired with vjtrace_init() in retro_init(): frees the ring (fixes a
    * leak the sanitizer job caught -- 33,554,432 bytes = the default
    * 1<<20-record ring, calloc'd once and never freed) and resets every
    * other vjtrace static, so a later retro_init() on the same process
    * (iOS cannot dlclose cores) re-allocates cleanly instead of hitting
    * vjtrace_init()'s "if (ring) return" early-out with a dangling cap.
    * Any harness's own ring dump (trace_probe_finish() and friends) has
    * already run by this point -- see harness_shutdown(), which calls
    * retro_unload_game() then retro_deinit() last. */
   vjtrace_shutdown();
#endif
}

void retro_reset(void)
{
   JaguarReset();
   CrashDetectReset();
   BlitMemoFlush();

   /* Console reset re-runs the CD BIOS boot on hardware, which reinstalls
    * the Memory Track NVM module. */
   NVMBiosReset();
   if (jaguarMemTrackInserted)
      NVMBiosInstall();

   /* Re-blank the framebuffer, or the reset presents the PREVIOUS session's
    * pixels.  TOMReset puts tomWidth back to 0, and the border-fill path in
    * TOMExecHalfline writes tomWidth pixels -- so until the game reprograms
    * a TOM video register ($F00028-$F0004F) the rows above VDB get no pixels
    * written at all and keep what was on screen before the reset.  That is
    * the same window, and the same seed, retro_load_game establishes on a
    * fresh load; a reset has to go through it too. */
   video_buffer_blank();
}

#ifdef DEBUG_PRESENTATION
static unsigned dbg_frame_counter = 0;

static void dbg_dump_frame(void)
{
   const uint32_t *fb = videoBuffer;
   unsigned nb = 0;
   unsigned i;
   uint32_t row0_first = 0, row_mid_first = 0, row_last_first = 0;
   if (!fb) { LOG_INF("[DBG] frame %u videoBuffer=NULL\n", dbg_frame_counter); return; }
   /* Sample 3 row starts and count nonblack across whole framebuffer */
   row0_first = fb[0];
   if (game_height > 0)
   {
      row_mid_first  = fb[(game_height / 2) * game_width];
      row_last_first = fb[(game_height - 1) * game_width];
   }
   for (i = 0; i < (unsigned)(game_width * game_height); i++)
      if (fb[i] & 0x00FFFFFF) nb++;
   LOG_INF("[DBG] frame %u: tom=%ux%u game=%ux%u screenPitch=%u videoBuffer=%p\n"
           "      pixels[0]=0x%08X mid=0x%08X last=0x%08X nonblack=%u/%u\n"
           "      ltxd=0x%04X rtxd=0x%04X dsp_running=%d\n",
           dbg_frame_counter, tomWidth, tomHeight, game_width, game_height,
           screenPitch, (void *)fb, row0_first, row_mid_first, row_last_first,
           nb, (unsigned)(game_width * game_height),
           ltxd ? *ltxd : 0xFFFF, rtxd ? *rtxd : 0xFFFF,
           DSPIsRunning() ? 1 : 0);
}
#endif

void retro_run(void)
{
   bool updated = false;

   /* GDB stub (#652): serviced first and unconditionally cheap when
    * disabled -- gdb_stub_service() itself early-returns before touching
    * a single byte if the option is off, which is the whole point of the
    * "near-zero cost when disabled" requirement in the design doc. */
   gdb_stub_service();

#ifdef VJ_TRACE
   /* Stamp the frame number BEFORE the machine runs, so every event
    * emitted during this retro_run carries the number of the frame it
    * belongs to.  Ticking at the END instead (where this used to live)
    * left machine events stamped with the PREVIOUS frame while events a
    * harness emits from its post-run frame hook carried the current
    * one -- two different corrections needed to align one ring.  The
    * first retro_run is frame 1, matching the harness frame counter;
    * events emitted during retro_load_game/retro_init, before any
    * retro_run, carry frame 0.  retro_run has no early return, so this
    * runs exactly once per frame. */
   vjtrace_frame_tick(++vjt_frame);
#endif

   /* Blit memo: advance the shadow-restamp dedupe epoch. */
   if (blitMemoMode)
      BlitMemoFrame();

   /* Texture dump (#369): advance the manifest frame number. */
   if (texDumpEnabled)
      TexDumpFrame();

   /* On the first frame, unpack save data that the frontend loaded
    * into our RETRO_MEMORY_SAVE_RAM buffer after retro_load_game(). */
   if (save_data_needs_unpack)
   {
      save_data_needs_unpack = false;
      if (jaguarMainROMCRC32 != 0xFDF37F47)
         eeprom_unpack_save_buf();
      /* Memory Track: mtMem was written directly, no unpack needed. */
   }

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
      check_variables();

   /* RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE (presentation-skip half only:
    * the audio bit is intentionally ignored -- DSP/DAC output is untouched).
    * Queried every frame because the frontend may flip it frame-to-frame
    * (e.g. hidden run-ahead re-executes, fast-forward). Default keeps the
    * video bit set, so a frontend that doesn't implement the call --
    * environ_cb() returns false and leaves av_enable_flags untouched --
    * renders exactly as before. tomSkipVideoPresent gates ONLY the final
    * host XRGB8888 store in TOMExecHalfline (tom.c); OP/GPU/DSP/blitter
    * execution above it in JaguarExecuteNew() always runs unabridged, so
    * this cannot desync emulation or run-ahead determinism (#400). */
   {
      enum retro_av_enable_flags av_enable_flags = RETRO_AV_ENABLE_VIDEO;
      environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &av_enable_flags);
      tomSkipVideoPresent = (av_enable_flags & RETRO_AV_ENABLE_VIDEO) ? 0 : 1;
   }

   /* Auto frameskip (#684): decide whether THIS frame's presentation is
    * skipped to let the audio buffer refill.  Rides the same
    * tomSkipVideoPresent flag the GET_AUDIO_VIDEO_ENABLE block above just
    * set -- when the frontend already discards this frame's video
    * (fast-forward, run-ahead hidden frames) there is nothing left to
    * skip, so the frameskip counter stands down and its cap starts fresh
    * on the next presented frame.  retro_audio_buff_active is only true
    * while a registered buffer-status callback is being fed by the
    * frontend, so unsupported frontends never reach the verdict.
    * frameskip_counter caps consecutive skips at frameskip_max so the
    * screen can never freeze even with the buffer pinned at 0%.
    * frameskip_this_frame is what video_cb consumes below: a
    * frameskip-skipped frame is presented as a dupe (NULL), which the
    * GET_AUDIO_VIDEO_ENABLE path must NOT do -- its discarded frames keep
    * handing videoBuffer to the frontend exactly as before. */
   frameskip_this_frame = 0;
   if (frameskip_type > 0 && !tomSkipVideoPresent && retro_audio_buff_active)
   {
      int want_skip;
      if (frameskip_type == 1)
         want_skip = retro_audio_buff_underrun ? 1 : 0;
      else
         want_skip = (retro_audio_buff_occupancy < frameskip_threshold)
               ? 1 : 0;

      if (!want_skip || frameskip_counter >= frameskip_max)
         frameskip_counter = 0;
      else
      {
         frameskip_counter++;
         frameskip_this_frame = 1;
         tomSkipVideoPresent  = 1;
      }
   }
   else
      frameskip_counter = 0;

   /* Enhancement profile 'auto' runtime watch (P9): evaluated ONLY during
    * the first ENH_WATCH_WINDOW_FRAMES of a loaded session (see the state
    * block's comment for why -- the demotion is a live geometry switch and
    * must land during boot/menus, never mid-game).  Demote once when the
    * frontend reports underrun danger for ENH_DEMOTE_UNDERRUN_FRAMES
    * consecutive frames; retro_audio_buff_active is only true while a
    * registered buffer-status callback is being fed, so frontends without
    * the callback can never demote.  Sits between the frameskip verdict
    * above (fresh buffer report) and the geometry block below, which
    * applies the demotion's forced geometry re-latch this same frame,
    * before rendering. */
   if (enhancement_watch_frames < ENH_WATCH_WINDOW_FRAMES)
   {
      enhancement_watch_frames++;
      if (enhancement_watch_wanted())
      {
         if (retro_audio_buff_active && retro_audio_buff_underrun)
         {
            enhancement_underrun_run++;
            if (enhancement_underrun_run >= ENH_DEMOTE_UNDERRUN_FRAMES)
               enhancement_auto_demote();
         }
         else
            enhancement_underrun_run = 0;
      }
   }

   /* Deferred from init_frameskip(): tell the frontend how much audio
    * buffering frameskip needs to see the drain coming (0 = restore its
    * own default).  The frontend re-inits its audio driver on this call,
    * so it fires once per option change, from retro_run, never per frame. */
   if (update_audio_latency)
   {
      environ_cb(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY,
            &frameskip_audio_latency);
      update_audio_latency = false;
   }

   /* Apply pending geometry change BEFORE rendering this frame.  TOM's
    * scanline renderer reads tomWidth (pixels per row) and screenPitch
    * (line stride) live; if tomWidth grew but screenPitch is stale, later
    * rows overwrite the tail of earlier rows and the framebuffer comes out
    * scrambled.  Frontends that re-allocate the texture on SET_GEOMETRY
    * (iOS Metal) can also drop the next video_cb if the geometry change
    * arrives after the frame is already submitted at the wrong size.
    * Latching pitch + advertising new geometry up front keeps tomWidth and
    * screenPitch in sync for the entire frame. */
   if ((tomWidth != videoWidth || tomHeight != videoHeight) && tomWidth > 0 && tomHeight > 0)
   {
#ifdef DEBUG_PRESENTATION
      LOG_INF("[DBG] frame %u: GEOMETRY CHANGE %ux%u -> %ux%u (applied pre-render)\n",
              dbg_frame_counter, videoWidth, videoHeight, tomWidth, tomHeight);
#endif
      /* videoWidth/videoHeight track TOM in STOCK units (the change
       * detector above must keep firing on stock transitions); the
       * presented geometry and pitch are the stock size scaled by the
       * load-time internal resolution factor (1 when off). */
      videoWidth = tomWidth, videoHeight = tomHeight;
      game_width = tomWidth * shadowHiresN, game_height = tomHeight * shadowHiresN;

      JaguarSetScreenPitch(game_width);

      retro_get_system_av_info(&g_av_info);
      environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &g_av_info);
   }

   /* Widescreen aspect toggle (#530): pixel dimensions never change, so
    * the tomWidth/tomHeight check above never trips for this option --
    * check_variables() flags the pending notify instead, fired here
    * exactly once per actual change (not every frame). */
   if (widescreen_geometry_pending)
   {
      widescreen_geometry_pending = false;
      retro_get_system_av_info(&g_av_info);
      environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &g_av_info);
   }

   /* Service the network link: progress TCP connect/accept, drain the
    * socket into the transport ring, then let the UART start an RX
    * frame for anything that arrived.  FrameTick refills the per-frame
    * reply-wait budget. */
   JLinkFrameTick();
   JLinkPoll();
   UARTPoll();
   {
      /* Link health line, about every 5 s while a link carries traffic
       * (the only way to read these numbers on iOS, which has no env). */
      char link_stats[256];
      if (JLinkStatsPoll(link_stats, sizeof(link_stats)))
      {
         LOG_INF("[NETLINK] %s\n", link_stats);
         if (VJExtActive())
         {
            unsigned st_hops, st_hop_x100, st_slipped, st_timeouts;
            JLinkStatsLast(&st_hops, &st_hop_x100, &st_slipped, &st_timeouts);
            VJExtEmit(VJ_EVT_LINK_STATS, st_hops, st_hop_x100, st_slipped,
                      st_timeouts, NULL);
         }
      }
   }

   /* Host-side voice chat (#485): capture/gate/send. Never touches the
    * emulated UART. PTT is read from the keyboard device.  Re-evaluate
    * mic open/close each frame so TCP+discovery becoming ready (or a
    * netplay session taking over) does not leave the OS mic indicator
    * stuck on or off. */
   {
      int ptt = 0;
      unsigned key = VoiceChatPTTKey();
      int np_voice;
      if (vj_voice_want)
         voicechat_ensure_mic();
      else
         voicechat_close_mic();
      if (VoiceChatEnabled() && key && input_state_cb)
         ptt = input_state_cb(0, RETRO_DEVICE_KEYBOARD, 0, key) ? 1 : 0;
      JLinkNPVoiceTick();
      VoiceChatFrameTick(ptt);

      /* Narrate the netplay voice handshake, edge-only.  Without this the
       * three ways voice can fail to come up over netplay -- option off on
       * one side, peer never answering, peer on the old protocol -- all
       * look identical from the outside: no mic, no sound, no message. */
      np_voice = JLinkNPVoiceState();
      if (np_voice != vj_voice_np_state_logged)
      {
         vj_voice_np_state_logged = np_voice;
         if (np_voice == JLINK_NP_VOICE_NEGOTIATING)
            LOG_INF("[VOICE] netplay session up -- offering voice to "
                    "peers\n");
         else if (np_voice == JLINK_NP_VOICE_READY)
            LOG_INF("[VOICE] peer confirmed voice -- talking over "
                    "netplay\n");
         else if (np_voice == JLINK_NP_VOICE_DATA_ONLY)
            LOG_INF("[VOICE] no peer has confirmed voice yet -- link is "
                    "data-only, still offering (enable Voice Chat on the "
                    "other side too)\n");
      }

      /* One positive confirmation that capture reached the gate and went
       * out.  Everything else about voice is a negative ("no interface",
       * "no peer"), so without this there is no way to tell a working mic
       * from one that opens and records silence. */
      if (!vj_voice_tx_logged && VoiceChatTxFrames() > 0)
      {
         vj_voice_tx_logged = 1;
         LOG_INF("[VOICE] transmitting -- %u frames captured, %u sent\n",
                 VoiceChatMicFrames(), VoiceChatTxFrames());
      }
   }

   /* Log link up/down edges.  JLinkConnected() already abstracts TCP and
    * netpacket, so this reports the one fact a user debugging "it says it
    * has a modem but won't dial" needs and previously could not get from
    * anywhere: whether a peer is actually on the other end.  Edge-only --
    * a per-frame line would flood the log. */
   {
      int up = (JLinkMode() != JLINK_MODE_DISABLED) && JLinkConnected();
      if (JLinkMode() == JLINK_MODE_DISABLED)
         netlink_was_up = -1;
      else if (up != netlink_was_up)
      {
         if (up)
         {
            LOG_INF("[NETLINK] link UP (%s, device=%s)\n",
                    netlink_mode_name(JLinkMode()),
                    JLinkDevice() == JLINK_DEVICE_VOICEMODEM ? "voicemodem"
                                                             : "jaglink");
            netlink_osd("Jaguar link connected (%s)",
                        netlink_device_label(JLinkDevice()));
            if (VJExtActive())
            {
               char peer_desc[160];
               if (JLinkMode() == JLINK_MODE_TCP_CLIENT)
                  snprintf(peer_desc, sizeof(peer_desc), "%s %s",
                           netlink_mode_name(JLinkMode()), JLinkGetTCPHost());
               else
                  snprintf(peer_desc, sizeof(peer_desc), "%s",
                           netlink_mode_name(JLinkMode()));
               VJExtEmit(VJ_EVT_LINK_UP,
                         JLinkDevice() == JLINK_DEVICE_VOICEMODEM ? 1u : 0u,
                         0, 0, 0, peer_desc);
            }
         }
         else if (netlink_was_up == 1)
         {
            LOG_WRN("[NETLINK] link DOWN (%s) -- peer disconnected\n",
                    netlink_mode_name(JLinkMode()));
            netlink_osd("Jaguar link lost");
            VJExtEmit(VJ_EVT_LINK_DOWN, 0, 0, 0, 0,
                      netlink_mode_name(JLinkMode()));
         }
         else
            LOG_INF("[NETLINK] %s open, waiting for peer...\n",
                    netlink_mode_name(JLinkMode()));
         netlink_was_up = up;
      }
   }

   /* #552: report the OUTCOME of the auto negotiation jlink.c runs every
    * JLinkFrameTick(), edge-only like the link up/down block just above.
    * The request-time log line in netlink_apply() can only say "auto was
    * asked for" -- confirmation (or the peer never answering) happens
    * asynchronously, frames after any option changed, so it has to be
    * caught here instead. */
   {
      unsigned curSpeedup = UARTWireSpeedup();
      if (curSpeedup != netlink_was_speedup)
      {
         if (curSpeedup > 1)
         {
            LOG_INF("[NETLINK] wire speed auto CONFIRMED -- peer agreed, "
                    "emulated UART now %ux faster than real hardware "
                    "(link timing bug reports are only valid at Off)\n",
                    curSpeedup);
            netlink_osd("Link speed: auto (%ux)", curSpeedup);
            VJExtEmit(VJ_EVT_WIRE_SPEED, curSpeedup, 1, 0, 0, NULL);
         }
         else if (netlink_was_speedup > 1)
         {
            LOG_INF("[NETLINK] wire speed back to stock (link dropped, "
                    "option changed, or peer no longer confirmed)\n");
            VJExtEmit(VJ_EVT_WIRE_SPEED, 1, 0, 0, 0, NULL);
         }
         netlink_was_speedup = curSpeedup;
      }
   }

   /* Rebuild the host picker only when the peer set actually changed --
    * never on a timer.  A second SET_CORE_OPTIONS_V2 tears down and
    * rebuilds RetroArch's whole option manager (runloop.c), so doing it
    * per beacon would thrash the menu under the user's thumb.
    *
    * JLinkDiscConsumeChanged() both reads AND CLEARS the flag.  A bare
    * "flag && rate_limit_ok" (as sketched in the task brief) drops any
    * change that lands inside the 2s cooldown -- the flag is gone, and
    * the peer that triggered it is never rebuilt in; the next flag to
    * fire is likely that same peer's 10s expiry, which publishes a list
    * that never showed it at all.  The sticky latch below fixes that:
    * any change latches netlink_peers_dirty, and only the rate limit
    * gates the rebuild itself, so a change is delayed by at most 2s,
    * never lost.  JLinkDiscStart() (jlink_discover.c) is already
    * idempotent on repeated netlink_apply() calls with unchanged
    * parameters, so this rebuild's own SET_CORE_OPTIONS_V2 -- even if it
    * causes the frontend to re-signal a variables update -- cannot wipe
    * the peer table out from under itself.
    *
    * Skip the clock query (and ConsumeChanged) when netlink is off and
    * nothing is latched: JLinkNowMs() is a second per-frame
    * clock_gettime on top of JLinkFrameTick.  A sticky dirty latch
    * still enters so a change is delayed, never lost. */
   if (JLinkMode() != JLINK_MODE_DISABLED || netlink_peers_dirty)
   {
      uint32_t disc_now = JLinkNowMs();
      if (JLinkDiscConsumeChanged())
         netlink_peers_dirty = 1;
      if (netlink_peers_dirty
          && (uint32_t)(disc_now - netlink_last_rebuild_ms) >= 2000)
      {
         netlink_rebuild_host_options();
         netlink_last_rebuild_ms = disc_now;
         netlink_peers_dirty     = 0;
      }
   }

   update_input();

   /* Hi-res: advance the shadow surface's frame epoch (no-op when off;
    * see shadowfb.h, design section 3.4). */
   ShadowHiresFrameTick();

   DACPrepareFrame(vjs.hardwareTypeNTSC == 1 ? BUFNTSC : BUFPAL);
   /* Bus trace frame N starts here: a trace configured while the content
    * loaded skips the load and the reset (#1319 review). */
   BUSTRACE_BEGIN_FRAME();
   if (perfAdvisorActive && perf_advisor_need_baseline())
   {
      struct PerfAdvFrame paf;
      perf_advisor_gather(&paf);
      perf_advisor_baseline(&paf);
      /* The picture on screen: the first field compares with it. */
      perfAdvHavePic = 0;
      perf_advisor_picture(NULL, 1, 0);
   }
   instr_trace_frame_begin();
   BUSTL_BEGIN_FRAME();
   JaguarExecuteNew();
   BUSTL_END_FRAME();
   instr_trace_frame_end();
   BUSPROF_END_FRAME();
   HOTSPOT_END_FRAME();
   cheat_apply_all();
   /* Mix far-end voice into sampleBuffer after emulation, before the
    * frontend batch submit -- dac.c untouched; not in any savestate. */
   {
      unsigned pairs = (unsigned)((vjs.hardwareTypeNTSC == 1 ? BUFNTSC
                                                            : BUFPAL) / 2);
      VoiceChatMixInto(sampleBuffer, pairs);
   }
   /* Netlink reply-wait: the emulation work for this frame is done.  Tell
    * jlink BEFORE the frontend calls below -- audio_batch_cb blocks when
    * the frontend's audio buffer is full (audio sync) and video_cb may
    * block on vsync, and neither is emulation cost (see JLinkFrameEnd). */
   if (JLinkMode() != JLINK_MODE_DISABLED)
      JLinkFrameEnd(JaguarGetFieldRateHz());

   SoundCallback(NULL, sampleBuffer, vjs.hardwareTypeNTSC == 1 ? BUFNTSC : BUFPAL);

   /* Give every presented row defined content.
    *
    * TOM renders one row per even halfline in [topVisible, bottomVisible),
    * but the presented height comes from TOMGetVideoModeHeight(), derived
    * independently from VDB/VDE.  When the two disagree the tail rows are
    * never written and keep whatever was last drawn there -- frozen stale
    * pixels that persist while the rest of the screen animates.  Alien vs
    * Predator in-game is the reported case (#178): VDB=40, VDE=2047, VP=523
    * gives 236 rendered rows against a presented height of 240, so rows
    * 236-239 held a brown bar left over from an earlier VDB=28 frame.
    *
    * Opaque black, not the border colour: these rows sit BELOW the visible
    * field (bottomVisible is the field bottom), so they are blanking lines,
    * not border lines.  The border branch in TOMExecHalfline already covers
    * rows that are inside the field but outside the active display window.
    *
    * The reverse mismatch also exists -- a narrow window (e.g. VDB=38,
    * VDE=100 -> 34 rendered rows, presented height 31) writes past the
    * presented height.  That is harmless here (the allocation is 1024x512
    * and the extra rows are simply not shown) and is left alone.
    *
    * Presentation-skip: this whole fixup only touches videoBuffer (the
    * host output), so it is skipped along with the rest of presentation
    * when the frontend has flagged this frame's video as discarded --
    * TOMGetWrittenRowExtent()'s own bookkeeping (tomRowsWrittenCur/Prev/
    * Last in tom.c) is unconditional and unaffected either way. */
   if (!tomSkipVideoPresent)
   {
      uint32_t written = TOMGetWrittenRowExtent();
      /* Hi-res: TOM reports rows in STOCK units.  The decision below is
       * made in stock units so it fires on exactly the same frames as a
       * 1x run (box-replication identity, design section 7.3); only the
       * blanked row range is scaled to Nx. */
      uint32_t hires_n = (uint32_t)shadowHiresN;
      uint32_t stock_height = (uint32_t)game_height / hires_n;

      /* Only blank a genuine TAIL.  A large shortfall does not mean "these
       * rows are stale", it means TOM and the presented geometry disagree
       * about what mode we are in -- our window model has failed, and
       * erasing the last good frame is worse than leaving it up.
       *
       * The bound is measured, not a guess.  Across the 115-ROM corpus every
       * SUSTAINED gap is small: 4 rows (Evolution, and Alien vs Predator --
       * the reported case), 7 (Cannon Fodder, Gorf 2000), 8 (Bubsy), 14
       * (Pitfall), 15, 17 (Sensible Soccer).  The one pathological case is
       * DEMO1C (PD) at 102 rows on a single frame as it switches to a
       * 328x135 mode and then stops rendering entirely -- blanking there
       * erased a visible colour field and left a black screen.  32 leaves
       * generous headroom over the observed maximum while excluding that
       * class by a wide margin.
       *
       * The coverage clause is what makes this hold at any frame height: in
       * a short mode a shortfall well inside 32 rows can still be most of
       * the screen (height 40 with 8 rows written is the DEMO1C shape at
       * small scale), and requiring the frame to be >= 3/4 rendered rejects
       * it.  Measured coverage separates the two classes by a wide margin --
       * every real tail above is 93-98% rendered, DEMO1C's transition frame
       * is 24%.
       *
       * written == 0 (TOM addressed no rows at all) is the degenerate form
       * of the same thing; the coverage test already rejects it, but keep it
       * explicit so the intent survives a future tweak of the bounds. */
      if (written > 0 && written < stock_height
          && stock_height - written <= MAX_BLANK_TAIL_ROWS
          && written * MIN_BLANK_COVERAGE_DEN
             >= stock_height * MIN_BLANK_COVERAGE_NUM)
      {
         uint32_t row;
         uint32_t col;
         for (row = written * hires_n; row < (uint32_t)game_height; row++)
         {
            uint32_t *line = videoBuffer + (row * (uint32_t)game_width);
            for (col = 0; col < (uint32_t)game_width; col++)
               line[col] = 0xFF000000;
         }
      }
   }

   /* Runtime watchdog: looks for GPU/DSP PC escape, GPU/DSP wedge,
    * and video stall. Fires LOG_WRN/LOG_ERR via vj_log_cb so the
    * signature shows up in the RetroArch log without extra wiring.
    * Off-mode short-circuits in CrashDetectFrameTick, so the cost
    * when disabled is one indirect function call per frame.
    *
    * Pass fb=NULL while presentation is skipped: videoBuffer is frozen at
    * whatever the last rendered frame left there, and a long presentation-
    * skip run (run-ahead's hidden frames, fast-forward) would otherwise
    * read as a false video_stall.  CrashDetectFrameTick treats a NULL fb
    * as "no framebuffer to hash this frame" and skips only that one check;
    * GPU/DSP PC-escape and wedge detection -- the checks that actually
    * matter here, since nothing about emulation itself changed -- still
    * run unconditionally. */
   CrashDetectFrameTick(tomSkipVideoPresent ? NULL : videoBuffer,
                         (unsigned)game_width, (unsigned)game_height);

   /* Frames since content load, for the app's debug interface
    * (src/debug/vjdebug.c): a plain increment, read only by it. */
   vjDebugFrame++;

   /* Memory Track SRAM: one 128 KB pack per dirty frame, after emulation
    * so frontends that cache the SAVE_RAM pointer see this frame's writes.
    * retro_serialize / unserialize / deinit read mtMem via MTStateSave,
    * not eeprom_save_buf, so they do not need a flush. */
   mt_flush_save_buf();

   /* Performance adviser: close the field here, once videoBuffer holds
    * the picture this field presents (its picture-changed signal).  The
    * counters it reads stopped with JaguarExecuteNew() above.  A field
    * whose video was not rendered has no new picture: under frameskip
    * the frontend shows the last one again (a field with no change);
    * one the frontend discards is not on screen and is left out. */
   if (perfAdvisorActive)
   {
      struct PerfAdvFrame paf;
      perf_advisor_gather(&paf);
      perf_advisor_picture(&paf, !tomSkipVideoPresent,
                           frameskip_this_frame);
      perf_advisor_frame(&paf);
   }

   /* A frameskip-skipped frame is handed to the frontend as NULL ("dupe
    * last frame", the standard libretro frameskip contract -- gpsp does
    * the same): videoBuffer was not rendered this frame, and NULL also
    * spares the frontend a redundant texture upload -- part of the very
    * cost frameskip exists to shed.  The GET_AUDIO_VIDEO_ENABLE skip path
    * is deliberately NOT routed through this: the frontend told us it is
    * discarding that video, and it keeps receiving videoBuffer exactly as
    * it always has. */
   video_cb(frameskip_this_frame ? NULL : videoBuffer,
         game_width, game_height, game_width << 2);

#ifdef DEBUG_PRESENTATION
   if (dbg_frame_counter < 5
       || dbg_frame_counter == 60
       || dbg_frame_counter == 600
       || dbg_frame_counter == 1200
       || dbg_frame_counter == 1800
       || dbg_frame_counter == 3600
       || (dbg_frame_counter % 120) == 0)
      dbg_dump_frame();
   dbg_frame_counter++;
#endif
}
