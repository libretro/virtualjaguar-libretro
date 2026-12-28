/* crash_detect.c -- See crash_detect.h.  Cheap per-frame watchdog. */

#include "crash_detect.h"
#include "log.h"
#include "vj_frontend_ext.h"
#include "../jerry/dsp.h"   /* DSPIsRunning() returns bool -- match the canonical decl */
#include "../tom/gpu.h"     /* GPUIsRunning() */
#include "../tom/blitter.h" /* BlitterNeverEnds() -- shared never-ending-blit predicate */
#include "../cd/cdrom.h"    /* CDROMDiagGetSeekWedgeState(), CDTraceDump() */
#include "../tom/shadowfb.h" /* shadowHiresActive + resolve counters */
#include "settings.h"       /* bootConfig.isCDGame */
#include "../m68000/m68kinterface.h" /* m68k_get_reg() for inframe_hang */
#include "../tom/tom.h"     /* TOMOPLineActive() -- bus hazard checks */
#include "../jerry/joystick.h" /* joystickReadCount -- deadlock report */
#include "jaguar.h"         /* JaguarClockUs(), SYSTEM_CLOCK_RATE */
#if defined(_MSC_VER) && _MSC_VER < 1900
#include <compat/msvc.h>  /* snprintf on MSVC before 2015 */
#endif
#include <stdio.h>          /* sprintf -- deadlock report */
#include <boolean.h>        /* project shim; bool / true / false */
#include <stdint.h>
#include <stddef.h>
#include <string.h>         /* memset */

/* External state we sample (see src/tom/gpu.c, src/jerry/dsp.c).
 * The IsRunning() functions come from the headers above; only the PC
 * statics need explicit extern decls here. */
extern uint32_t gpu_pc;
extern uint32_t dsp_pc;
/* Executed-opcode counters (gpu.c / dsp.c).  The wedge predicate needs
 * them: a sampled PC that never changes does NOT mean the processor is
 * stuck -- deterministic per-frame slice budgets land the end-of-slice PC
 * on the same instruction of a healthy wait/spin loop every frame
 * (Super Burnout spins ~446k GPU opcodes/frame at one sampled PC; found
 * in the issue #378 overclock pilot).  A wedge is only real when the
 * processor is flagged running yet executed ZERO opcodes for the whole
 * window.  User-visible hangs stay covered by video_stall regardless. */
extern uint32_t gpu_exec_opcode_count;
extern uint32_t dsp_exec_opcode_count;
/* 68000 instruction-start ring (src/core/jaguar.c, M68KInstructionHook):
 * the entry before pcQPtr is the instruction now executing. */
extern uint32_t pcQueue[0x400];
extern uint32_t pcQPtr;

/* ---------- tunables ---------- */

/* Valid PC ranges per processor.  Outside these = "PC escape".
 *
 * Match the address decoding in JaguarReadX/WriteX (src/core/jaguar.c):
 * any address < $E40000 lands in main RAM (mirrored 4x for the bottom
 * 8 MB), cart ROM, or the boot ROM region -- all of which can host
 * legitimate executable code.  Above $E40000 is register space and
 * unmapped territory; only the processor's own local SRAM is valid
 * for execution there.
 *
 * Earlier versions of this watchdog used `pc <= 0x1FFFFF` and
 * false-positively flagged any DSP/GPU code that ran from a RAM mirror
 * at $200000-$7FFFFF or from cart ROM at $800000+.  Caught by Copilot
 * review on PR #182. */
#define GPU_LOCAL_LO   0x00F03000u
#define GPU_LOCAL_HI   0x00F03FFFu
#define DSP_LOCAL_LO   0x00F1B000u
#define DSP_LOCAL_HI   0x00F1CFFFu
#define MAPPED_CODE_HI 0x00E3FFFFu  /* RAM mirrors + cart + boot ROM */
#define PC_ALIAS_MASK  0x00FFFFFFu  /* Jaguar addresses are 24-bit */

/* gpu_runaway: a start PC records its 4 KB page.  A main-RAM program that
 * flows across a page boundary is still "the program the GPU was started
 * at", so membership is a 64 KB window from that page, not the page alone
 * (Kimi review on #466).  32 slots is more GO targets than any title uses;
 * a later GO past that is logged rather than dropped silently. */
#define GPU_GO_PAGES_MAX  32
#define GPU_GO_PAGE_MASK  0x00FFF000u
#define GPU_GO_WINDOW     0x00010000u

/* Wedge thresholds.  We sample once per frame, so 600 frames @ 60Hz =
 * 10 seconds of the same PC while still flagged "running". */
#define WEDGE_FRAMES_GPU   180   /* 3 sec of GPU stuck at one PC */
#define WEDGE_FRAMES_DSP   600   /* 10 sec for DSP -- many engines idle on a JR loop */
#define STALL_FRAMES_FB    300   /* 5 sec of identical framebuffer hash */

/* cd_seek_wedge: a CD seek was issued but the FIFO drain counter (see
 * CDROMDiagGetSeekWedgeState()) hasn't advanced in this many frames while
 * a processor is still running AND the drive still owes data (see
 * CrashDetectCDSeekWedgeFrame()). SEEK_DELAY_TICKS in cdrom.c is ~100
 * halfline ticks (~0.2 frames at NTSC's ~524 halflines/frame) even for a
 * from-scratch seek, so 300 frames (5 sec) is far beyond any legitimate
 * seek.
 *
 * Drains frozen alone is NOT a wedge: a game that finished its transfer
 * stops draining and plays from RAM (Myst's ~6 s black pause after the
 * intro movie, Primal Rage / BrainDead 13 after their FMV loads).  Issue
 * #741 measured 15 such fires across 7 bios-mode titles that all went on
 * to run: every one had BUTCH low byte $02 -- the engine's ISR clears the
 * master interrupt enable (bit 0) to signal completion.  Philia (bios)
 * ends its transfer the other way: BUTCH stays $03 but it clears I2CNTRL
 * bit 2 (I2S FIFO data enable) and waits for a button.  The real
 * IMASK-stuck transfer wedge (7c98e16, re-broken as a control) has both
 * still on -- BUTCH $03, I2CNTRL bit 2 set -- with nobody servicing the
 * interrupt.  FIFO-level state does not separate them (fifoDataReady=1 and
 * cdPlaying=1 in the BUTCH-$02 fires and in the wedge alike). */
#define WEDGE_FRAMES_CD_SEEK 300

/* BUTCH interrupt-control low byte: master enable | FIFO half-full enable. */
#define CD_BUTCH_FIFO_XFER_IRQS 0x03u
/* I2CNTRL low byte: I2S FIFO data enable. */
#define CD_I2S_FIFO_ENABLE      0x04u

/* inframe_hang (issue #740): a blit this large cannot be legitimate.
 * 2^24 pixels sweeps all 2 MB of main RAM at 1bpp eight times over; the
 * largest real blits are full-screen clears (~10^5 pixels).  The case that
 * motivated it: Music Demo (ScatoLOGIC) in BIOS mode, where a wedged GPU
 * writes $2710826D into B_COUNT (334M pixels) -- the accurate blitter runs
 * it for hours inside one register write and retro_run never returns. */
#define INFRAME_BLIT_PIXELS_MAX 0x01000000u

/* Work the DEFAULT (accurate) engine actually does for a B_COUNT, which is
 * what can hang the host -- not the JTRM's nominal size.  JTRM v8 (BLIT_COUNT
 * $F0223C) says each 16-bit counter takes 1..65536 with 0 encoding 65536.
 * The outer counter runs that way (ocount-- from 0 wraps to $FFFF).  The
 * inner one does not: INNER.NET (jag_sim netlists/tom) asserts inner0 when
 * the count is zero OR has underflowed (Inner0t/Uflowt, ~lines 662-673), and
 * BlitterMidsummer2 matches it, so a 0 inner count stops after its first
 * step -- at most one phrase, 64 pixels at 1bpp.  The pixel count assumes
 * the counter actually decrements; the one shape where it cannot (phrase
 * mode below 8bpp) is CrashDetectBlitNeverEnds.  Williams/Telegames carts (Troy
 * Aikman, Double Dragon V, Brutal Sports Football) write B_COUNT=0 at boot
 * and run fine; counting that as 2^32 pixels was a false alarm. */
static uint32_t inframe_blit_inner(uint32_t b_count)
{
   return (b_count & 0xFFFFu) ? (b_count & 0xFFFFu) : 64u;
}

static uint32_t inframe_blit_outer(uint32_t b_count)
{
   return (b_count >> 16) ? (b_count >> 16) : 0x10000u;
}

/* Deadlock report (issue #1310): every processor without progress AND the
 * picture frozen for this many frames (same window as video_stall).  A
 * processor whose frame-end PC stays within DL_SPIN_SPAN bytes of one place
 * (outliers up to a quarter of the samples, e.g. an interrupt handler
 * caught at the frame edge) counts as spinning, not progressing. */
#define DEADLOCK_FRAMES    300
#define DL_SPIN_SPAN       64u
/* For the last DL_WATCH_FRAMES of that window the report watches what the
 * spinning processors read (crashDetectPollWatch): the addresses go in the
 * line, and a read that returns a new value means the loop waits on
 * something that moves, so it is not a deadlock. */
#define DL_WATCH_FRAMES    60

/* Halfline expectation per frame: 524 NTSC, 624 PAL.  Anomaly band is +/- 4. */

/* Verbose-mode heartbeat: dump current state every N frames. */
#define HEARTBEAT_FRAMES   600

/* Throttle each anomaly class so a wedged title doesn't spam the log. */
#define LOG_REPEAT_FRAMES  600   /* re-fire same signature at most every 10s */

/* ---------- state ---------- */

static int  cd_mode = CRASH_DETECT_ON;
static int  cd_initialized = 0;

static unsigned frame_no;

static unsigned gpu_zero_opcode_frames;
static uint32_t last_gpu_opcount;
static unsigned dsp_zero_opcode_frames;
static uint32_t last_dsp_opcount;

static uint32_t fb_hash_prev;
static unsigned fb_same_hash_frames;

static uint32_t last_cd_fifo_drains;
static unsigned cd_seek_wedge_frames;
/* Sticky: how many times cd_seek_wedge has crossed its threshold since the
 * last CrashDetectReset().  Counted before the log throttle, so a test can
 * ask the watchdog directly instead of grepping the log (issue #799). */
static unsigned cd_seek_wedge_fires;

static unsigned next_heartbeat_frame;

/* Previous heartbeat's hi-res resolve counters, so the line can report a
 * rate for the last window as well as the cumulative one.  Cumulative alone
 * is misleading on a title whose menus run for a thousand frames before any
 * supersampled content exists.
 *
 * `hb_hires_seeded` says whether those snapshots were actually taken.  They
 * are only ever taken by a heartbeat that ran, and heartbeats only run under
 * CRASH_DETECT_VERBOSE -- so if verbose is switched on mid-run the snapshots
 * are still zero while the counters are not, and a delta against them would
 * be cumulative-from-boot wearing a window label.  That is precisely the
 * misreading these counters exist to prevent (AvP: 53.6% cumulative vs 98.2%
 * live), so the first heartbeat seeds instead of reporting. */
static uint64_t hb_prev_hires_hits;
static uint64_t hb_prev_hires_miss_value;
static uint64_t hb_prev_hires_miss_epoch;
static uint64_t hb_prev_hires_miss_nopage;
static int      hb_hires_seeded;

/* Last frame at which each signature fired -- prevents log spam. */
static unsigned last_log_gpu_escape;
static unsigned last_log_dsp_escape;
static unsigned last_log_gpu_wedge;
static unsigned last_log_dsp_wedge;
static unsigned last_log_fb_stall;
static unsigned last_log_cd_seek_wedge;
static unsigned last_log_gpu_runaway;
static unsigned last_log_gpu_go_full;
static unsigned last_log_inframe_blit;

static uint32_t gpu_go_pages[GPU_GO_PAGES_MAX];
static unsigned gpu_go_page_count;

/* Deadlock report state (issue #1310). */
static struct CrashDetectSpin dl_m68k, dl_gpu, dl_dsp;
static unsigned dl_fb_frames;      /* frames the picture has not changed */
static uint32_t dl_fb_prev;        /* hash of the last presented frame */
static uint32_t dl_last_joy_reads;
static uint32_t dl_last_cd_drains;
static int      dl_fired;          /* reported; re-armed by any progress */
static unsigned dl_fires;          /* reports since the last reset (tests) */
int             crashDetectPollWatch; /* see crash_detect.h */
static unsigned last_log_deadlock;

/* Emulated time at the last reset, so "cycle N" counts from load/reset
 * (JaguarClockUs() runs from core init). */
static double   clock_base_us;

/* ---------- helpers ---------- */

static uint32_t pc_canonical(uint32_t pc)
{
   return pc & PC_ALIAS_MASK;
}

static int gpu_pc_in_local(uint32_t pc)
{
   return (pc >= GPU_LOCAL_LO && pc <= GPU_LOCAL_HI);
}

static int dsp_pc_in_local(uint32_t pc)
{
   return (pc >= DSP_LOCAL_LO && pc <= DSP_LOCAL_HI);
}

static int gpu_pc_valid(uint32_t pc)
{
   pc = pc_canonical(pc);
   if (pc <= MAPPED_CODE_HI) return 1;
   if (gpu_pc_in_local(pc)) return 1;
   return 0;
}

static int dsp_pc_valid(uint32_t pc)
{
   /* Takes the RAW dsp_pc -- deliberately not pc_canonical(), unlike
    * gpu_pc_valid.  The 24-bit alias argument holds for GPU fetch and the
    * 68K bus, but DSPExec's own PC-escape bail-out (dsp.c) tests the
    * unmasked dsp_pc against exactly this predicate and drains the slice
    * without fetching, so a DSP PC with high-byte garbage executes
    * nothing: it is an escape by the core's own definition.  Masking hid
    * Music Demo's HLE runaway to $C1903000 (#853), which an interrupt
    * kept re-entering, so dsp_wedge never fired either.  DSP still has
    * no gpu_runaway twin -- a jump into a main-RAM data buffer is
    * invisible here. */
   if (pc <= MAPPED_CODE_HI) return 1;
   if (dsp_pc_in_local(pc)) return 1;
   return 0;
}

/* True when this (already canonical) PC sits in a window the GPU was
 * started at.  Local RAM is always a legal start; main-RAM programs are
 * legal in [start_page, start_page + GPU_GO_WINDOW). */
static int gpu_pc_in_start_page(uint32_t pc)
{
   unsigned i;
   uint32_t start;

   if (gpu_pc_in_local(pc))
      return 1;

   for (i = 0; i < gpu_go_page_count; i++)
   {
      start = gpu_go_pages[i];
      if (pc >= start && pc < start + GPU_GO_WINDOW)
         return 1;
   }
   return 0;
}

/* Cheap rolling framebuffer hash.  Sample 256 evenly-spaced pixels --
 * enough entropy to detect a frozen frame, costs 256 ops per frame.
 * We deliberately skip alpha (top byte) so XRGB padding noise doesn't
 * inflate the hash. */
static uint32_t fb_hash(const uint32_t *fb, unsigned w, unsigned h)
{
   uint32_t h32 = 0x9E3779B9u;
   uint32_t total;
   uint32_t step;
   uint32_t i;

   if (!fb || w == 0 || h == 0) return 0;
   total = w * h;
   step  = (total > 256) ? (total / 256) : 1;
   for (i = 0; i < total; i += step)
   {
      uint32_t v = fb[i] & 0x00FFFFFFu;
      h32 ^= v + 0x9E3779B9u + (h32 << 6) + (h32 >> 2);
   }
   return h32;
}

/* Verbose-heartbeat extension: the OP shadow-resolve hit rate.
 *
 * Hi-res has one failure mode that produces no other symptom -- the blitter
 * stores every supersampled block correctly and the OP resolve then discards
 * all of them, putting 0.0000% supersampled pixels on screen with nothing in
 * the log.  Production and delivery are separate failure points; only
 * delivery fails silently.  A low `epoch=` share is the signature, and it has
 * been the answer twice (Doom, Alien vs Predator).
 *
 * Emitted only while hi-res is actually active, so 1x runs stay quiet, and
 * only under CRASH_DETECT_VERBOSE.  Counters are 64-bit and printed through
 * double (%.0f): C89 has no %llu, and `unsigned long` is 32-bit under MSVC,
 * which a long session would overflow. */

/* Everything up to and including the cumulative rate.  The window figure is
 * appended by one of two callers below -- a real percentage, or the literal
 * "n/a", never a number that means something else. */
#define HIRES_RESOLVE_FMT \
   "[CRASH-DETECT] hires_resolve frame=%u N=%dx hits=%.0f misses=%.0f " \
   "(epoch=%.0f value=%.0f nopage=%.0f) rate=%.1f%%"

#define HIRES_RESOLVE_ARGS \
   frame_no, shadowHiresN, (double)hits, (double)misses, \
   (double)m_epoch, (double)m_value, (double)m_nopage, rate

static void hires_resolve_heartbeat(void)
{
   uint64_t hits, m_value, m_epoch, m_nopage, misses, total;
   uint64_t d_hits, d_misses, d_total;
   double   rate, window_rate;
   int      have_window;

   if (!shadowHiresActive)
      return;

   hits     = shadowHiresResolveHits;
   m_value  = shadowHiresResolveMissValue;
   m_epoch  = shadowHiresResolveMissEpoch;
   m_nopage = shadowHiresResolveMissNoPage;
   misses   = m_value + m_epoch + m_nopage;
   total    = hits + misses;
   rate     = total ? (100.0 * (double)hits / (double)total) : 0.0;

   /* Two ways the baseline can be untrustworthy:
    *
    * 1. It was never taken.  Only a heartbeat seeds it and only verbose runs
    *    heartbeats, so switching verbose on mid-run leaves the snapshots at
    *    zero while the counters are already in the millions -- the delta
    *    would then be the cumulative figure under a window label, which is
    *    the exact misreading this line exists to prevent.
    * 2. The counters went backwards.  They and these snapshots reset
    *    independently (ShadowHiresShutdown vs CrashDetectReset).  No live
    *    path zeroes one without the other today -- every ShadowHiresShutdown
    *    call site is in load/unload/deinit and the load path resets the
    *    watchdog afterwards -- but the subtraction below is unsigned, so a
    *    future reordering would otherwise print a 19-digit window_rate.
    *
    * Either way: seed now, say "n/a", and report a true window next time.  A
    * diagnostic that can lie loudly is worse than one that cannot; one that
    * lies quietly is worse than both. */
   have_window = hb_hires_seeded
              && hits     >= hb_prev_hires_hits
              && m_value  >= hb_prev_hires_miss_value
              && m_epoch  >= hb_prev_hires_miss_epoch
              && m_nopage >= hb_prev_hires_miss_nopage;

   if (have_window)
   {
      d_hits   = hits - hb_prev_hires_hits;
      d_misses = (m_value  - hb_prev_hires_miss_value)
               + (m_epoch  - hb_prev_hires_miss_epoch)
               + (m_nopage - hb_prev_hires_miss_nopage);
      d_total  = d_hits + d_misses;

      window_rate = d_total ? (100.0 * (double)d_hits / (double)d_total) : 0.0;

      LOG_INF(HIRES_RESOLVE_FMT " window_rate=%.1f%%\n",
              HIRES_RESOLVE_ARGS, window_rate);
   }
   else
   {
      LOG_INF(HIRES_RESOLVE_FMT " window_rate=n/a (first window)\n",
              HIRES_RESOLVE_ARGS);
   }

   hb_prev_hires_hits        = hits;
   hb_prev_hires_miss_value  = m_value;
   hb_prev_hires_miss_epoch  = m_epoch;
   hb_prev_hires_miss_nopage = m_nopage;
   hb_hires_seeded           = 1;
}

static int may_log(unsigned *last_frame)
{
   if (frame_no - *last_frame < LOG_REPEAT_FRAMES && *last_frame != 0)
      return 0;
   *last_frame = (frame_no == 0) ? 1 : frame_no;
   return 1;
}

/* ---------- bus-level hardware hazard checks (#1310) ----------
 *
 * virtualjaguar_hw_hazards (default off).  System-level counterpart of the
 * RISC delay-slot checks in gpu.c / dsp.c.  Every check here is LOG ONLY,
 * in 'warn' and 'strict' alike: none changes what the emulated machine
 * does, so the option cannot move emulation output or determinism.  Each
 * (processor, kind, PC) is logged once, with the emulated cycle; once the
 * table is full one line says the rest are not.  Sources and status of
 * each check: docs/hw-hazards.md. */

#define BH_SEEN_MAX        64
#define BH_BOOT_GRACE      60       /* frames outside the boot ROM = "play" */
#define BH_DMAEN           0x8000u  /* G_FLAGS / D_FLAGS bit 15 */
#define BH_BUSHI           0x20000000u /* B_CMD bit 29 (JTRM v8 pp.73-75) */
#define BH_GFLAGS_LO       0x00F02100u
#define BH_GFLAGS_HI       0x00F02103u
#define BH_JERRY_LO        0x00F10000u
#define BH_JERRY_HI        0x00F1FFFFu
#define BH_DRAM_HI         0x001FFFFFu  /* $200000-$7FFFFF is unpopulated */
#define BH_CART_LO         0x00800000u
#define BH_CART_HI         0x00DFFEFFu  /* $DFFF00 up is the CD interface */
#define BH_BOOT_LO         0x00E00000u
#define BH_BOOT_HI         0x00E3FFFFu

static uint32_t bh_seen[BH_SEEN_MAX];  /* proc<<28 | kind<<24 | pc */
static unsigned bh_seen_count;
static unsigned bh_count[BUS_HAZARD_KINDS];

/* DSP long store waiting for an external load. */
static int      bh_dsp_store_pending;
static uint32_t bh_dsp_store_pc;
static uint32_t bh_dsp_store_addr;
static uint32_t bh_dsp_store_ops;   /* dsp_exec_opcode_count at the store */

/* "During play": the 68000 has been outside the boot ROM at
 * BH_BOOT_GRACE consecutive frame ends. */
static unsigned bh_boot_frames;
static int      bh_play;

static double emu_cycle(void)
{
   double us = JaguarClockUs() - clock_base_us;
   if (us < 0.0)
      us = 0.0;
   return us * (double)SYSTEM_CLOCK_RATE / 1000000.0;
}

static const char *bh_proc_name(uint32_t who)
{
   switch (who)
   {
      case M68K:    return "68K";
      case GPU:     return "GPU";
      case DSP:     return "DSP";
      case BLITTER: return "blitter";
      default:      return "bus";
   }
}

/* PC of the instruction now running on who.  The GPU/DSP interpreters
 * advance the PC past an instruction before running it (also for the
 * inline delay slot), so the access belongs to PC - 2. */
static uint32_t bh_pc(uint32_t who)
{
   switch (who)
   {
      case M68K: return pcQueue[(pcQPtr - 1) & 0x3FF] & PC_ALIAS_MASK;
      case GPU:  return (GPUGetPC() - 2) & PC_ALIAS_MASK;
      case DSP:  return (DSPGetPC() - 2) & PC_ALIAS_MASK;
      default:   return 0;
   }
}

static void bus_hazard(uint32_t who, uint32_t pc, unsigned kind, const char *what)
{
   unsigned i;
   uint32_t key = ((who & 0xFu) << 28) | ((kind & 0xFu) << 24) | (pc & PC_ALIAS_MASK);

   for (i = 0; i < bh_seen_count && i < BH_SEEN_MAX; i++)
      if (bh_seen[i] == key)
         return;
   if (bh_seen_count > BH_SEEN_MAX)
      return;
   if (bh_seen_count == BH_SEEN_MAX)
   {
      bh_seen_count++;
      LOG_WRN("[hazard] %s $%06X cycle=%.0f: %u places logged; further ones "
              "are not\n", bh_proc_name(who), (unsigned)(pc & PC_ALIAS_MASK),
              emu_cycle(), BH_SEEN_MAX);
      return;
   }
   bh_seen[bh_seen_count++] = key;
   if (kind < BUS_HAZARD_KINDS)
      bh_count[kind]++;
   LOG_WRN("[hazard] %s $%06X cycle=%.0f: %s\n", bh_proc_name(who),
           (unsigned)(pc & PC_ALIAS_MASK), emu_cycle(), what);
}

void BusHazardReset(void)
{
   unsigned i;
   bh_seen_count = 0;
   for (i = 0; i < BUS_HAZARD_KINDS; i++)
      bh_count[i] = 0;
   bh_dsp_store_pending = 0;
   bh_dsp_store_pc = 0;
   bh_dsp_store_addr = 0;
   bh_dsp_store_ops = 0;
   bh_boot_frames = 0;
   bh_play = 0;
}

void BusHazardStateLoaded(void)
{
   bh_dsp_store_pending = 0;
}

unsigned BusHazardCount(unsigned kind)
{
   return kind < BUS_HAZARD_KINDS ? bh_count[kind] : 0;
}

/* A DSP long store no external load followed. */
static void bh_dsp_store_lost(const char *after)
{
   char what[256];
   bh_dsp_store_pending = 0;
   sprintf(what, "long store to $%06X %s: JERRY's 16-bit bus can "
           "write the second word with the first word's data "
           "(UNCONFIRMED: #1310; cf. HBW GPU/DSP #7)",
           (unsigned)bh_dsp_store_addr, after);
   bus_hazard(DSP, bh_dsp_store_pc, BUS_HAZARD_DSP_LONG_STORE, what);
}

void BusHazardRiscAccess(uint32_t who, uint32_t addr, unsigned size, int write)
{
   uint32_t pc_now;

   if (hwHazards == HAZARDS_OFF)
      return;
   addr &= PC_ALIAS_MASK;

   if (who == DSP)
   {
      /* JERRY's own registers and RAM are not the external bus. */
      if (addr >= BH_JERRY_LO && addr <= BH_JERRY_HI)
         return;
      if (DSPGetFlags() & BH_DMAEN)
         bus_hazard(DSP, bh_pc(DSP), BUS_HAZARD_DSP_DMAEN,
                    "external load/store with D_FLAGS DMAEN set: the DSP can "
                    "hang until reset (HBW p.2 #4; SWR p.81: must not be set)");
      if (write)
      {
         if (bh_dsp_store_pending)
         {
            /* JaguarWriteLong splits a long outside DRAM into two word
             * writes: the same instruction, not a second store. */
            if (dsp_exec_opcode_count == bh_dsp_store_ops)
               return;
            bh_dsp_store_lost("followed by another external store, not a load");
         }
         /* Every long store that leaves JERRY on its 16-bit bus: DRAM,
          * cartridge space and TOM (HBW GPU/DSP #7 names no region).
          * Not $200000-$7FFFFF: JaguarWriteLong discards it there, so
          * nothing is written. */
         if (size == 4 && (addr <= BH_DRAM_HI || addr >= BH_CART_LO))
         {
            bh_dsp_store_pending = 1;
            bh_dsp_store_pc = bh_pc(DSP);
            bh_dsp_store_addr = addr;
            bh_dsp_store_ops = dsp_exec_opcode_count;
         }
         return;
      }
      bh_dsp_store_pending = 0;
   }
   else if (who == GPU)
   {
      if ((GPUGetFlags() & BH_DMAEN) && TOMOPLineActive())
         bus_hazard(GPU, bh_pc(GPU), BUS_HAZARD_GPU_DMAEN_ACTIVE,
                    "external load/store with G_FLAGS DMAEN set during active "
                    "display: no master may outrank the Object Processor "
                    "(JTRM v8 TOM bug 24, p.138; HBW p.2 #5): horizontal black "
                    "stripes");
      if (write)
         return;
   }
   else
      return;

   /* A GPU or DSP data read of cartridge ROM during play.  Code running
    * from ROM is not a data read and is left out: the interpreters fetch
    * an opcode (also a delay slot's) with a word read at the PC before
    * advancing it, and MOVEI reads its immediate as two word reads at the
    * PC and PC + 2 (gpu.c / dsp.c *_opcode_movei).  Exactly those shapes,
    * nothing near them: a load of data next to the code still counts.
    * CD titles keep the CD BIOS cartridge there and are left out too. */
   if (!bh_play || bootConfig.isCDGame
       || addr < BH_CART_LO || addr > BH_CART_HI)
      return;
   pc_now = ((who == GPU) ? GPUGetPC() : DSPGetPC()) & PC_ALIAS_MASK;
   if (size == 2 && (addr == pc_now || addr == pc_now + 2))
      return;
   {
      char what[160];
      sprintf(what, "data read of cartridge ROM ($%06X) during play "
              "(UNCONFIRMED: #1310, no Atari document found)", (unsigned)addr);
      bus_hazard(who, bh_pc(who), BUS_HAZARD_RISC_CART_READ, what);
   }
}

void BusHazardM68KRead(uint32_t addr, uint32_t pc)
{
   if (hwHazards == HAZARDS_OFF)
      return;
   addr &= PC_ALIAS_MASK;
   if (addr >= BH_GFLAGS_LO && addr <= BH_GFLAGS_HI)
      bus_hazard(M68K, pc, BUS_HAZARD_68K_GFLAGS,
                 "68000 read of G_FLAGS ($F02100), reported to hang consoles "
                 "(UNCONFIRMED: #1310, no Atari document found)");
}

void BusHazardBlit(uint32_t who, uint32_t b_cmd, uint32_t b_count,
                   uint32_t dst_flags, uint32_t dst_x)
{
   if (hwHazards == HAZARDS_OFF)
      return;
   if ((b_cmd & BH_BUSHI) && TOMOPLineActive())
      bus_hazard(who, bh_pc(who), BUS_HAZARD_BUSHI_ACTIVE,
                 "blit started with B_CMD BUSHI set during active display: no "
                 "master may outrank the Object Processor (JTRM v8 TOM bug 24, "
                 "p.138; HBW p.2 #5): horizontal black stripes");
   if (CrashDetectBlitNeverEnds(b_count, dst_flags, dst_x))
      bus_hazard(who, bh_pc(who), BUS_HAZARD_BLIT_NEVER_ENDS,
                 "phrase-mode blit below 8bpp: the inner counter never "
                 "decrements, the blit never ends and the blitter stays busy "
                 "until reset (INNER.NET; #800)");
}

/* DMAEN (bit 15) going from clear to set while the OP is inside its
 * active window.  The GPU check above (4b) fires on the bus transfers it
 * then makes; this one names the write that raised the priority, so a
 * program that sets the bit during active display is reported even if
 * no external access follows before the window ends.  The DSP at DMA
 * priority also outranks the OP (JTRM v8 bus priority list). */
void BusHazardFlagsWrite(uint32_t chip, uint32_t old_flags, uint32_t new_flags,
                         uint32_t who)
{
   if (hwHazards == HAZARDS_OFF)
      return;
   if ((old_flags & BH_DMAEN) || !(new_flags & BH_DMAEN))
      return;
   if (who == DEBUGGER || !TOMOPLineActive())
      return;
   if (chip == GPU)
      bus_hazard(who, bh_pc(who), BUS_HAZARD_GPU_DMAEN_SET_ACTIVE,
                 "G_FLAGS DMAEN set during active display: no master may "
                 "outrank the Object Processor (JTRM v8 TOM bug 24, p.138; "
                 "HBW p.2 #5): horizontal black stripes");
   else if (chip == DSP)
      bus_hazard(who, bh_pc(who), BUS_HAZARD_DSP_DMAEN_SET_ACTIVE,
                 "D_FLAGS DMAEN set during active display: the DSP at DMA "
                 "priority outranks the Object Processor (JTRM v8 TOM bug 24, "
                 "p.138), and its external loads/stores can hang it (HBW p.2 "
                 "#4)");
}

void BusHazardFrameTick(void)
{
   uint32_t pc;

   if (hwHazards == HAZARDS_OFF)
      return;
   if (bh_dsp_store_pending)
      bh_dsp_store_lost("with no external load after it by the end of the frame");
   if (!bh_play)
   {
      pc = m68k_get_reg(NULL, M68K_REG_PC) & PC_ALIAS_MASK;
      if (pc >= BH_BOOT_LO && pc <= BH_BOOT_HI)
         bh_boot_frames = 0;
      else if (++bh_boot_frames >= BH_BOOT_GRACE)
         bh_play = 1;
   }
}

/* ---------- deadlock report (#1310) ---------- */

static void dl_poll_clear(struct CrashDetectSpin *s)
{
   s->poll_n = 0;
   s->poll_more = 0;
   s->poll_changed = 0;
}

void CrashDetectPollNote(struct CrashDetectSpin *s, uint32_t pc,
                         uint32_t addr, unsigned size, uint32_t val)
{
   unsigned i;
   uint32_t d;

   if (s->state != CD_DL_SPIN)
      return;
   /* Near the anchor, as before, or near the loop's sampled code: the
    * anchor is the streak's first sample, which may be one end of the
    * loop.  Past the sampled code only half a window counts, so a
    * handler just beyond a long loop is not taken for its read. */
   d = (pc > s->anchor) ? pc - s->anchor : s->anchor - pc;
   if (d > DL_SPIN_SPAN)
   {
      d = (pc < s->lo) ? s->lo - pc : (pc > s->hi) ? pc - s->hi : 0;
      if (d > DL_SPIN_SPAN / 2)
         return;            /* not the loop: an interrupt handler, say */
   }
   for (i = 0; i < s->poll_n; i++)
   {
      /* A byte and a word read of one address are two entries: $12 and
       * $1234 are the same memory, not a value that moved. */
      if (s->poll_addr[i] == addr && s->poll_size[i] == size)
      {
         if (s->poll_val[i] != val)
         {
            s->poll_val[i] = val;
            s->poll_changed = 1;
         }
         return;
      }
   }
   if (s->poll_n < CD_DL_POLL_MAX)
   {
      s->poll_addr[s->poll_n] = addr;
      s->poll_size[s->poll_n] = (uint8_t)size;
      s->poll_val[s->poll_n] = val;
      s->poll_n++;
   }
   else
      s->poll_more = 1;     /* past the table: not kept, so not counted */
}

void CrashDetectPollRead(uint32_t who, uint32_t addr, unsigned size, uint32_t val)
{
   uint32_t pc;

   addr &= PC_ALIAS_MASK;
   switch (who)
   {
      case M68K:
         /* Instruction start.  Fetches never get here (jaguar.c
          * m68k_fetch_* / m68kFetchIn), so a data read next to the code
          * is kept. */
         pc = pcQueue[(pcQPtr - 1) & 0x3FF] & PC_ALIAS_MASK;
         /* Above the loop's interrupt mask: an interrupt handler is
          * running.  Its read is not the loop's even when the handler
          * sits within reach of the loop's code (Qodo on #1335). */
         if (((m68k_get_reg(NULL, M68K_REG_SR) >> 8) & 7) > dl_m68k.ipl)
            return;
         CrashDetectPollNote(&dl_m68k, pc, addr, size, val);
         break;
      case GPU:
      case DSP:
         /* Code running outside local RAM: the opcode fetch (word at the
          * PC) and MOVEI's immediate (words at the PC and PC + 2), as in
          * the cartridge-read hazard check. */
         pc = ((who == GPU) ? GPUGetPC() : DSPGetPC()) & PC_ALIAS_MASK;
         if (size == 2 && (addr == pc || addr == pc + 2))
            return;
         /* IMASK set: the interrupt handler is running.  Its read is not
          * the loop's, however close the two sit (the handlers start
          * local RAM, often just before the main code), so a counter it
          * bumps does not pass for the loop's moving value (Qodo on
          * #1335).  So is the read of the instruction still in flight
          * behind the handler's own IMASK-clearing flags store: that store
          * has not retired, so the slot is the handler's and runs masked. */
         if (((who == GPU) ? GPUGetFlags() : DSPGetFlags()) & 0x08)
            return;
         if ((who == GPU) ? GPUIMaskClearPending() : DSPIMaskClearPending())
            return;
         CrashDetectPollNote((who == GPU) ? &dl_gpu : &dl_dsp, pc, addr, size, val);
         break;
      default:
         break;
   }
}

int CrashDetectSpinFrame(struct CrashDetectSpin *s, int running, int issued,
                         int stopped_insn, uint32_t pc)
{
   int state;
   uint32_t d;

   state = stopped_insn ? CD_DL_STOP_INSN
         : !running     ? CD_DL_STOPPED
         : !issued      ? CD_DL_NO_ISSUE
         : CD_DL_SPIN;

   if (state != CD_DL_SPIN)
   {
      if (s->state != state)
      {
         s->streak = 0;
         s->outside = 0;
      }
      dl_poll_clear(s);
      s->state = state;
      s->anchor = s->lo = s->hi = pc;
      s->streak++;
      return 1;
   }

   /* Running and issuing: spinning in one place, or progressing. */
   if (s->state != CD_DL_SPIN || s->streak == 0)
   {
      s->state = CD_DL_SPIN;
      s->anchor = s->lo = s->hi = pc;
      s->streak = 1;
      s->outside = 0;
      dl_poll_clear(s);
      return 1;
   }
   d = (pc > s->anchor) ? pc - s->anchor : s->anchor - pc;
   if (d > DL_SPIN_SPAN)
   {
      s->outside++;
      if (s->outside * 4 > s->streak)
      {
         s->state = CD_DL_PROGRESS;
         s->anchor = s->lo = s->hi = pc;
         s->streak = 0;
         s->outside = 0;
         dl_poll_clear(s);
         return 0;
      }
   }
   else if (pc < s->lo)
      s->lo = pc;
   else if (pc > s->hi)
      s->hi = pc;
   s->streak++;
   return 1;
}

#define DL_DESC_MAX 320

/* strcat into one of deadlock_frame's DL_DESC_MAX line buffers, bounded. */
static void dl_cat(char *out, const char *s)
{
   size_t n = strlen(out);

   if (n + 1 < DL_DESC_MAX)
      snprintf(out + n, DL_DESC_MAX - n, "%s", s);
}

/* What a spinning processor was seen to read: ", polls $A=$V, $B=$W" (the
 * values did not change while watched), or that no read was seen. */
static void dl_describe_polls(char *out, const struct CrashDetectSpin *s, int risc)
{
   unsigned i, shown;

   if (s->poll_n == 0)
   {
      dl_cat(out, risc
             ? ", no read seen on the bus (polls its own local RAM or registers)"
             : ", no data read seen (a branch-to-self or similar)");
      return;
   }
   dl_cat(out, ", polls");
   shown = s->poll_n < CD_DL_POLL_SHOW ? s->poll_n : CD_DL_POLL_SHOW;
   for (i = 0; i < shown; i++)
   {
      char item[32];
      sprintf(item, "%s $%06X=$%X", i ? "," : "", (unsigned)s->poll_addr[i],
              (unsigned)s->poll_val[i]);
      dl_cat(out, item);
   }
   if (s->poll_more)
   {
      /* At least one address past the table, how many is not known. */
      char item[32];
      sprintf(item, " and over %u more", s->poll_n - shown);
      dl_cat(out, item);
   }
   else if (s->poll_n > shown)
   {
      char item[32];
      sprintf(item, " and %u more", s->poll_n - shown);
      dl_cat(out, item);
   }
   dl_cat(out, " (unchanged)");
}

static void dl_describe(char *out, const char *name, const struct CrashDetectSpin *s,
                        uint32_t pc, int risc, uint32_t flags)
{
   switch (s->state)
   {
      case CD_DL_STOPPED:
         sprintf(out, "%s pc=$%06X stopped (GO clear)", name, (unsigned)pc);
         break;
      case CD_DL_NO_ISSUE:
         sprintf(out, "%s pc=$%06X running, no instruction issued "
                 "(waits on the bus or single-step)", name, (unsigned)pc);
         break;
      case CD_DL_STOP_INSN:
         sprintf(out, "%s pc=$%06X STOP, waits on an interrupt", name, (unsigned)pc);
         break;
      default:
         if (risc)
            sprintf(out, "%s pc=$%06X running, semaphore/poll loop near $%06X "
                    "(imask=%u)", name, (unsigned)pc, (unsigned)s->anchor,
                    (unsigned)((flags >> 3) & 1u));
         else
            sprintf(out, "%s pc=$%06X running, semaphore/poll loop near $%06X",
                    name, (unsigned)pc, (unsigned)s->anchor);
         dl_describe_polls(out, s, risc);
         break;
   }
}

static void dl_rearm(void)
{
   dl_m68k.streak = dl_gpu.streak = dl_dsp.streak = 0;
   dl_m68k.outside = dl_gpu.outside = dl_dsp.outside = 0;
   dl_m68k.state = dl_gpu.state = dl_dsp.state = CD_DL_PROGRESS;
   dl_poll_clear(&dl_m68k);
   dl_poll_clear(&dl_gpu);
   dl_poll_clear(&dl_dsp);
   dl_fired = 0;
   crashDetectPollWatch = 0;
}

/* One frame of the deadlock report.  Picture frozen AND no processor
 * making progress for DEADLOCK_FRAMES: one line naming every processor's
 * state.  A title polling the pads, or a CD transfer moving, is waiting
 * on something outside the console and counts as progress. */
static void deadlock_frame(const uint32_t *fb, uint32_t fb_hash_now,
                           uint32_t m68k_pc, uint32_t gpu_pc_now, int gpu_running,
                           int gpu_issued, uint32_t dsp_pc_now, int dsp_running,
                           int dsp_issued)
{
   int idle;
   unsigned shortest, ipl;
   uint32_t cd_starts, cd_dones, cd_drains;
   char m68k_s[DL_DESC_MAX], gpu_s[DL_DESC_MAX], dsp_s[DL_DESC_MAX];

   /* No picture this frame (presentation skipped: run-ahead's hidden
    * frames, fast-forward): no evidence either way.  The frame counts for
    * neither the processor streaks nor the frozen-picture count, so a
    * report rests on 300 frames whose picture was checked, never on a
    * frozen-picture count carried over a skipped run.  What happened in
    * it is not lost: a changed poll value, a pad read or a CD FIFO move is
    * seen at the next presented frame. */
   if (!fb)
      return;

   ipl   = (m68k_get_reg(NULL, M68K_REG_SR) >> 8) & 7;
   idle  = CrashDetectSpinFrame(&dl_m68k, 1, 1, (int)m68k_is_stopped(), m68k_pc);
   /* The loop's interrupt mask: the lowest at this streak's frame ends,
    * so a frame that ended inside an interrupt handler does not raise
    * it.  A new streak starts from this frame's. */
   if (dl_m68k.streak <= 1 || ipl < dl_m68k.ipl)
      dl_m68k.ipl = ipl;
   idle &= CrashDetectSpinFrame(&dl_gpu, gpu_running, gpu_issued, 0, gpu_pc_now);
   idle &= CrashDetectSpinFrame(&dl_dsp, dsp_running, dsp_issued, 0, dsp_pc_now);

   /* A watched loop read a value that changed (a timer, a frame counter an
    * interrupt handler bumps): it waits on something that moves. */
   if (dl_m68k.poll_changed || dl_gpu.poll_changed || dl_dsp.poll_changed)
      idle = 0;

   if (joystickReadCount != dl_last_joy_reads)
   {
      dl_last_joy_reads = joystickReadCount;
      idle = 0;
   }
   if (bootConfig.isCDGame)
   {
      CDROMDiagGetSeekWedgeState(&cd_starts, &cd_dones, &cd_drains);
      if (cd_drains != dl_last_cd_drains)
      {
         dl_last_cd_drains = cd_drains;
         idle = 0;
      }
   }
   /* Against the last presented frame (fb_hash_prev is 0 after a
    * skipped one). */
   if (fb_hash_now == dl_fb_prev)
      dl_fb_frames++;
   else
      dl_fb_frames = 0;
   dl_fb_prev = fb_hash_now;

   if (!idle || dl_fb_frames == 0)
   {
      dl_rearm();
      return;
   }

   shortest = dl_m68k.streak;
   if (dl_gpu.streak < shortest) shortest = dl_gpu.streak;
   if (dl_dsp.streak < shortest) shortest = dl_dsp.streak;
   if (dl_fired)
      return;
   if (shortest + DL_WATCH_FRAMES >= DEADLOCK_FRAMES
       && dl_fb_frames + DL_WATCH_FRAMES >= DEADLOCK_FRAMES)
      crashDetectPollWatch = 1;
   if (shortest < DEADLOCK_FRAMES || dl_fb_frames < DEADLOCK_FRAMES)
      return;
   /* Held by the log throttle (an earlier report not long ago): not
    * latched, so the report is made once the throttle allows it, if the
    * deadlock lasts that long. */
   if (!may_log(&last_log_deadlock))
      return;
   dl_fired = 1;
   dl_fires++;
   crashDetectPollWatch = 0;   /* one report; stop watching until re-armed */

   dl_describe(m68k_s, "68K", &dl_m68k, m68k_pc, 0, 0);
   dl_describe(gpu_s, "GPU", &dl_gpu, gpu_pc_now, 1, GPUGetFlags());
   dl_describe(dsp_s, "DSP", &dl_dsp, dsp_pc_now, 1, DSPGetFlags());
   LOG_ERR("[CRASH-DETECT] deadlock: Deadlock at cycle %.0f frame=%u: no "
           "processor made progress for %u frames and the picture is frozen; "
           "%s; %s; %s; blitter %s\n",
           emu_cycle(), frame_no, shortest, m68k_s, gpu_s, dsp_s,
           BlitterIsHung() ? "hung (never-ending blit, busy until reset)" : "idle");
   VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, m68k_pc, gpu_pc_now, 0, "deadlock");
}

/* ---------- public API ---------- */

void CrashDetectInit(void)
{
   cd_initialized = 1;
   CrashDetectReset();
}

void CrashDetectReset(void)
{
   frame_no = 0;
   gpu_zero_opcode_frames = 0;
   last_gpu_opcount = 0;
   dsp_zero_opcode_frames = 0;
   last_dsp_opcount = 0;
   fb_hash_prev = 0;
   fb_same_hash_frames = 0;
   last_cd_fifo_drains = 0;
   cd_seek_wedge_frames = 0;
   cd_seek_wedge_fires = 0;
   next_heartbeat_frame = HEARTBEAT_FRAMES;
   hb_prev_hires_hits = 0;
   hb_prev_hires_miss_value = 0;
   hb_prev_hires_miss_epoch = 0;
   hb_prev_hires_miss_nopage = 0;
   hb_hires_seeded = 0;
   last_log_gpu_escape = 0;
   last_log_dsp_escape = 0;
   last_log_gpu_wedge = 0;
   last_log_dsp_wedge = 0;
   last_log_fb_stall = 0;
   last_log_cd_seek_wedge = 0;
   last_log_gpu_runaway = 0;
   last_log_gpu_go_full = 0;
   last_log_inframe_blit = 0;
   gpu_go_page_count = 0;
   memset(&dl_m68k, 0, sizeof(dl_m68k));
   memset(&dl_gpu, 0, sizeof(dl_gpu));
   memset(&dl_dsp, 0, sizeof(dl_dsp));
   dl_m68k.state = dl_gpu.state = dl_dsp.state = CD_DL_PROGRESS;
   dl_fb_frames = 0;
   dl_fb_prev = 0;
   dl_last_joy_reads = joystickReadCount;
   dl_last_cd_drains = 0;
   dl_fired = 0;
   dl_fires = 0;
   crashDetectPollWatch = 0;
   last_log_deadlock = 0;
   clock_base_us = JaguarClockUs();
   BusHazardReset();
}

void CrashDetectStateLoaded(void)
{
   uint32_t cd_starts, cd_dones, cd_drains;

   dl_rearm();
   dl_fb_frames = 0;
   dl_last_joy_reads = joystickReadCount;
   if (bootConfig.isCDGame)
   {
      CDROMDiagGetSeekWedgeState(&cd_starts, &cd_dones, &cd_drains);
      dl_last_cd_drains = cd_drains;
   }
   BusHazardStateLoaded();
}

void CrashDetectNoteGPUGo(uint32_t pc)
{
   unsigned i;
   uint32_t page;

   pc = pc_canonical(pc);
   if (gpu_pc_in_local(pc))
      return;

   page = pc & GPU_GO_PAGE_MASK;
   for (i = 0; i < gpu_go_page_count; i++)
   {
      if (gpu_go_pages[i] == page)
         return;
   }
   if (gpu_go_page_count >= GPU_GO_PAGES_MAX)
   {
      if (may_log(&last_log_gpu_go_full))
         LOG_WRN("[CRASH-DETECT] gpu_go_pages full (%u); later GO $%08X dropped\n",
                 GPU_GO_PAGES_MAX, pc);
      return;
   }
   gpu_go_pages[gpu_go_page_count++] = page;
}

int CrashDetectBlitIsAbsurd(uint32_t b_count)
{
   uint32_t inner = inframe_blit_inner(b_count);
   uint32_t outer = inframe_blit_outer(b_count);

   /* Compared without forming the product, which would not fit in 32 bits. */
   return outer > INFRAME_BLIT_PIXELS_MAX / inner;
}

/* A blit whose first inner loop can never end (issue #800).  The
 * predicate is the blitter's own (BlitterNeverEnds, src/tom/blitter_mmio.c,
 * where the INNER.NET derivation lives), so the watchdog, the dispatch
 * path and the accurate engine cannot drift apart. */
int CrashDetectBlitNeverEnds(uint32_t b_count, uint32_t dst_flags, uint32_t dst_x)
{
   return BlitterNeverEnds(b_count, dst_flags, dst_x);
}

void CrashDetectNoteBlit(uint32_t b_count, uint32_t b_cmd, uint32_t a1_base,
                         uint32_t dst_flags, uint32_t dst_x)
{
   int never_ends;

   if (!cd_initialized || cd_mode == CRASH_DETECT_OFF)
      return;
   never_ends = CrashDetectBlitNeverEnds(b_count, dst_flags, dst_x);
   if (!never_ends && !CrashDetectBlitIsAbsurd(b_count))
      return;
   if (!may_log(&last_log_inframe_blit))
      return;
   if (never_ends)
   {
      LOG_ERR("[CRASH-DETECT] inframe_hang frame=%u where=blitter b_count=$%08X "
              "never_ends=1%s dst_flags=$%08X dst_x=%u b_cmd=$%08X a1_base=$%08X "
              "gpu_pc=$%08X gpu_run=%d dsp_pc=$%08X dsp_run=%d m68k_pc=$%06X "
              "(phrase-mode blit below 8bpp: the inner counter never "
              "decrements; the emulated blitter stays hung until reset)\n",
              frame_no + 1, b_count,
              BlitterNeverEndsApprox(b_cmd) ? " approx=1" : "",
              dst_flags, (unsigned)(dst_x & 0xFFFFu),
              b_cmd, a1_base, pc_canonical(gpu_pc), (int)GPUIsRunning(),
              pc_canonical(dsp_pc), (int)DSPIsRunning(),
              (unsigned)(m68k_get_reg(NULL, M68K_REG_PC) & PC_ALIAS_MASK));
      VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no + 1, b_count, 0, 0, "inframe_hang");
      return;
   }
   LOG_ERR("[CRASH-DETECT] inframe_hang frame=%u where=blitter b_count=$%08X "
           "pixels=%.0f b_cmd=$%08X a1_base=$%08X gpu_pc=$%08X gpu_run=%d "
           "dsp_pc=$%08X dsp_run=%d m68k_pc=$%06X (blit runs synchronously; "
           "the frame may never complete)\n",
           frame_no + 1, b_count,
           (double)inframe_blit_inner(b_count)
              * (double)inframe_blit_outer(b_count),
           b_cmd, a1_base, pc_canonical(gpu_pc), (int)GPUIsRunning(),
           pc_canonical(dsp_pc), (int)DSPIsRunning(),
           (unsigned)(m68k_get_reg(NULL, M68K_REG_PC) & PC_ALIAS_MASK));
   VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no + 1, b_count, 0, 0, "inframe_hang");
}

unsigned CrashDetectDeadlockFires(void)
{
   return dl_fires;
}

void CrashDetectSetMode(int mode)
{
   if (mode < CRASH_DETECT_OFF || mode > CRASH_DETECT_VERBOSE) mode = CRASH_DETECT_ON;
   cd_mode = mode;
}

int CrashDetectCDSeekWedgeFrame(uint32_t seek_starts, uint32_t seek_dones,
                                uint32_t fifo_drains, uint32_t last_fifo_drains,
                                int processor_running, uint8_t butch_int,
                                uint8_t i2s_ctrl)
{
   if (seek_starts == 0 || fifo_drains != last_fifo_drains || !processor_running)
      return 0;
   /* Shape (a): the seek-complete response never arrived. */
   if (seek_starts != seek_dones)
      return 1;
   /* Shape (b): seeks done, but the game still has a FIFO transfer open
    * (interrupts armed, FIFO data enabled) and no drain has happened. */
   return (butch_int & CD_BUTCH_FIFO_XFER_IRQS) == CD_BUTCH_FIFO_XFER_IRQS
       && (i2s_ctrl & CD_I2S_FIFO_ENABLE) != 0;
}

unsigned CrashDetectCDSeekWedgeFires(void)
{
   return cd_seek_wedge_fires;
}

unsigned CrashDetectCDSeekWedgeStreak(void)
{
   return cd_seek_wedge_frames;
}

void CrashDetectFrameTick(const uint32_t *fb, unsigned w, unsigned h)
{
   uint32_t cur_gpu_pc;
   uint32_t cur_dsp_pc;
   int      gpu_running;
   int      dsp_running;
   uint32_t cur_fb_hash;
   uint32_t cd_seek_starts;
   uint32_t cd_seek_dones;
   uint32_t cd_fifo_drains;
   uint8_t  cd_butch_int;
   uint8_t  cd_i2s_ctrl;

   if (!cd_initialized) return;
   /* Hazard checks follow virtualjaguar_hw_hazards, not the watchdog mode. */
   BusHazardFrameTick();
   if (cd_mode == CRASH_DETECT_OFF) return;

   frame_no++;

   cur_gpu_pc = pc_canonical(gpu_pc);
   cur_dsp_pc = pc_canonical(dsp_pc);
   gpu_running = GPUIsRunning();
   dsp_running = DSPIsRunning();
   cur_fb_hash = fb_hash(fb, w, h);

   /* ---- Deadlock report (#1310).  Before the wedge blocks below, which
    * advance last_*_opcount. */
   deadlock_frame(fb, cur_fb_hash,
                  m68k_get_reg(NULL, M68K_REG_PC) & PC_ALIAS_MASK,
                  cur_gpu_pc, gpu_running,
                  gpu_exec_opcode_count != last_gpu_opcount,
                  cur_dsp_pc, dsp_running,
                  dsp_exec_opcode_count != last_dsp_opcount);

   /* ---- GPU PC escape ---- */
   if (gpu_running && !gpu_pc_valid(cur_gpu_pc))
   {
      if (may_log(&last_log_gpu_escape))
      {
         LOG_ERR("[CRASH-DETECT] gpu_pc_escape frame=%u pc=$%08X (valid: $0-$E3FFFF or $F03000-$F03FFF)\n",
                 frame_no, cur_gpu_pc);
         VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cur_gpu_pc, 0, 0, "gpu_pc_escape");
      }
   }

   /* ---- GPU runaway: executing outside local RAM and outside any
    * page the GPU was ever started at.  A data-buffer spin in main RAM
    * is a valid mapped address, so gpu_pc_escape never fires for it
    * (Defender 2000 @ 3x, issue #461). */
   if (gpu_running && gpu_pc_valid(cur_gpu_pc)
       && !gpu_pc_in_start_page(cur_gpu_pc))
   {
      if (may_log(&last_log_gpu_runaway))
      {
         LOG_ERR("[CRASH-DETECT] gpu_runaway frame=%u pc=$%08X (not local RAM, not a GPU-GO page)\n",
                 frame_no, cur_gpu_pc);
         VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cur_gpu_pc, 0, 0, "gpu_runaway");
      }
   }

   /* ---- DSP PC escape ---- */
   if (dsp_running && !dsp_pc_valid(dsp_pc))
   {
      if (may_log(&last_log_dsp_escape))
      {
         LOG_ERR("[CRASH-DETECT] dsp_pc_escape frame=%u pc=$%08X (valid: $0-$E3FFFF or $F1B000-$F1CFFF)\n",
                 frame_no, dsp_pc);
         VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, dsp_pc, 0, 0, "dsp_pc_escape");
      }
   }

   /* ---- GPU wedge: still running, executing NOTHING ----
    * The opcode delta is the whole predicate.  A stable sampled PC is NOT
    * required: it aliases on healthy spin loops (see the extern block at
    * the top of this file), and requiring it can mask a real zero-opcode
    * wedge whose PC moves anyway (e.g. an external G_PC write while the
    * core executes nothing). */
   if (gpu_running && gpu_exec_opcode_count == last_gpu_opcount)
   {
      gpu_zero_opcode_frames++;
      if (gpu_zero_opcode_frames == WEDGE_FRAMES_GPU
          && may_log(&last_log_gpu_wedge))
      {
         LOG_WRN("[CRASH-DETECT] gpu_wedge frame=%u pc=$%08X running but 0 opcodes for %u frames\n",
                 frame_no, cur_gpu_pc, WEDGE_FRAMES_GPU);
         VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cur_gpu_pc, 0, 0, "gpu_wedge");
      }
   }
   else
   {
      gpu_zero_opcode_frames = 0;
   }
   last_gpu_opcount = gpu_exec_opcode_count;

   /* ---- DSP wedge: same rule as the GPU.  (The old sampled-PC-only
    * predicate is also why WEDGE_FRAMES_DSP grew to 600: audio engines
    * idle in JR loops that alias exactly like Super Burnout's GPU wait.
    * The threshold stays conservative anyway.) ---- */
   if (dsp_running && dsp_exec_opcode_count == last_dsp_opcount)
   {
      dsp_zero_opcode_frames++;
      if (dsp_zero_opcode_frames == WEDGE_FRAMES_DSP
          && may_log(&last_log_dsp_wedge))
      {
         LOG_WRN("[CRASH-DETECT] dsp_wedge frame=%u pc=$%08X running but 0 opcodes for %u frames\n",
                 frame_no, cur_dsp_pc, WEDGE_FRAMES_DSP);
         VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cur_dsp_pc, 0, 0, "dsp_wedge");
      }
   }
   else
   {
      dsp_zero_opcode_frames = 0;
   }
   last_dsp_opcount = dsp_exec_opcode_count;

   /* ---- Video stall: framebuffer hash unchanged while a processor is
    * running AND that processor is not in a healthy spin.  GPU: local
    * RAM or a recorded GO window (same predicate as gpu_runaway).
    * DSP: local RAM only (no start-page table).  A still image with
    * the GPU looping in a program it was started at is not a crash. */
   {
      int gpu_healthy_spin;
      int dsp_healthy_spin;
      int stalled_processor;

      gpu_healthy_spin = gpu_running && gpu_pc_in_start_page(cur_gpu_pc)
            && gpu_zero_opcode_frames == 0;
      dsp_healthy_spin = dsp_running && dsp_pc_in_local(cur_dsp_pc)
            && dsp_zero_opcode_frames == 0;
      stalled_processor = (gpu_running && !gpu_healthy_spin)
            || (dsp_running && !dsp_healthy_spin);

      if (fb && cur_fb_hash == fb_hash_prev && stalled_processor)
      {
         fb_same_hash_frames++;
         if (fb_same_hash_frames == STALL_FRAMES_FB
             && may_log(&last_log_fb_stall))
         {
            LOG_WRN("[CRASH-DETECT] video_stall frame=%u fb_hash=$%08X unchanged for %u frames "
                    "gpu_pc=$%08X gpu_run=%d dsp_pc=$%08X dsp_run=%d\n",
                    frame_no, cur_fb_hash, STALL_FRAMES_FB,
                    cur_gpu_pc, gpu_running, cur_dsp_pc, dsp_running);
            VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cur_fb_hash, 0, 0, "video_stall");
         }
      }
      else
      {
         fb_same_hash_frames = 0;
      }
   }

   /* ---- CD seek wedge: a seek was issued (real-BIOS/BUTCHExec path) but
    * the FIFO drain counter has made no progress for WEDGE_FRAMES_CD_SEEK
    * frames while a processor is still running and the drive still owes
    * data. Gated on cd_seek_starts > 0 so non-CD games (and CD games before
    * their first seek) never evaluate this at all.
    *
    * Catches both CD seek-wedge shapes -- (a) the seek-completion response
    * never arrives (seekDones stays behind seekStarts), and (b) the seek
    * completes but the FIFO continuation dies afterward while the game
    * still has the transfer open. A finished transfer (the game cleared
    * BUTCH bit 0 or I2CNTRL bit 2) is not counted; see
    * CrashDetectCDSeekWedgeFrame(). The ring dump below shows which shape
    * happened. */
   if (bootConfig.isCDGame)
   {
      CDROMDiagGetSeekWedgeState(&cd_seek_starts, &cd_seek_dones, &cd_fifo_drains);
      cd_butch_int = CDROMDiagGetButchIntCtrl();
      cd_i2s_ctrl  = CDROMDiagGetI2SCtrl();

      if (CrashDetectCDSeekWedgeFrame(cd_seek_starts, cd_seek_dones,
                                      cd_fifo_drains, last_cd_fifo_drains,
                                      gpu_running || dsp_running,
                                      cd_butch_int, cd_i2s_ctrl))
      {
         cd_seek_wedge_frames++;
         if (cd_seek_wedge_frames == WEDGE_FRAMES_CD_SEEK)
            cd_seek_wedge_fires++;
         if (cd_seek_wedge_frames == WEDGE_FRAMES_CD_SEEK
             && may_log(&last_log_cd_seek_wedge))
         {
            LOG_WRN("[CRASH-DETECT] cd_seek_wedge frame=%u seek_starts=%u seek_dones=%u "
                    "fifo_drains=%u unchanged for %u frames butch_int=$%02X i2s_ctrl=$%02X gpu_pc=$%08X "
                    "gpu_run=%d dsp_pc=$%08X dsp_run=%d\n",
                    frame_no, cd_seek_starts, cd_seek_dones, cd_fifo_drains,
                    WEDGE_FRAMES_CD_SEEK, (unsigned)cd_butch_int,
                    (unsigned)cd_i2s_ctrl, cur_gpu_pc,
                    gpu_running, cur_dsp_pc, dsp_running);
            VJExtEmit(VJ_EVT_CRASH_WATCHDOG, frame_no, cd_seek_starts, cd_seek_dones, 0, "cd_seek_wedge");
            CDTraceDump();
         }
      }
      else
      {
         cd_seek_wedge_frames = 0;
      }

      last_cd_fifo_drains = cd_fifo_drains;
   }

   /* ---- Verbose heartbeat ---- */
   if (cd_mode == CRASH_DETECT_VERBOSE && frame_no >= next_heartbeat_frame)
   {
      LOG_INF("[CRASH-DETECT] heartbeat frame=%u gpu_pc=$%08X gpu_run=%d "
              "dsp_pc=$%08X dsp_run=%d fb_hash=$%08X\n",
              frame_no, cur_gpu_pc, gpu_running,
              cur_dsp_pc, dsp_running, cur_fb_hash);
      hires_resolve_heartbeat();
      next_heartbeat_frame = frame_no + HEARTBEAT_FRAMES;
   }

   fb_hash_prev = cur_fb_hash;
}
