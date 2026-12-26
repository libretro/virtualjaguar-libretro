/*
 * bus_timeline.h -- bus ownership timeline ("bus lab") for homebrew
 * developers (issue #1325).
 *
 * For one frame (or a scanline range of it) it records spans of main-bus
 * time by owner -- 68000, GPU, DSP, blitter, Object Processor, DRAM
 * refresh -- with the start clock, length and scanline of each, and fills
 * the gaps nobody used as idle spans.
 *
 * Like the bus profiler (bus_profile.h) it adds no timing model.  Every span
 * is a charge the bus arbiter (bus_arbiter.c) or the blitter bus-time model
 * already makes, taken where it makes it:
 *
 *   68000    each bus cycle the arbiter prices (bus_arbiter_m68k_access):
 *            8 system clocks plus its wait states
 *   GPU/DSP  each load/store that leaves the RISC's local bus
 *            (bus_arbiter_charge_access / bus_arbiter_dsp_access)
 *   blitter  each blit's bus time (BlitDurationSysclks), at its launch
 *   OP       the halfline's object fetches (bus_arbiter_op_take), at the
 *            start of the halfline it fetched for
 *   refresh  each refresh cycle, where MEMCON2's refresh period puts it
 *            (bus_arbiter_refresh_clocks)
 *
 * WHERE a span sits is the emulator's own clock at the moment of the charge:
 * the 68000's position in the running slice, the GPU's or DSP's own position
 * in it (the core runs them one after the other inside a slice), or the
 * halfline boundary for the OP and refresh.  A master's own spans never
 * overlap each other (each starts no earlier than its previous one ended),
 * but two masters' spans can overlap: the core does not arbitrate between
 * them inside a slice, it bills them.  Read a row per master.
 *
 * A charge still running at the 68000's clock (a RISC past the 68000's
 * slice, a charge queued behind its master's previous span, a blit) waits
 * until the 68000 passes its end: only then are its frame and the
 * scanlines it covers known.  One whose own clock is at or past the frame's
 * end is the next frame's, on that frame's scanlines; nothing is merged
 * across the boundary.
 *
 * A scanline range counts the clocks on its lines: a charge is cut at each
 * scanline start, and only its part on the range's lines is kept, so a span
 * never reaches outside the range and busy[] counts only clocks inside it.
 *
 * So: it reads (almost) empty unless DRAM Timing is "enabled" or
 * "measured" (with the arbiter off nothing is charged), it is observation
 * only (not in savestates, emulation is bit-identical on or off), and with
 * it off each hook is one never-taken branch on busTimelineActive.
 *
 * Memory is bounded: BUSTL_MAX_SPANS spans a frame, allocated while it is
 * on and freed when it is turned off.  A master's back-to-back charges
 * merge into one span (`busy` counts the clocks it really owned).  When a
 * frame needs more, a quarter of the spans are joined into their row's
 * previous span across the smallest gaps (counted in `merged`): every
 * billed clock still shows in its row, and the idle row never covers one.
 *
 * C89-clean.
 */
#ifndef VJ_BUS_TIMELINE_H
#define VJ_BUS_TIMELINE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bus owners.  The order is the row order of every output; keep it in sync
 * with bustl_names[] in bus_timeline.c and VJ_DBG_BUS_* in vj_debug_iface.h. */
enum BusTlMaster
{
   BUSTL_M68K = 0,
   BUSTL_GPU,
   BUSTL_DSP,
   BUSTL_BLITTER,
   BUSTL_OP,
   BUSTL_REFRESH,
   BUSTL_IDLE,
   BUSTL_MASTER_COUNT
};

#define BUSTL_MAX_SPANS 65536u   /* recorded spans a frame (idle ones not counted) */
#define BUSTL_MAX_LINE  1023u    /* VC is an 11-bit halfline counter: lines 0-1023 */
#define BUSTL_MERGE_GAP 2u       /* a master's charges this close merge into one span
                                    (on one scanline: a span never crosses a line's start) */
#define BUSTL_PEND_MAX  4096u    /* charges past the 68000's clock that each keep their
                                    own place while they wait for it */

struct BusTlSpan
{
   uint32_t start;    /* system clocks from the start of the frame        */
   uint32_t len;      /* clocks from the span's first to its last clock   */
   uint32_t busy;     /* clocks the master owned inside it (<= len)       */
   uint16_t line;     /* scanline (halfline >> 1) the span starts on      */
   uint8_t  master;   /* enum BusTlMaster                                 */
   uint8_t  reserved;
};

struct BusTlFrame
{
   uint32_t frame;          /* 1 = the first frame after recording started  */
   uint32_t frame_clks;     /* system clocks the frame lasted              */
   uint32_t first_line;     /* the scanline range recorded                 */
   uint32_t last_line;
   uint32_t window_start;   /* clocks from frame start to the range's start */
   uint32_t window_clks;    /* clocks the range lasted this frame          */
   uint32_t nspans;         /* spans below, idle ones included             */
   uint32_t merged;         /* joins that cost a charge its exact place:
                               spans joined into a neighbour to stay under
                               the cap (their gaps read as the span's), and
                               charges joined past BUSTL_PEND_MAX waiting  */
   uint64_t busy[BUSTL_MASTER_COUNT];   /* owned clocks in the range; [IDLE]
                                           is what no master used        */
   const struct BusTlSpan *spans;       /* by start clock                  */
};

/* What to record, from the core option or the environment. */
struct BusTlRequest
{
   int         on;
   int         restart_on_load; /* restart the frame N count on restore */
   uint32_t    capture_frame;  /* 0: every frame (the newest is readable);
                                  N: frame N only, then recording stops     */
   uint32_t    first_line;     /* scanline range, inclusive                 */
   uint32_t    last_line;
   const char *csv_path;       /* written when frame N is captured; NULL or */
   const char *json_path;      /* "" for none                               */
};

typedef void (*bus_timeline_log_t)(const char *line);

/* Absolute emulated time in system clocks at `master`'s place in the
 * running slice (jaguar.c supplies it).  Without one, time stands at 0. */
typedef double (*bus_timeline_clock_t)(int master);

/* Non-zero while a frame is being recorded.  Read by the BUSTL_* macros;
 * written only by bus_timeline.c. */
extern int busTimelineActive;
/* Non-zero while any recording is configured (frame counting). */
extern int busTimelineOn;

void bus_timeline_set_clock(bus_timeline_clock_t fn);

/* The option / environment request.  Same request again changes nothing,
 * so it is safe from an option callback.  NULL or on == 0 withdraws it. */
void bus_timeline_configure(const struct BusTlRequest *req,
                            bus_timeline_log_t log_fn);

/* The app's debugger window: record every frame over [first, last] while
 * on.  Takes precedence over the option while on.  Returns 1, or 0 when
 * the buffers could not be allocated. */
int bus_timeline_debug(int on, uint32_t first_line, uint32_t last_line);

/* Stop everything, free the buffers, forget both requests. */
void bus_timeline_shutdown(void);

/* A savestate was just loaded: the clock jumped, so drop the frame in
 * progress, the waiting charges and the last captured frame, and record
 * again from the next whole frame. Live numbering starts over. Numbered
 * captures keep their progress unless restart_on_load is set. */
void bus_timeline_state_loaded(void);

/* The last captured frame, or NULL.  Valid until the next capture or
 * shutdown. */
const struct BusTlFrame *bus_timeline_last(void);

/* Stable name of a master ("m68k", "gpu", ...), NULL if out of range. */
const char *bus_timeline_master_name(int master);

/* Write a captured frame.  Return 1, or 0 when the file cannot be written
 * (a write that fails part way leaves the file empty). */
int bus_timeline_write_csv(const struct BusTlFrame *f, const char *path);
int bus_timeline_write_json(const struct BusTlFrame *f, const char *path);

/* Hooks (out-of-line bodies behind the macros). */
void bus_timeline_access(int master, uint32_t x100);
void bus_timeline_blit(int launcher, uint32_t clks);
void bus_timeline_halfline(uint32_t vc);
void bus_timeline_op(uint32_t clks);
void bus_timeline_refresh(uint32_t elapsed, uint32_t carry_after,
                          uint32_t period, uint32_t n, uint32_t clks_each);
void bus_timeline_begin_frame(void);
void bus_timeline_end_frame(void);

/* `master` is BUSTL_*; `x100` the bus time in hundredths of a sysclk. */
#define BUSTL_ACCESS(master, x100) \
   do { if (busTimelineActive) bus_timeline_access((master), (uint32_t)(x100)); } while (0)
/* `launcher` is the BUSTL_* master whose clock places the blit. */
#define BUSTL_BLIT(launcher, clks) \
   do { if (busTimelineActive) bus_timeline_blit((launcher), (uint32_t)(clks)); } while (0)
/* Halfline starts are kept whenever recording is configured (once a
 * halfline), so frame N knows the scanline it starts on. */
#define BUSTL_HALFLINE(vc) \
   do { if (busTimelineOn) bus_timeline_halfline((uint32_t)(vc)); } while (0)
#define BUSTL_OP(clks) \
   do { if (busTimelineActive) bus_timeline_op((uint32_t)(clks)); } while (0)
#define BUSTL_REFRESH(elapsed, carry, period, n, each) \
   do { if (busTimelineActive) bus_timeline_refresh((uint32_t)(elapsed), (uint32_t)(carry), \
                                                    (uint32_t)(period), (uint32_t)(n), (uint32_t)(each)); } while (0)
#define BUSTL_BEGIN_FRAME() \
   do { if (busTimelineOn) bus_timeline_begin_frame(); } while (0)
#define BUSTL_END_FRAME() \
   do { if (busTimelineOn) bus_timeline_end_frame(); } while (0)

#ifdef __cplusplus
}
#endif

#endif /* VJ_BUS_TIMELINE_H */
