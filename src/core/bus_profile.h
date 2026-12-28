/*
 * bus_profile.h -- per-frame bus-time profiler for homebrew developers.
 *
 * Answers "where did the bus go this frame": how many system clocks each
 * bus master's traffic cost, and how long the 68000 (the lowest-priority
 * master) was held off the bus, and by whom.  It adds no model of its own.
 * Every number is a tally of a charge the bus arbiter (bus_arbiter.c) and
 * the blitter bus-time model already make, taken at the point they make
 * it, so the profile always agrees with the timing the core actually ran.
 *
 * Consequences of that design:
 *   - It reads zeros unless DRAM Timing (virtualjaguar_dram_timing) is
 *     "enabled" or "measured": with the arbiter off nothing is charged.
 *     The blitter rows also need Blitter Bus Timing or "measured".
 *   - It is observation only.  No emulated state depends on it, it is not
 *     in savestates, and with it off each hook is one never-taken branch.
 *   - Frames the frontend re-runs (run-ahead, rewind, netplay rollback)
 *     are counted each time they run.  Profile with those off.
 *
 * Units: bus time is kept in hundredths of a system clock (26.59 MHz NTSC),
 * the arbiter's own finest unit, and reported in whole system clocks.
 *
 * Output (bus_profile_configure): a summary line to the frontend log once
 * a second, and/or JSON Lines, one object per frame plus a closing
 * {"summary":...} object, for scripts and CI.  docs/bus-profiler.md has
 * the schema.
 *
 * C89-clean.
 */
#ifndef VJ_BUS_PROFILE_H
#define VJ_BUS_PROFILE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What a tally means.  Keep in sync with busprof_names[] in bus_profile.c.
 *
 * "wait"  = the 68000's own wait states on its own bus cycles.
 * "bus"   = a RISC's own cost for a load/store that leaves its local bus.
 * "hold"  = bus time another master took that was billed to the 68000.
 * "stalled" = what the 68000 actually paid of those holds this frame (a
 *             hold is capped per halfline and can be paid a frame late). */
enum BusProfCat
{
   BUSPROF_M68K_WAIT_ROM = 0,   /* 68K wait states, cartridge / boot ROM   */
   BUSPROF_M68K_WAIT_DRAM,      /* 68K wait states, DRAM (measured mode)   */
   BUSPROF_M68K_WAIT_IO,        /* 68K wait states, TOM/JERRY I/O bus      */
   BUSPROF_GPU_BUS,             /* GPU external loads/stores               */
   BUSPROF_DSP_BUS,             /* DSP external loads/stores               */
   BUSPROF_OP_HOLD,             /* Object Processor list/pixel fetches     */
   BUSPROF_REFRESH_HOLD,        /* DRAM refresh cycles                     */
   BUSPROF_RISC_HOLD,           /* GPU/DSP traffic billed to the 68K       */
   BUSPROF_BLIT_HOLD,           /* blits billed to the 68K                 */
   BUSPROF_BLIT_GPU_WAIT,       /* GPU waiting out a running blit          */
   BUSPROF_M68K_STALLED,        /* 68K time actually lost to held bus      */
   BUSPROF_CAT_COUNT
};

/* Events: counts with no bus time of their own.  Keep in sync with
 * busprof_ev_names[] in bus_profile.c.
 *
 * The DRAM page counters come from an observer (bus_trace.c) that follows
 * one open 4 KB DRAM row for the whole bus, fed by every 68000, GPU, DSP
 * and Object Processor access to main RAM in the order the emulator makes
 * them; it charges nothing.  Refresh cycles and handovers are counted where
 * the arbiter charges them.  docs/bus-profiler.md says what each can and
 * cannot know. */
enum BusProfEvent
{
   BUSPROF_EV_DRAM_ROW_HIT = 0, /* DRAM access in the open row             */
   BUSPROF_EV_DRAM_PAGE_MISS,   /* DRAM access that changed the row        */
   BUSPROF_EV_REFRESH,          /* DRAM refresh cycles                     */
   BUSPROF_EV_M68K_HANDOVER,    /* bus taken from the 68000 by the model   */
   BUSPROF_EV_COUNT
};

/* VC is an 11-bit halfline counter and VP is programmable, so a field
 * can run to 2048 halflines: cover every scanline it can name. */
#define BUSPROF_MAX_LINES 1024

struct BusProfFrame
{
   uint32_t frame;                          /* frame number since enable   */
   uint32_t frame_clks;                     /* frame length, system clocks */
   uint64_t x100[BUSPROF_CAT_COUNT];        /* bus time, sysclk-hundredths */
   uint32_t count[BUSPROF_CAT_COUNT];       /* charges (accesses, blits)   */
   uint32_t worst_line;                     /* scanline with most 68K hold */
   uint32_t worst_line_clks;                /* ...and its system clocks    */
   uint32_t ev[BUSPROF_EV_COUNT];           /* events (enum BusProfEvent)  */
};

enum
{
   BUSPROF_OUT_LOG  = 1,   /* one summary line a second to the log        */
   BUSPROF_OUT_JSON = 2,   /* JSON Lines to the configured path           */
   BUSPROF_OUT_QUIET = 4   /* run with no output of its own: another tool
                            * (the performance adviser, perf_advisor.h)
                            * reads bus_profile_last() each frame.  A
                            * request that only adds or drops this bit
                            * keeps a running profile (no restart)       */
};

/* Non-zero while profiling.  Read by the BUSPROF_* macros; written only by
 * bus_profile.c. */
extern int busProfileActive;

typedef void (*bus_profile_log_t)(const char *line);

/* Start, reconfigure or (out_mask == 0) stop profiling.  `json_path` is
 * used when BUSPROF_OUT_JSON is set; the file is truncated when profiling
 * starts.  `log_fn` receives the once-a-second line and the closing
 * summary; NULL drops them.  Calling again with the same mask and path
 * changes nothing, so it is safe from an option callback. */
void bus_profile_configure(int out_mask, const char *json_path,
                           bus_profile_log_t log_fn);

/* Stop, write the closing summary and close the file. */
void bus_profile_shutdown(void);

/* The JSON file's path while it is open, else NULL. */
const char *bus_profile_json_path(void);

/* The bus trace no longer holds the file it held: a profile request whose
 * JSON file was left out for it starts again with the file. */
void bus_profile_trace_released(void);

/* Out-of-line bodies behind the macros below. */
void bus_profile_add(int cat, uint32_t x100, uint32_t n);
void bus_profile_event(int ev, uint32_t n);
void bus_profile_halfline(uint32_t halfline, uint32_t hold_clks,
                          uint32_t halfline_clks);

/* Close the frame in progress: emit it and start the next one. */
void bus_profile_end_frame(void);

/* The last closed frame, or NULL before the first.  For tests and tools. */
const struct BusProfFrame *bus_profile_last(void);

/* Stable JSON key for a category ("m68k_wait_rom", ...), NULL if out of
 * range. */
const char *bus_profile_cat_name(int cat);

/* Stable JSON key for an event ("dram_row_hits", ...), NULL if out of
 * range. */
const char *bus_profile_event_name(int ev);

#define BUSPROF_ADD(cat, x100, n) \
   do { if (busProfileActive) bus_profile_add((cat), (uint32_t)(x100), (uint32_t)(n)); } while (0)
#define BUSPROF_EVENT(ev, n) \
   do { if (busProfileActive) bus_profile_event((ev), (uint32_t)(n)); } while (0)
#define BUSPROF_HALFLINE(hl, hold, len) \
   do { if (busProfileActive) bus_profile_halfline((uint32_t)(hl), (uint32_t)(hold), (uint32_t)(len)); } while (0)
#define BUSPROF_END_FRAME() \
   do { if (busProfileActive) bus_profile_end_frame(); } while (0)

#ifdef __cplusplus
}
#endif

#endif /* VJ_BUS_PROFILE_H */
