/* crash_detect.h -- Lightweight runtime watchdog for Jaguar emulation
 * anomalies that look like a "crash" to the user (GPU/DSP PC escape,
 * GPU/DSP wedge, video stall).  Hooks once per frame; cost is a few
 * comparisons + a tiny rolling framebuffer hash, so it's enabled by
 * default in production builds.
 *
 * On detect, fires LOG_WRN/LOG_ERR via vj_log_cb so the signature
 * shows up in any RetroArch log without extra plumbing.  Does not
 * abort -- the core keeps running so users get the full event trace
 * of their session, not just the first trip.
 *
 * Tuning lives at the top of crash_detect.c.
 */

#ifndef CRASH_DETECT_H
#define CRASH_DETECT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Watchdog modes. Set via core option `virtualjaguar_crash_detect`. */
#define CRASH_DETECT_OFF      0
#define CRASH_DETECT_ON       1   /* default -- log on anomaly only */
#define CRASH_DETECT_VERBOSE  2   /* also log periodic heartbeat snapshots */

/* Lifecycle */
void CrashDetectInit(void);
void CrashDetectReset(void);   /* retro_load_game and retro_reset */
/* After a savestate is loaded (retro_unserialize, a user load, not
 * run-ahead's or netplay rollback's per-frame loads): forget the deadlock
 * report's streaks, its fired latch and the bus checks' pending DSP store,
 * which describe the run before the load.  The other watchdogs and the
 * once-per-place hazard log are kept, as before. */
void CrashDetectStateLoaded(void);
void CrashDetectSetMode(int mode);

/* Record G_PC at every GPU GO so gpu_runaway can tell a program the GPU
 * was started at from a jump into a data buffer (issue #461). */
void CrashDetectNoteGPUGo(uint32_t pc);

/* cd_seek_wedge per-frame predicate (issue #741), split out so a unit test
 * can pin it without a disc.  Returns 1 when this frame counts toward the
 * wedge window: a seek has been issued, the FIFO drain counter did not move,
 * a RISC processor is running, and the drive still owes data -- a seek is
 * outstanding, or the game still has a FIFO transfer open: BUTCH master AND
 * FIFO interrupts armed (butch_int = BUTCH low byte) AND I2S FIFO data
 * enabled (i2s_ctrl = I2CNTRL low byte, bit 2).  A game ends a transfer by
 * clearing either one; that idle drive is not a wedge. */
int CrashDetectCDSeekWedgeFrame(uint32_t seek_starts, uint32_t seek_dones,
                                uint32_t fifo_drains, uint32_t last_fifo_drains,
                                int processor_running, uint8_t butch_int,
                                uint8_t i2s_ctrl);

/* Watchdog state for tests (issue #799).  A harness's own pass criteria
 * (PC in RAM, not looping) are all satisfied by a 68K that keeps running
 * its CD service loop while the transfer is dead, so they cannot see a
 * cd_seek_wedge; the watchdog can.  Fires = how many times the wedge
 * crossed its threshold since CrashDetectReset() (sticky, not subject to
 * the log throttle, 0 while the watchdog is disabled); Streak = frames the
 * wedge predicate has held in a row right now. */
unsigned CrashDetectCDSeekWedgeFires(void);
unsigned CrashDetectCDSeekWedgeStreak(void);

/* In-frame hang signature (issue #740).  The blitter runs synchronously
 * inside one register write, so a garbage B_COUNT freezes the host inside
 * retro_run and the per-frame checks never get a turn.  Called at blit
 * dispatch, before either engine runs: logs `inframe_hang` once per
 * LOG_REPEAT window when the blit is absurdly large, then lets it run --
 * log only, no behaviour change.  b_count = B_COUNT ($F0223C); dst_flags
 * and dst_x feed CrashDetectBlitNeverEnds. */
void CrashDetectNoteBlit(uint32_t b_count, uint32_t b_cmd, uint32_t a1_base,
                         uint32_t dst_flags, uint32_t dst_x);

/* Whether a B_COUNT value's pixel count (inner * outer, as the accurate
 * engine executes it) crosses the inframe_hang threshold.  Split out for
 * the unit test. */
int CrashDetectBlitIsAbsurd(uint32_t b_count);

/* Whether the blit's first inner loop can never end (issue #800): phrase
 * mode below 8bpp, where the netlist's inner-counter decrement is
 * dstxp[0] and phrase-aligned X keeps it at zero.  dst_flags = A1_FLAGS
 * (A2_FLAGS when B_CMD.DSTA2), dst_x = that pointer's X.  Split out for the
 * unit test. */
int CrashDetectBlitNeverEnds(uint32_t b_count, uint32_t dst_flags, uint32_t dst_x);

/* ---- Bus-level hardware hazard checks (virtualjaguar_hw_hazards, #1310) ----
 *
 * The system-level counterpart of the RISC delay-slot checks in gpu.c /
 * dsp.c: code shapes the Atari documentation (or console reports) call
 * unreliable on a real console that this core otherwise runs cleanly.
 * Every check is LOG ONLY, in 'warn' and 'strict' alike -- none of them
 * changes what the emulated machine does.  Each (processor, kind, PC) is
 * logged once:
 *    [hazard] <proc> $PC cycle=N: <what>
 * The list, each check's source and its status: docs/hw-hazards.md. */
enum
{
   BUS_HAZARD_DSP_LONG_STORE = 0, /* DSP long store off JERRY, no external load after it */
   BUS_HAZARD_68K_GFLAGS,         /* 68000 read of G_FLAGS ($F02100) */
   BUS_HAZARD_BUSHI_ACTIVE,       /* blit with BUSHI started during active display */
   BUS_HAZARD_GPU_DMAEN_ACTIVE,   /* GPU external access, DMAEN set, display active */
   BUS_HAZARD_DSP_DMAEN,          /* DSP external access with DMAEN set */
   BUS_HAZARD_RISC_CART_READ,     /* GPU/DSP data read of cartridge ROM after boot */
   BUS_HAZARD_BLIT_NEVER_ENDS,    /* phrase-mode blit below 8bpp (never ends) */
   BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, /* G_FLAGS DMAEN set during active display */
   BUS_HAZARD_DSP_DMAEN_SET_ACTIVE, /* D_FLAGS DMAEN set during active display */
   BUS_HAZARD_KINDS
};

void BusHazardReset(void);
/* A GPU or DSP access to anything outside its own chip, as it reaches
 * JaguarReadX / JaguarWriteX (src/core/jaguar.c).  size 1, 2 or 4. */
void BusHazardRiscAccess(uint32_t who, uint32_t addr, unsigned size, int write);
/* A 68000 read in TOM space; pc = the reading instruction. */
void BusHazardM68KRead(uint32_t addr, uint32_t pc);
/* A blit about to start (B_CMD write); who = the writer.  dst_flags and
 * dst_x as for CrashDetectNoteBlit. */
void BusHazardBlit(uint32_t who, uint32_t b_cmd, uint32_t b_count,
                   uint32_t dst_flags, uint32_t dst_x);
/* A write to G_FLAGS (chip = GPU) or D_FLAGS (chip = DSP) by who, as
 * GPUWriteLong / DSPWriteLong apply it: old_flags and new_flags are the
 * register before and after.  Debugger writes (who = DEBUGGER) are left
 * out. */
void BusHazardFlagsWrite(uint32_t chip, uint32_t old_flags, uint32_t new_flags,
                         uint32_t who);
/* End of a frame (called from CrashDetectFrameTick, whatever the watchdog
 * mode). */
void BusHazardFrameTick(void);
/* A savestate was loaded (from CrashDetectStateLoaded): drop the pending
 * DSP long store, which belongs to the run before the load. */
void BusHazardStateLoaded(void);
/* Places logged so far of one kind since BusHazardReset (tests). */
unsigned BusHazardCount(unsigned kind);

/* Deadlock report (issue #1310): per-processor progress tracker, split out
 * for the unit test.  Feed one frame's sample; returns 1 when this frame
 * showed NO progress, 0 when it did.  s->state gets one of CD_DL_*. */
enum
{
   CD_DL_STOPPED = 0,   /* GPU/DSP GO bit clear */
   CD_DL_NO_ISSUE,      /* flagged running, no instruction issued */
   CD_DL_STOP_INSN,     /* 68000 halted in STOP: waits on an interrupt */
   CD_DL_SPIN,          /* running, sampled PC held in one small window */
   CD_DL_PROGRESS       /* running somewhere else: making progress */
};
#define CD_DL_POLL_MAX  32   /* addresses whose values are watched */
#define CD_DL_POLL_SHOW 4    /* of those, named in the report line */
struct CrashDetectSpin
{
   uint32_t anchor;     /* the window's PC */
   unsigned streak;     /* frames without progress so far */
   unsigned outside;    /* samples outside the window in this streak */
   int      state;      /* CD_DL_* of the last frame */
   /* What a CD_DL_SPIN loop reads (CrashDetectPollNote), recorded only in
    * the last frames before a report: the first CD_DL_POLL_MAX addresses
    * (an address read at two widths is two entries) and the last value
    * each returned.  Every one of them is checked for
    * a change; the report names the first CD_DL_POLL_SHOW. */
   uint32_t poll_addr[CD_DL_POLL_MAX];
   uint32_t poll_val[CD_DL_POLL_MAX];
   uint8_t  poll_size[CD_DL_POLL_MAX]; /* bytes read: one entry per width */
   unsigned poll_n;     /* entries used */
   unsigned poll_more;  /* 1: an address past the table was read (not kept) */
   int      poll_changed; /* a recorded address returned a new value */
   /* Lowest and highest frame-end PC of this streak inside the window:
    * the loop's code seen so far.  A read is the loop's when its PC is
    * within DL_SPIN_SPAN of the anchor, or within half that of this
    * range, so a loop longer than the window first sampled at one end
    * keeps its reads while a handler past it does not. */
   uint32_t lo, hi;
   /* 68000 only: the lowest interrupt mask (SR bits 8-10) seen at this
    * streak's frame ends, the loop's own level.  A read made at a higher
    * mask is an interrupt handler's, however close to the loop it sits. */
   unsigned ipl;
};
int CrashDetectSpinFrame(struct CrashDetectSpin *s, int running, int issued,
                         int stopped_insn, uint32_t pc);
/* A data read val = [addr] made at pc by the processor s tracks.  Kept
 * only while s is in CD_DL_SPIN and pc is near the loop's sampled code
 * (see lo, hi; a read by an interrupt handler is not the loop's).  A
 * loop whose read returns a new value is waiting on something that
 * moves (a timer, a counter an interrupt bumps), not deadlocked:
 * poll_changed is set. */
void CrashDetectPollNote(struct CrashDetectSpin *s, uint32_t pc,
                         uint32_t addr, unsigned size, uint32_t val);

/* Nonzero while the deadlock report watches what the stuck processors
 * read (the last frames before it would fire).  The bus read paths in
 * src/core/jaguar.c then pass every 68000 data read and every GPU/DSP
 * read that leaves its chip to CrashDetectPollRead, with the value read.
 * Diagnostic only; one branch on this global when clear. */
extern int crashDetectPollWatch;
void CrashDetectPollRead(uint32_t who, uint32_t addr, unsigned size, uint32_t val);
/* Deadlock reports logged since the last CrashDetectReset (tests).  One
 * the log throttle holds back is not counted until it is logged. */
unsigned CrashDetectDeadlockFires(void);

/* Per-frame hook -- call once at the END of JaguarExecuteNew so all
 * subsystems have been advanced.  fb may be NULL if no framebuffer
 * is available this frame; the stall detector skips that frame. */
void CrashDetectFrameTick(const uint32_t *fb, unsigned w, unsigned h);

#ifdef __cplusplus
}
#endif

#endif /* CRASH_DETECT_H */
