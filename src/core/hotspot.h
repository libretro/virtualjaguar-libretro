/*
 * hotspot.h -- hot-spot profiler: which PCs each processor (68000, GPU,
 * DSP) spends its instructions on, over a stretch of frames (issue #1314).
 *
 * Every instruction the interpreters run passes its PC to one hook here.
 * The profiler counts executions per PC and, where a timing model charges
 * stall ticks to an instruction (GPU/DSP Pipeline Timing, DRAM Timing), the
 * stall ticks per PC as well.  Every N frames it reports the top PCs per
 * processor with their share of the window's instructions (and of its
 * stalls) to the frontend log and/or a JSON file, then starts a new window.
 *
 * Storage:
 *   - GPU local RAM (4 KB) and DSP local RAM (8 KB) are small, so their
 *     even PCs index a flat array directly: one slot per 16-bit word.
 *   - GPU/DSP code outside local RAM (main DRAM, cart), and any odd PC
 *     (a RISC can be sent to one by a jump), goes to a small
 *     open-addressed hash per RISC, keyed by exact PC.
 *   - The 68000's 24-bit space goes to a larger open-addressed hash keyed
 *     by exact PC.
 *   A PC that finds no free hash slot within a few probes is counted as
 *   "untracked" rather than dropped silently.
 *
 * Observation only: no emulated state depends on it and it is not in
 * savestates.  With it off each hook is one never-taken branch on a
 * global.  libretro.c switches the RISC idle-loop fast-forward off while
 * it runs (that feature is bit-exact, so output is unchanged), because
 * the fast-forward skips loop iterations without running them and they
 * would otherwise be missing from the counts.
 *
 * Frames the frontend re-runs (run-ahead, rewind, netplay rollback) are
 * counted each time they run.  Profile with those off.
 *
 * Symbol resolution is left to consumers: the report carries raw
 * addresses and the name of the memory region each one is in.
 * docs/profiling.md has the schema.
 *
 * C89-clean.
 */
#ifndef VJ_HOTSPOT_H
#define VJ_HOTSPOT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum HotspotProc
{
   HOTSPOT_M68K = 0,
   HOTSPOT_GPU,
   HOTSPOT_DSP,
   HOTSPOT_PROC_COUNT
};

enum
{
   HOTSPOT_OUT_LOG  = 1,   /* top PCs to the frontend log, every window   */
   HOTSPOT_OUT_JSON = 2    /* the latest window to a JSON file            */
};

#define HOTSPOT_DEFAULT_FRAMES 300   /* frames per report window (~5 s)   */
#define HOTSPOT_DEFAULT_TOP    16    /* PCs per processor in a report     */
#define HOTSPOT_MAX_TOP        64

/* Non-zero while counting (profiling on and past any skipped frames).
 * Read by the HOTSPOT_* macros; written only by hotspot.c. */
extern int hotspotActive;
/* Non-zero while profiling is configured, skipped frames included. */
extern int hotspotEnabled;

typedef void (*hotspot_log_t)(const char *line);

struct HotspotConfig
{
   int         out_mask;     /* HOTSPOT_OUT_*; 0 stops profiling           */
   const char *json_path;    /* used when HOTSPOT_OUT_JSON is set          */
   uint32_t    frames;       /* frames per window; 0 = default             */
   uint32_t    skip;         /* frames to run uncounted before the first   */
   uint32_t    top_n;        /* PCs per processor; 0 = default, max 64     */
};

/* Start, reconfigure or (out_mask == 0) stop profiling.  Calling again
 * with an identical request changes nothing, so it is safe from an option
 * callback.  Returns non-zero when profiling is on afterwards. */
int hotspot_configure(const struct HotspotConfig *cfg, hotspot_log_t log_fn);

/* Stop: report the window in progress (if it has frames) and free the
 * tables. */
void hotspot_shutdown(void);

/* Out-of-line bodies behind the macros below. */
void hotspot_m68k(uint32_t pc);
void hotspot_risc(int proc, uint32_t pc, uint32_t stall_ticks);

/* Close a frame: report and reset when the window is full. */
void hotspot_end_frame(void);

/* Read-back for tests and tools: executions and stall ticks counted for
 * one PC in the window in progress. */
uint64_t hotspot_count(int proc, uint32_t pc, uint64_t *stall_ticks);

/* Name of the memory region an address falls in: "DRAM", "cart",
 * "boot ROM", "GPU RAM", "DSP RAM", "I/O" or "other". */
const char *hotspot_region_name(uint32_t addr);

#define HOTSPOT_M68K_PC(pc) \
   do { if (hotspotActive) hotspot_m68k((uint32_t)(pc)); } while (0)
#define HOTSPOT_RISC_PC(proc, pc, stall) \
   do { if (hotspotActive) hotspot_risc((proc), (uint32_t)(pc), (uint32_t)(stall)); } while (0)
#define HOTSPOT_END_FRAME() \
   do { if (hotspotEnabled) hotspot_end_frame(); } while (0)

#ifdef __cplusplus
}
#endif

#endif /* VJ_HOTSPOT_H */
