/*
 * perf_advisor.h -- "what slows it down": a performance adviser for
 * homebrew developers (issue #1308).
 *
 * Over a stretch of fields (the report interval) it puts together what the
 * core already measures:
 *
 *   - who held the bus: Object Processor, blitter, GPU, DSP, 68000, DRAM
 *     refresh, and what was left idle (from the bus profiler,
 *     bus_profile.h, plus the 68000's own bus cycles counted here);
 *   - the 68000: instructions per field, the share of the field it spent
 *     waiting for the bus, how often it was stopped (STOP);
 *   - GPU and DSP: instructions per field, external loads/stores, and
 *     when GPU/DSP Pipeline Timing is on, the stall share and the stalls
 *     by cause (docs/risc-pipeline-counters.md); "not measured" otherwise;
 *   - the blitter: blits per field, system clocks per blit, and the share
 *     of each blit that is register setup;
 *   - the Object Processor: objects it fetched per line;
 *   - a summary in game terms: frames per second while the picture
 *     changes, and milliseconds per field per processor;
 *
 * and turns it into a ranked list of hints, each with its cost per field,
 * an estimated saving, the rule that fired and where the rule comes from.
 * The rules and every threshold are in docs/perf-advisor.md.
 *
 * It is observation only.  No emulated state depends on it, nothing is
 * saved in savestates, and with it off each hook is one never-taken
 * branch.  Its numbers are an accounting of the emulator's timing model:
 * turn DRAM Timing to "measured" for the fullest one (the bus numbers are
 * zero without DRAM Timing), and GPU/DSP Pipeline Timing for stalls.
 *
 * Split in two so it can be tested without a core:
 *   - this module (perf_advisor.c) aggregates, applies the rules and writes
 *     the reports.  It depends on nothing but bus_profile.h and libc.
 *   - the core calls the hooks below and, once per field, hands it a
 *     PerfAdvFrame of cumulative counters (built in libretro.c).
 *
 * C89-clean.
 */
#ifndef VJ_PERF_ADVISOR_H
#define VJ_PERF_ADVISOR_H

#include <stdint.h>
#include "bus_profile.h"
#include "risc_pipe_counters.h"

#ifdef __cplusplus
extern "C" {
#endif

enum
{
   PERFADV_OUT_LOG  = 1,   /* the report as a few lines in the log        */
   PERFADV_OUT_JSON = 2    /* one JSON object per report (JSON Lines)     */
};

/* Who wrote a blitter register. */
enum
{
   PERFADV_MASTER_M68K = 0,
   PERFADV_MASTER_GPU,
   PERFADV_MASTER_DSP,
   PERFADV_MASTER_COUNT
};

/* Bus holders, in report order. */
enum
{
   PERFADV_HOLD_OP = 0,
   PERFADV_HOLD_BLITTER,
   PERFADV_HOLD_GPU,
   PERFADV_HOLD_DSP,
   PERFADV_HOLD_M68K,
   PERFADV_HOLD_REFRESH,
   PERFADV_HOLD_IDLE,
   PERFADV_HOLD_COUNT
};

/* Stall causes, as in docs/risc-pipeline-counters.md, plus what is left
 * unclassified (memory waits, branch refills). */
enum
{
   PERFADV_STALL_SCORE = 0,
   PERFADV_STALL_RAW,
   PERFADV_STALL_PORT,
   PERFADV_STALL_FLAGS,
   PERFADV_STALL_EXTRA,
   PERFADV_STALL_OTHER,
   PERFADV_STALL_COUNT
};

/* One field's inputs.  Counters are CUMULATIVE (as the core keeps them):
 * the adviser takes the differences itself, and treats a counter that went
 * down as reset (machine reset) and counts it from zero. */
struct PerfAdvFrame
{
   double   sysclk_hz;           /* system clock (NTSC 26590906, PAL 26593900) */
   uint32_t risc_scale_pct;      /* GPU/DSP clock scale, 100 = stock           */
   double   field_hz;            /* fields per second; field length when the
                                  * bus profiler has no frame (0 = 60)        */
   int      bus_valid;           /* bus profiler closed a frame this field     */
   int      dram_timing;         /* DRAM Timing on (bus numbers are real)      */
   int      dram_measured;       /* DRAM Timing "measured": blits are billed
                                  * to the bus as they run (blit_hold)      */
   struct BusProfFrame bus;      /* that frame (bus_profile_last())            */
   uint32_t m68k_insns;          /* 68000 instructions executed; wraps         */
   int      gpu_pipe_timing;     /* GPU/DSP Pipeline Timing on                 */
   struct RiscPipeCounters gpu;
   struct RiscPipeCounters dsp;
   uint32_t op_lines;            /* OP list passes (lines it walked); wraps    */
   uint32_t op_objects;          /* objects it fetched on them; wraps          */
   /* Per field, not cumulative: the picture this field presented. */
   int      picture_valid;       /* rendered and hashed (0: skipped / unknown) */
   int      picture_changed;     /* differs from the picture before it         */
   int      picture_repeated;    /* not rendered, but the frontend shows the
                                  * last picture again (frameskip): a field
                                  * on screen whose picture did not change  */
};

/* One slot per rule that can fire: m68k_bus_wait, blit_batch, gpu_ and
 * dsp_ data_hazards, flags_interlock and external_loads (6), gpu_blit_wait
 * and op_bus.  Add a slot with every new rule (docs/perf-advisor.md). */
#define PERFADV_MAX_HINTS 10

struct PerfAdvHint
{
   const char *id;           /* stable key: "m68k_bus_wait", ...            */
   const char *processor;    /* "68000", "GPU", "DSP", "blitter", "OP"      */
   double cost_clks;         /* system clocks per field the problem costs   */
   double saving_clks;       /* estimated saving per field (system clocks)  */
   const char *saving_kind;  /* "upper_bound" or "not_estimated"            */
   char rule[160];           /* the measured rule that fired, with numbers  */
   const char *advice;       /* what to try                                 */
   const char *ref;          /* doc / JTRM reference                        */
};

struct PerfAdvRisc
{
   double insns_per_field;
   double delay_slots_per_field; /* of insns: inline delay slots (GPU)    */
   double running_pct;          /* halflines on which it was running       */
   double ext_per_field;        /* external loads/stores (bus profiler)    */
   double ext_clks_per_field;   /* system clocks they cost                 */
   int    ext_measured;         /* DRAM Timing or Pipeline Timing on       */
   int    stall_measured;       /* Pipeline Timing on and it issued        */
   double ticks_per_field;
   double stall_pct;            /* stall ticks / ticks                     */
   double stall_per_field[PERFADV_STALL_COUNT];
   double stall_wall_per_field; /* of the stalls: external waits, already
                                 * system clocks (not RISC ticks)          */
   double score_wall_per_field; /* of the scoreboard stalls: the same     */
   int    top_raw_op;           /* opcode index paying most RAW, -1 none   */
   int    top_score_op;         /* ...most scoreboard, -1 none             */
   double run_ms, bus_ms, stall_ms;
};

struct PerfAdvReport
{
   uint32_t first_frame;        /* adviser frame number of the first field */
   uint32_t frames;             /* fields in this report                   */
   int      partial;            /* fewer fields than the interval          */
   int      bus_measured;       /* DRAM Timing was on for every field      */
   int      blit_hold_measured; /* ...and "measured", so the blitter share
                                 * is the profiler's blit_hold (else 0)    */
   double   field_clks;         /* average system clocks per field         */
   double   field_ms;
   double   share_pct[PERFADV_HOLD_COUNT];
   int      oversubscribed;     /* holder shares summed past 100%          */

   double   m68k_insns_per_field;
   double   m68k_wait_pct;      /* stalled + wait states, % of the field   */
   double   m68k_stopped_pct;   /* halflines it sat in STOP                */
   double   m68k_bus_clks_per_field;
   double   m68k_run_ms, m68k_wait_ms;

   struct PerfAdvRisc gpu, dsp;
   double   gpu_blit_wait_clks_per_field;

   double   blits_per_field;
   double   clks_per_blit;
   double   setup_writes_per_blit;
   double   setup_clks_per_field;
   double   blit_overhead_pct;  /* setup / (setup + blit), %               */
   double   blit_ms;
   double   op_ms;

   double   op_lines_per_field;   /* OP list passes per field              */
   double   op_objects_per_field;
   double   op_objects_per_line;  /* objects / lines, 0 with no line       */

   /* Game terms. */
   double   fields_per_second;    /* 1000 / field_ms                       */
   double   fps;                  /* new pictures per second (below)       */
   int      fps_from_picture;     /* 1: fps = new pictures / picture fields
                                   * x fields_per_second; 0: no field had
                                   * a picture, fps = fields_per_second   */
   uint32_t new_pictures;         /* fields whose picture changed          */
   uint32_t picture_fields;       /* fields with a known picture           */

   int      nhints;
   struct PerfAdvHint hints[PERFADV_MAX_HINTS];
};

/* Non-zero while the adviser runs.  Read by the hook macros. */
extern int perfAdvisorActive;

typedef void (*perf_advisor_log_t)(const char *line);

/* Start, reconfigure or (mask == 0) stop.  `every` is the report interval
 * in fields (at least 1).  `skip` fields are ignored before the first
 * report starts (warm-up).  The JSON file is truncated when the adviser
 * starts.  Calling again with the same arguments changes nothing, so it
 * is safe from an option callback. */
void perf_advisor_configure(int mask, const char *json_path, uint32_t every,
                            uint32_t skip, perf_advisor_log_t log_fn);

/* Stop; a partly filled interval is reported (marked partial) if it holds
 * at least one field. */
void perf_advisor_shutdown(void);

/* Close a field.  Call once per retro_run, after the bus profiler closed
 * its frame. */
void perf_advisor_frame(const struct PerfAdvFrame *in);

/* Baseline.  The first field after the adviser starts needs the counters
 * as they were when it began: when perf_advisor_need_baseline() says so,
 * hand perf_advisor_baseline() the counters before running the field.
 * Without one, the first field only sets the baseline and is not
 * counted. */
int  perf_advisor_need_baseline(void);
void perf_advisor_baseline(const struct PerfAdvFrame *in);

/* Hooks (cheap; call through the macros below). */
void perf_advisor_halfline(int m68k_stopped, int gpu_running,
                           int dsp_running);
void perf_advisor_m68k_bus(uint32_t naccesses);
void perf_advisor_blit_write(int master);
void perf_advisor_blit(uint32_t clks);

/* The last finished report, NULL before the first. */
const struct PerfAdvReport *perf_advisor_last(void);

/* Opcode index -> mnemonic for the GPU/DSP opcode tables, "?" when out of
 * range.  The two tables only differ at a few indices. */
const char *perf_advisor_op_name(int is_dsp, int op);

#define PERFADV_HALFLINE(stopped, gpu, dsp) \
   do { if (perfAdvisorActive) perf_advisor_halfline((stopped), (gpu), (dsp)); } while (0)
#define PERFADV_M68K_BUS(n) \
   do { if (perfAdvisorActive) perf_advisor_m68k_bus((uint32_t)(n)); } while (0)
#define PERFADV_BLIT_WRITE(master) \
   do { if (perfAdvisorActive) perf_advisor_blit_write(master); } while (0)

#ifdef __cplusplus
}
#endif

#endif /* VJ_PERF_ADVISOR_H */
