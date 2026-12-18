/*
 * perf_advisor.c -- "what slows it down".  See perf_advisor.h, and
 * docs/perf-advisor.md for the rules, their thresholds and the schema.
 *
 * Standalone on purpose: this file depends on bus_profile.h and libc only,
 * so test/test_perf_advisor.c can feed it synthetic fields without a core.
 */

#include "perf_advisor.h"
#include <stdio.h>
#include <string.h>

int perfAdvisorActive = 0;

/* ------------------------------------------------------------------ */
/* Rule thresholds.  Every one is documented in docs/perf-advisor.md;    */
/* change both together.                                                 */
/* ------------------------------------------------------------------ */

/* 68000 waiting for the bus. */
#define RULE_M68K_WAIT_PCT        40.0   /* stalled + wait states, % field */
#define RULE_M68K_STOPPED_PCT     10.0   /* ...while stopped less than this */
/* Many small blits. */
#define RULE_BLITS_PER_FIELD      32.0
#define RULE_SMALL_BLIT_CLKS      200.0  /* mean system clocks per blit     */
#define RULE_BLIT_OVERHEAD_PCT    20.0   /* setup share that fires alone    */
/* GPU/DSP data hazards (RAW + scoreboard). */
#define RULE_HAZARD_PCT           10.0   /* % of the RISC's ticks           */
/* GPU/DSP flags interlock. */
#define RULE_FLAGS_PCT            5.0
/* GPU/DSP external loads/stores. */
#define RULE_EXT_PCT              10.0   /* % of the field's system clocks  */
/* GPU waiting out running blits. */
#define RULE_BLIT_WAIT_PCT        10.0
/* Object Processor bus share. */
#define RULE_OP_PCT               35.0

/* What one setup write to a blitter register costs the master that makes
 * it, in system clocks.  Estimates from the core's own model, not JTRM
 * figures (docs/perf-advisor.md):
 *   68000: one bus cycle, 4 CPU clocks = 8 system clocks (MC68000 bus
 *          cycle; M68K_BUS_CYCLE_SYSCLKS in bus_arbiter.c) per 16 bits;
 *   GPU:   the blitter registers sit on TOM's local bus; the GPU's local
 *          load/store engine takes one op per 2 ticks
 *          (GPU_PIPE_LOCAL_REPEAT in gpu.c);
 *   DSP:   a 32-bit write to TOM is a split 16-bit transfer on JERRY's
 *          external interface: 2 + 1 pause + 2 (bus_arbiter_dsp_access,
 *          IO_BUS_CLOCKS_ESTIMATE and DSP_SPLIT_PAUSE_CLKS). */
static const double setup_write_clks[PERFADV_MASTER_COUNT] = { 8.0, 2.0, 5.0 };

/* A 68000 bus cycle in system clocks (see above). */
#define M68K_BUS_CYCLE_CLKS 8.0

static const char *const holder_names[PERFADV_HOLD_COUNT] =
{
   "op", "blitter", "gpu", "dsp", "m68k", "refresh", "idle"
};

static const char *const stall_names[PERFADV_STALL_COUNT] =
{
   "score", "raw", "port", "flags", "extra", "other"
};

/* Opcode tables, in dispatch order (gpu.c GPU_OPCODE_LIST, dsp.c
 * dsp_dispatch[]). */
static const char *const gpu_op_names[64] =
{
   "add", "addc", "addq", "addqt", "sub", "subc", "subq", "subqt",
   "neg", "and", "or", "xor", "not", "btst", "bset", "bclr",
   "mult", "imult", "imultn", "resmac", "imacn", "div", "abs", "sh",
   "shlq", "shrq", "sha", "sharq", "ror", "rorq", "cmp", "cmpq",
   "sat8", "sat16", "move", "moveq", "moveta", "movefa", "movei", "loadb",
   "loadw", "load", "loadp", "load (r14+n)", "load (r15+n)", "storeb",
   "storew", "store",
   "storep", "store (r14+n)", "store (r15+n)", "move pc", "jump", "jr",
   "mmult", "mtoi",
   "normi", "nop", "load (r14+rn)", "load (r15+rn)", "store (r14+rn)",
   "store (r15+rn)", "sat24", "pack"
};

static const char *const dsp_op_names[64] =
{
   "add", "addc", "addq", "addqt", "sub", "subc", "subq", "subqt",
   "neg", "and", "or", "xor", "not", "btst", "bset", "bclr",
   "mult", "imult", "imultn", "resmac", "imacn", "div", "abs", "sh",
   "shlq", "shrq", "sha", "sharq", "ror", "rorq", "cmp", "cmpq",
   "subqmod", "sat16s", "move", "moveq", "moveta", "movefa", "movei",
   "loadb",
   "loadw", "load", "sat32s", "load (r14+n)", "load (r15+n)", "storeb",
   "storew", "store",
   "mirror", "store (r14+n)", "store (r15+n)", "move pc", "jump", "jr",
   "mmult", "mtoi",
   "normi", "nop", "load (r14+rn)", "load (r15+rn)", "store (r14+rn)",
   "store (r15+rn)", "illegal", "addqmod"
};

const char *perf_advisor_op_name(int is_dsp, int op)
{
   if (op < 0 || op > 63)
      return "?";
   return is_dsp ? dsp_op_names[op] : gpu_op_names[op];
}

/* ------------------------------------------------------------------ */
/* State                                                                 */
/* ------------------------------------------------------------------ */

/* Window sums for one RISC core. */
struct RiscSum
{
   double opcodes;
   double delay_slots;
   uint32_t pipe_frames;          /* fields with Pipeline Timing on      */
   double issue, ticks;
   double stall[PERFADV_STALL_COUNT];
   double stall_wall;             /* of the stalls: wall time (clocks)   */
   double score_wall;             /* of the scoreboard ones: wall time   */
   double ext;
   double raw_by_op[64];
   double score_by_op[64];
};

/* Hooks: the field in progress. */
static uint32_t fr_hl, fr_stopped, fr_gpu_run, fr_dsp_run;
static uint64_t fr_m68k_bus;
static uint32_t fr_blits;
static uint64_t fr_blit_clks;
static uint32_t fr_blit_writes[PERFADV_MASTER_COUNT];

/* The previous field's cumulative counters. */
static int have_prev = 0;
static uint32_t prev_m68k_insns;
static uint32_t prev_op_lines, prev_op_objects;
static struct RiscPipeCounters prev_gpu, prev_dsp;
static uint64_t prev_gpu_raw[64], prev_gpu_score[64];
static uint64_t prev_dsp_raw[64], prev_dsp_score[64];

/* The window. */
static uint32_t w_frames, w_first, w_bus_frames, w_dram_frames;
static uint32_t w_blit_hold_frames;
static double w_field_clks;
static double w_bus_x100[BUSPROF_CAT_COUNT];
static double w_bus_count[BUSPROF_CAT_COUNT];
static double w_hl, w_stopped, w_gpu_run, w_dsp_run;
static double w_m68k_insns, w_m68k_bus;
static double w_op_lines, w_op_objects;
static uint32_t w_pictures, w_picture_fields;
static double w_blits, w_blit_clks;
static double w_blit_writes[PERFADV_MASTER_COUNT];
static struct RiscSum w_gpu, w_dsp;
static double w_sysclk_hz;
static double w_risc_scale;

static uint32_t frames_seen;    /* fields since the adviser started    */
static uint32_t reports_done;
static struct PerfAdvReport last;
static int have_last = 0;

/* Output. */
#define PA_PATH_MAX 1024
static int out_mask = 0;
static FILE *out_file = NULL;
static perf_advisor_log_t out_log = NULL;
static uint32_t cfg_every = 300;
static uint32_t cfg_skip = 0;
static int req_valid = 0;
static int req_mask = 0;
static uint32_t req_every = 0, req_skip = 0;
static char req_path[PA_PATH_MAX];

/* ------------------------------------------------------------------ */
/* Hooks                                                                 */
/* ------------------------------------------------------------------ */

void perf_advisor_halfline(int m68k_stopped, int gpu_running, int dsp_running)
{
   fr_hl++;
   if (m68k_stopped)
      fr_stopped++;
   if (gpu_running)
      fr_gpu_run++;
   if (dsp_running)
      fr_dsp_run++;
}

void perf_advisor_m68k_bus(uint32_t naccesses)
{
   fr_m68k_bus += naccesses;
}

void perf_advisor_blit_write(int master)
{
   if (master >= 0 && master < PERFADV_MASTER_COUNT)
      fr_blit_writes[master]++;
}

void perf_advisor_blit(uint32_t clks)
{
   fr_blits++;
   fr_blit_clks += clks;
}

const struct PerfAdvReport *perf_advisor_last(void)
{
   return have_last ? &last : NULL;
}

/* ------------------------------------------------------------------ */
/* Aggregation                                                           */
/* ------------------------------------------------------------------ */

static void clear_field(void)
{
   fr_hl = fr_stopped = fr_gpu_run = fr_dsp_run = 0;
   fr_m68k_bus = 0;
   fr_blits = 0;
   fr_blit_clks = 0;
   memset(fr_blit_writes, 0, sizeof(fr_blit_writes));
}

static void clear_window(void)
{
   w_frames = w_bus_frames = w_dram_frames = 0;
   w_blit_hold_frames = 0;
   w_first = frames_seen;
   w_field_clks = 0.0;
   memset(w_bus_x100, 0, sizeof(w_bus_x100));
   memset(w_bus_count, 0, sizeof(w_bus_count));
   w_hl = w_stopped = w_gpu_run = w_dsp_run = 0.0;
   w_m68k_insns = w_m68k_bus = 0.0;
   w_op_lines = w_op_objects = 0.0;
   w_pictures = w_picture_fields = 0;
   w_blits = w_blit_clks = 0.0;
   memset(w_blit_writes, 0, sizeof(w_blit_writes));
   memset(&w_gpu, 0, sizeof(w_gpu));
   memset(&w_dsp, 0, sizeof(w_dsp));
   w_sysclk_hz = 0.0;
   w_risc_scale = 0.0;
}

/* A monotonic counter's change since the last field; a counter that went
 * down was reset (machine reset) and counts from zero. */
static double d64(uint64_t cur, uint64_t prev)
{
   return (double)(cur >= prev ? cur - prev : cur);
}

static void copy_ops(uint64_t *dst, const uint64_t *src)
{
   if (src)
      memcpy(dst, src, 64 * sizeof(uint64_t));
   else
      memset(dst, 0, 64 * sizeof(uint64_t));
}

static void take_snapshot(const struct PerfAdvFrame *in)
{
   prev_m68k_insns = in->m68k_insns;
   prev_op_lines = in->op_lines;
   prev_op_objects = in->op_objects;
   prev_gpu = in->gpu;
   prev_dsp = in->dsp;
   copy_ops(prev_gpu_raw, in->gpu.raw_by_op);
   copy_ops(prev_gpu_score, in->gpu.score_by_op);
   copy_ops(prev_dsp_raw, in->dsp.raw_by_op);
   copy_ops(prev_dsp_score, in->dsp.score_by_op);
   have_prev = 1;
}

static void add_risc(struct RiscSum *s, const struct RiscPipeCounters *cur,
                     const struct RiscPipeCounters *prev,
                     const uint64_t *prev_raw, const uint64_t *prev_score,
                     int pipe_on)
{
   double classified;
   double total;
   int i;

   /* Opcodes wrap at 32 bits: unsigned difference. */
   s->opcodes += (double)(uint32_t)(cur->opcodes - prev->opcodes);
   s->delay_slots += (double)(uint32_t)(cur->delay_slots - prev->delay_slots);
   s->ext += d64(cur->ext, prev->ext);
   if (!pipe_on)
      return;
   s->pipe_frames++;
   s->issue += d64(cur->issue, prev->issue);
   s->ticks += d64(cur->ticks, prev->ticks);
   s->stall[PERFADV_STALL_SCORE] += d64(cur->stall_score, prev->stall_score);
   s->stall[PERFADV_STALL_RAW]   += d64(cur->stall_raw, prev->stall_raw);
   s->stall[PERFADV_STALL_PORT]  += d64(cur->stall_port, prev->stall_port);
   s->stall[PERFADV_STALL_FLAGS] += d64(cur->stall_flags, prev->stall_flags);
   s->stall[PERFADV_STALL_EXTRA] += d64(cur->stall_extra, prev->stall_extra);
   s->stall_wall += d64(cur->stall_wall, prev->stall_wall);
   s->score_wall += d64(cur->stall_score_wall, prev->stall_score_wall);
   classified = d64(cur->stall_score, prev->stall_score)
              + d64(cur->stall_raw, prev->stall_raw)
              + d64(cur->stall_port, prev->stall_port)
              + d64(cur->stall_flags, prev->stall_flags)
              + d64(cur->stall_extra, prev->stall_extra);
   total = d64(cur->stall_total, prev->stall_total);
   if (total > classified)
      s->stall[PERFADV_STALL_OTHER] += total - classified;
   if (cur->raw_by_op && cur->score_by_op)
   {
      for (i = 0; i < 64; i++)
      {
         s->raw_by_op[i] += d64(cur->raw_by_op[i], prev_raw[i]);
         s->score_by_op[i] += d64(cur->score_by_op[i], prev_score[i]);
      }
   }
}

static void emit_report(int partial);

void perf_advisor_frame(const struct PerfAdvFrame *in)
{
   int i;

   if (!perfAdvisorActive || !in)
      return;
   frames_seen++;
   if (!have_prev)
   {
      /* No baseline: this field only sets one. */
      take_snapshot(in);
      clear_field();
      return;
   }
   if (frames_seen <= cfg_skip)
   {
      take_snapshot(in);
      clear_field();
      if (frames_seen == cfg_skip)
         clear_window();
      return;
   }
   if (w_frames == 0)
      w_first = frames_seen - 1;

   w_frames++;
   w_sysclk_hz += in->sysclk_hz;
   w_risc_scale += in->risc_scale_pct ? (double)in->risc_scale_pct : 100.0;
   if (in->bus_valid)
   {
      w_bus_frames++;
      if (in->dram_timing)
         w_dram_frames++;
      if (in->dram_timing && in->dram_measured)
         w_blit_hold_frames++;
      w_field_clks += (double)in->bus.frame_clks;
      for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      {
         w_bus_x100[i] += (double)in->bus.x100[i];
         w_bus_count[i] += (double)in->bus.count[i];
      }
   }
   else
      /* Nominal field length; no rule reads the bus numbers then. */
      w_field_clks += in->sysclk_hz
                    / (in->field_hz > 0.0 ? in->field_hz : 60.0);
   w_hl += fr_hl;
   w_stopped += fr_stopped;
   w_gpu_run += fr_gpu_run;
   w_dsp_run += fr_dsp_run;
   w_m68k_insns += (double)(uint32_t)(in->m68k_insns - prev_m68k_insns);
   w_m68k_bus += (double)fr_m68k_bus;
   w_op_lines += (double)(uint32_t)(in->op_lines - prev_op_lines);
   w_op_objects += (double)(uint32_t)(in->op_objects - prev_op_objects);
   if (in->picture_valid)
   {
      w_picture_fields++;
      if (in->picture_changed)
         w_pictures++;
   }
   else if (in->picture_repeated)
      w_picture_fields++;   /* on screen, the picture before: no change */
   w_blits += fr_blits;
   w_blit_clks += (double)fr_blit_clks;
   for (i = 0; i < PERFADV_MASTER_COUNT; i++)
      w_blit_writes[i] += fr_blit_writes[i];
   add_risc(&w_gpu, &in->gpu, &prev_gpu, prev_gpu_raw, prev_gpu_score,
            in->gpu_pipe_timing);
   add_risc(&w_dsp, &in->dsp, &prev_dsp, prev_dsp_raw, prev_dsp_score,
            in->gpu_pipe_timing);

   take_snapshot(in);
   clear_field();

   if (w_frames >= cfg_every)
      emit_report(0);
}

int perf_advisor_need_baseline(void)
{
   return perfAdvisorActive && !have_prev;
}

void perf_advisor_baseline(const struct PerfAdvFrame *in)
{
   if (!perfAdvisorActive || !in)
      return;
   take_snapshot(in);
   clear_field();
}

/* ------------------------------------------------------------------ */
/* Report                                                                */
/* ------------------------------------------------------------------ */

static double pct(double part, double whole)
{
   return whole > 0.0 ? part * 100.0 / whole : 0.0;
}

static int top_op(const double *by_op)
{
   int i, best = -1;
   double v = 0.0;
   for (i = 0; i < 64; i++)
   {
      if (by_op[i] > v)
      {
         v = by_op[i];
         best = i;
      }
   }
   return best;
}

static void fill_risc(struct PerfAdvRisc *r, const struct RiscSum *s,
                      double n, double run, double hl, int ext_measured,
                      double ext_count, double ext_clks, double tick_hz,
                      double sys_hz, double field_ms)
{
   int i;

   memset(r, 0, sizeof(*r));
   r->insns_per_field = s->opcodes / n;
   r->delay_slots_per_field = s->delay_slots / n;
   r->running_pct = pct(run, hl);
   r->run_ms = field_ms * (hl > 0.0 ? run / hl : 0.0);
   r->ext_measured = ext_measured;
   r->top_raw_op = -1;
   r->top_score_op = -1;
   if (ext_measured)
   {
      r->ext_per_field = ext_count / n;
      r->ext_clks_per_field = ext_clks / n;
   }
   /* Measured only if the option was on for every field of the window
    * and the core issued anything under it. */
   r->stall_measured = s->pipe_frames == (uint32_t)n && s->ticks > 0.0;
   if (r->stall_measured)
   {
      double st = 0.0, wall, core;
      r->ticks_per_field = s->ticks / n;
      for (i = 0; i < PERFADV_STALL_COUNT; i++)
      {
         r->stall_per_field[i] = s->stall[i] / n;
         st += s->stall[i];
      }
      /* Two time domains: internal stalls are RISC ticks (they speed up
       * with the RISC Clock Scale), external waits are already system
       * clocks (memory does not).  Convert only the ticks by the scale. */
      wall = s->stall_wall < st ? s->stall_wall : st;
      core = st - wall;
      r->stall_wall_per_field = wall / n;
      r->score_wall_per_field =
         s->score_wall < s->stall[PERFADV_STALL_SCORE]
            ? s->score_wall / n : r->stall_per_field[PERFADV_STALL_SCORE];
      r->stall_pct = pct(st, s->ticks);
      r->stall_ms = (tick_hz > 0.0 ? core / n / tick_hz * 1000.0 : 0.0)
                  + (sys_hz > 0.0 ? wall / n / sys_hz * 1000.0 : 0.0);
      r->top_raw_op = top_op(s->raw_by_op);
      r->top_score_op = top_op(s->score_by_op);
   }
}

static void add_hint(struct PerfAdvReport *r, const char *id,
                     const char *proc, double cost, double saving,
                     const char *kind, const char *advice, const char *ref)
{
   struct PerfAdvHint *h;
   if (r->nhints >= PERFADV_MAX_HINTS)
      return;
   h = &r->hints[r->nhints++];
   memset(h, 0, sizeof(*h));
   h->id = id;
   h->processor = proc;
   h->cost_clks = cost;
   h->saving_clks = saving;
   h->saving_kind = kind;
   h->advice = advice;
   h->ref = ref;
}

static void sort_hints(struct PerfAdvReport *r)
{
   int i, j;
   for (i = 1; i < r->nhints; i++)
   {
      struct PerfAdvHint t = r->hints[i];
      j = i - 1;
      while (j >= 0 && r->hints[j].cost_clks < t.cost_clks)
      {
         r->hints[j + 1] = r->hints[j];
         j--;
      }
      r->hints[j + 1] = t;
   }
}

static const char *const ADV_M68K_STOP =
   "If the 68000 is only waiting here (polling a flag, a VBL counter or a "
   "GPU/DSP done word), let it wait in STOP for an interrupt instead of a "
   "loop: a stopped 68000 makes no bus cycles, so the bus it now spends "
   "polling goes to the other masters. Keep its real work in interrupt "
   "handlers.";
static const char *const REF_M68K_STOP =
   "docs/jtrm-clocks-timing.md Bus Priority (the 68000 is the lowest-"
   "priority master); MC68000 STOP instruction (68000 user manual). The "
   "saving is the 68000's own bus time: this core's model does not credit "
   "it to the other masters, so measure on hardware.";
static const char *const ADV_BLIT_BATCH =
   "Many small blits: merge the ones that share a setup. One blit can "
   "cover many lines with the outer count of B_COUNT and the A1/A2 step "
   "registers, and between blits write only the registers that change.";
static const char *const REF_BLIT_BATCH =
   "docs/jtrm-blitter.md (B_COUNT inner/outer loop, JTRM Rev 8 p.75; "
   "A1_STEP/A2_STEP). Setup cost per write is an estimate from the "
   "core's model (docs/perf-advisor.md).";
static const char *const ADV_HAZARD =
   "Reorder: put an independent instruction between an instruction and "
   "the one that uses its result (RAW), and issue loads and divides "
   "earlier than the first use of their result (scoreboard).";
static const char *const REF_HAZARD =
   "docs/risc-pipeline-counters.md; score-boarding JTRM Rev 8 pp.35-37 "
   "as cited in src/tom/gpu.c (#811). Counted only with GPU/DSP Pipeline "
   "Timing on.";
static const char *const ADV_FLAGS =
   "Put one instruction that does not touch the flags between a "
   "flag-setting instruction and the branch (or addc/subc) that reads "
   "the flags.";
static const char *const REF_FLAGS =
   "docs/risc-pipeline-counters.md (flags interlock, R3 of the core's "
   "pipeline model).";
static const char *const ADV_GPU_EXT =
   "Move the data the GPU loads most into its local RAM ($F03000-$F03FFF, "
   "4 KB): copy tables in once (or with the blitter) instead of loading "
   "them from DRAM in the inner loop. Local RAM loads stay off the "
   "external bus.";
static const char *const ADV_DSP_EXT =
   "Move the data the DSP loads most into its local RAM ($F1B000-$F1CFFF, "
   "8 KB): copy tables in once instead of loading them from DRAM in the "
   "inner loop. Local RAM loads stay off the external bus.";
static const char *const REF_EXT =
   "docs/jtrm-gpu-dsp.md (local RAM, LOAD/STORE: external memory costs "
   "many cycles, local RAM is fast); docs/bus-profiler.md (gpu_bus, "
   "dsp_bus).";
static const char *const ADV_BLIT_WAIT =
   "The GPU waited for running blits: do other GPU work between starting "
   "a blit and the next access to a blitter register, instead of polling "
   "B_CMD straight after B_CMD was written.";
static const char *const REF_BLIT_WAIT =
   "docs/bus-profiler.md (blit_gpu_wait); the blitter bus-time model in "
   "src/tom/blitter_mmio.c.";
static const char *const ADV_OP =
   "The Object Processor took a large share of the bus. Every phrase it "
   "fetches is bus time: fewer or narrower objects on busy lines, a lower "
   "pixel depth, or objects that stop at the visible edge cut its "
   "fetches.";
static const char *const REF_OP =
   "docs/jtrm-object-processor.md; docs/bus-profiler.md (op_hold). No "
   "saving is estimated: it depends on the display list.";

static void build_hints(struct PerfAdvReport *r, double n)
{
   double fc = r->field_clks;
   struct PerfAdvHint *h;

   /* R1: the 68000 waits for the bus and is never stopped. */
   if (r->bus_measured && r->m68k_wait_pct > RULE_M68K_WAIT_PCT
       && r->m68k_stopped_pct < RULE_M68K_STOPPED_PCT)
   {
      add_hint(r, "m68k_bus_wait", "68000",
               r->m68k_wait_pct * fc / 100.0, r->m68k_bus_clks_per_field,
               "upper_bound", ADV_M68K_STOP, REF_M68K_STOP);
      h = &r->hints[r->nhints - 1];
      sprintf(h->rule, "68000 waited %.1f%% of the field for the bus "
              "(> %.0f%%) and was stopped %.1f%% of it (< %.0f%%)",
              r->m68k_wait_pct, RULE_M68K_WAIT_PCT, r->m68k_stopped_pct,
              RULE_M68K_STOPPED_PCT);
   }

   /* R2: many small blits. */
   if (r->blits_per_field >= RULE_BLITS_PER_FIELD
       && (r->clks_per_blit < RULE_SMALL_BLIT_CLKS
           || r->blit_overhead_pct >= RULE_BLIT_OVERHEAD_PCT))
   {
      add_hint(r, "blit_batch", "blitter", r->setup_clks_per_field,
               r->setup_clks_per_field, "upper_bound", ADV_BLIT_BATCH,
               REF_BLIT_BATCH);
      h = &r->hints[r->nhints - 1];
      sprintf(h->rule, "%.1f blits per field (>= %.0f) at %.0f clocks each "
              "(< %.0f) or setup %.1f%% of each blit (>= %.0f%%)",
              r->blits_per_field, RULE_BLITS_PER_FIELD, r->clks_per_blit,
              RULE_SMALL_BLIT_CLKS, r->blit_overhead_pct,
              RULE_BLIT_OVERHEAD_PCT);
   }

   /* R3/R4 per RISC core. */
   {
      int k;
      for (k = 0; k < 2; k++)
      {
         const struct PerfAdvRisc *c = k ? &r->dsp : &r->gpu;
         const char *proc = k ? "DSP" : "GPU";
         /* RISC ticks -> system clocks: a tick is one system clock at the
          * stock clock scale. */
         double scale = w_frames ? (w_risc_scale / (double)w_frames) / 100.0
                                 : 1.0;
         if (scale <= 0.0)
            scale = 1.0;
         if (c->stall_measured && c->ticks_per_field > 0.0)
         {
            double hz = c->stall_per_field[PERFADV_STALL_RAW]
                      + c->stall_per_field[PERFADV_STALL_SCORE];
            double hpct = pct(hz, c->ticks_per_field);
            double fl = c->stall_per_field[PERFADV_STALL_FLAGS];
            double flpct = pct(fl, c->ticks_per_field);
            /* Scoreboard waits on external loads are already system
             * clocks; only the internal ticks scale. */
            double hz_clks = (hz - c->score_wall_per_field) / scale
                           + c->score_wall_per_field;
            if (hpct > RULE_HAZARD_PCT)
            {
               add_hint(r, k ? "dsp_data_hazards" : "gpu_data_hazards", proc,
                        hz_clks, hz_clks, "upper_bound", ADV_HAZARD,
                        REF_HAZARD);
               h = &r->hints[r->nhints - 1];
               sprintf(h->rule, "%s RAW + scoreboard stalls %.1f%% of its "
                       "ticks (> %.0f%%); most RAW paid by %s, most "
                       "scoreboard by %s", proc, hpct, RULE_HAZARD_PCT,
                       c->top_raw_op >= 0
                          ? perf_advisor_op_name(k, c->top_raw_op) : "none",
                       c->top_score_op >= 0
                          ? perf_advisor_op_name(k, c->top_score_op) : "none");
            }
            if (flpct > RULE_FLAGS_PCT)
            {
               add_hint(r, k ? "dsp_flags_interlock" : "gpu_flags_interlock",
                        proc, fl / scale, fl / scale, "upper_bound",
                        ADV_FLAGS, REF_FLAGS);
               h = &r->hints[r->nhints - 1];
               sprintf(h->rule, "%s flags-interlock stalls %.1f%% of its "
                       "ticks (> %.0f%%)", proc, flpct, RULE_FLAGS_PCT);
            }
         }
         if (c->ext_measured && fc > 0.0
             && pct(c->ext_clks_per_field, fc) > RULE_EXT_PCT)
         {
            add_hint(r, k ? "dsp_external_loads" : "gpu_external_loads",
                     proc, c->ext_clks_per_field, c->ext_clks_per_field,
                     "upper_bound", k ? ADV_DSP_EXT : ADV_GPU_EXT, REF_EXT);
            h = &r->hints[r->nhints - 1];
            sprintf(h->rule, "%s external loads/stores took %.1f%% of the "
                    "field (> %.0f%%): %.0f per field",
                    proc, pct(c->ext_clks_per_field, fc), RULE_EXT_PCT,
                    c->ext_per_field);
         }
      }
   }

   /* R5: the GPU waits out running blits. */
   if (fc > 0.0 && pct(r->gpu_blit_wait_clks_per_field, fc) > RULE_BLIT_WAIT_PCT)
   {
      add_hint(r, "gpu_blit_wait", "GPU", r->gpu_blit_wait_clks_per_field,
               r->gpu_blit_wait_clks_per_field, "upper_bound", ADV_BLIT_WAIT,
               REF_BLIT_WAIT);
      h = &r->hints[r->nhints - 1];
      sprintf(h->rule, "GPU waited for the blitter %.1f%% of the field "
              "(> %.0f%%)", pct(r->gpu_blit_wait_clks_per_field, fc),
              RULE_BLIT_WAIT_PCT);
   }

   /* R6: the Object Processor holds the bus. */
   if (r->bus_measured && r->share_pct[PERFADV_HOLD_OP] > RULE_OP_PCT)
   {
      add_hint(r, "op_bus", "OP", r->share_pct[PERFADV_HOLD_OP] * fc / 100.0,
               0.0, "not_estimated", ADV_OP, REF_OP);
      h = &r->hints[r->nhints - 1];
      sprintf(h->rule, "Object Processor held the bus %.1f%% of the field "
              "(> %.0f%%)", r->share_pct[PERFADV_HOLD_OP], RULE_OP_PCT);
   }
   (void)n;
   sort_hints(r);
}

static void build_report(struct PerfAdvReport *r, int partial)
{
   double n = (double)w_frames;
   double hz = w_sysclk_hz / n;
   double fc, clk_ms, sum;
   double waits, setup;
   double scale = w_risc_scale / n / 100.0;
   int i;

   memset(r, 0, sizeof(*r));
   r->first_frame = w_first;
   r->frames = w_frames;
   r->partial = partial;
   r->bus_measured = w_bus_frames == w_frames && w_dram_frames == w_frames;
   r->blit_hold_measured = r->bus_measured && w_blit_hold_frames == w_frames;
   fc = w_field_clks / n;
   r->field_clks = fc;
   clk_ms = hz > 0.0 ? 1000.0 / hz : 0.0;    /* ms per system clock */
   r->field_ms = fc * clk_ms;

   /* Bus time per field, system clocks. */
#define BUSC(cat) (w_bus_x100[cat] / 100.0 / n)
   waits = BUSC(BUSPROF_M68K_WAIT_ROM) + BUSC(BUSPROF_M68K_WAIT_DRAM)
         + BUSC(BUSPROF_M68K_WAIT_IO);
   r->m68k_bus_clks_per_field = w_m68k_bus / n * M68K_BUS_CYCLE_CLKS + waits;
   r->share_pct[PERFADV_HOLD_OP]      = pct(BUSC(BUSPROF_OP_HOLD), fc);
   /* The blitter's share is the bus time the profiler billed to it
    * (blit_hold), like every other share: the launch-time durations
    * (w_blit_clks) are not capped as the model's bill is, and are counted
    * whatever the timing options say.  Blits hold the bus in the model
    * only under DRAM Timing "measured"; otherwise the share is 0 and
    * blit_hold_measured says so. */
   r->share_pct[PERFADV_HOLD_BLITTER] = r->blit_hold_measured
      ? pct(BUSC(BUSPROF_BLIT_HOLD), fc) : 0.0;
   r->share_pct[PERFADV_HOLD_GPU]     = pct(BUSC(BUSPROF_GPU_BUS), fc);
   r->share_pct[PERFADV_HOLD_DSP]     = pct(BUSC(BUSPROF_DSP_BUS), fc);
   r->share_pct[PERFADV_HOLD_M68K]    = pct(r->m68k_bus_clks_per_field, fc);
   r->share_pct[PERFADV_HOLD_REFRESH] = pct(BUSC(BUSPROF_REFRESH_HOLD), fc);
   sum = 0.0;
   for (i = 0; i < PERFADV_HOLD_IDLE; i++)
      sum += r->share_pct[i];
   r->oversubscribed = sum > 100.0;
   r->share_pct[PERFADV_HOLD_IDLE] = sum < 100.0 ? 100.0 - sum : 0.0;

   /* 68000. */
   r->m68k_insns_per_field = w_m68k_insns / n;
   r->m68k_wait_pct = pct(BUSC(BUSPROF_M68K_STALLED) + waits, fc);
   r->m68k_stopped_pct = pct(w_stopped, w_hl);
   r->m68k_run_ms = r->field_ms * (w_hl > 0.0 ? 1.0 - w_stopped / w_hl : 1.0);
   r->m68k_wait_ms = (BUSC(BUSPROF_M68K_STALLED) + waits) * clk_ms;

   /* GPU / DSP.  External accesses come from the bus profiler, which sees
    * them while DRAM Timing or Pipeline Timing charges them. */
   fill_risc(&r->gpu, &w_gpu, n, w_gpu_run, w_hl,
             w_bus_frames == w_frames
                && (w_dram_frames == w_frames || w_gpu.pipe_frames == w_frames),
             w_bus_count[BUSPROF_GPU_BUS], w_bus_x100[BUSPROF_GPU_BUS] / 100.0,
             hz * (scale > 0.0 ? scale : 1.0), hz, r->field_ms);
   fill_risc(&r->dsp, &w_dsp, n, w_dsp_run, w_hl,
             w_bus_frames == w_frames
                && (w_dram_frames == w_frames || w_dsp.pipe_frames == w_frames),
             w_bus_count[BUSPROF_DSP_BUS], w_bus_x100[BUSPROF_DSP_BUS] / 100.0,
             hz * (scale > 0.0 ? scale : 1.0), hz, r->field_ms);
   r->gpu_blit_wait_clks_per_field = BUSC(BUSPROF_BLIT_GPU_WAIT);
   r->gpu.bus_ms = (r->gpu.ext_clks_per_field
                    + r->gpu_blit_wait_clks_per_field) * clk_ms;
   r->dsp.bus_ms = r->dsp.ext_clks_per_field * clk_ms;

   /* Blitter. */
   setup = 0.0;
   for (i = 0; i < PERFADV_MASTER_COUNT; i++)
      setup += w_blit_writes[i] * setup_write_clks[i];
   r->blits_per_field = w_blits / n;
   r->setup_clks_per_field = setup / n;
   if (w_blits > 0.0)
   {
      double writes = 0.0;
      for (i = 0; i < PERFADV_MASTER_COUNT; i++)
         writes += w_blit_writes[i];
      r->clks_per_blit = w_blit_clks / w_blits;
      r->setup_writes_per_blit = writes / w_blits;
      r->blit_overhead_pct = pct(setup, setup + w_blit_clks);
   }
   r->blit_ms = w_blit_clks / n * clk_ms;
   r->op_ms = BUSC(BUSPROF_OP_HOLD) * clk_ms;
#undef BUSC

   /* Object Processor. */
   r->op_lines_per_field = w_op_lines / n;
   r->op_objects_per_field = w_op_objects / n;
   r->op_objects_per_line = w_op_lines > 0.0 ? w_op_objects / w_op_lines
                                             : 0.0;

   /* Game terms: new pictures per second of emulated time, over the
    * fields whose on-screen picture is known: rendered ones and frameskip
    * repeats (docs/perf-advisor.md). */
   r->fields_per_second = r->field_ms > 0.0 ? 1000.0 / r->field_ms : 0.0;
   r->new_pictures = w_pictures;
   r->picture_fields = w_picture_fields;
   r->fps_from_picture = w_picture_fields > 0;
   r->fps = r->fps_from_picture
          ? (double)w_pictures / (double)w_picture_fields
            * r->fields_per_second
          : r->fields_per_second;

   build_hints(r, n);
}

/* --- output -------------------------------------------------------- */

/* A JSON number with `dec` decimals, written from integers: "%.2f" prints
 * a comma under a comma-decimal LC_NUMERIC, which is not JSON.  The whole
 * and the decimal parts are converted apart, so neither leaves 32 bits
 * (unsigned long is 32 bits on Windows and 32-bit ARM): values clamp at
 * 4.0e9, which a runaway blit's clocks can reach.  `dec` is 0 to 3. */
static void jnum(FILE *fp, double v, int dec)
{
   unsigned long ip, fp_part, mul = 1;
   int k, neg = v < 0.0;
   if (!(v == v))
      v = 0.0;
   if (neg)
      v = -v;
   if (v > 4.0e9)
      v = 4.0e9;
   for (k = 0; k < dec; k++)
      mul *= 10ul;
   ip = (unsigned long)v;                      /* < 2^32 after the clamp */
   fp_part = (unsigned long)((v - (double)ip) * (double)mul + 0.5);
   if (fp_part >= mul)                         /* rounded up to the next */
   {
      fp_part -= mul;
      ip++;
   }
   if (neg && (ip || fp_part))
      fputc('-', fp);
   if (dec > 0)
      fprintf(fp, "%lu.%0*lu", ip, dec, fp_part);
   else
      fprintf(fp, "%lu", ip);
}

static void jstr(FILE *fp, const char *s)
{
   fputc('"', fp);
   for (; s && *s; s++)
   {
      unsigned char c = (unsigned char)*s;
      if (c == '"' || c == '\\')
         fprintf(fp, "\\%c", c);
      else if (c < 0x20)
         fprintf(fp, "\\u%04x", c);
      else
         fputc(c, fp);
   }
   fputc('"', fp);
}

static void write_risc_json(FILE *fp, const struct PerfAdvRisc *c,
                            int is_dsp, double blit_wait)
{
   int i;
   fprintf(fp, "{\"insns_per_field\":");
   jnum(fp, c->insns_per_field, 1);
   fprintf(fp, ",\"delay_slots_per_field\":");
   jnum(fp, c->delay_slots_per_field, 1);
   fprintf(fp, ",\"running_pct\":");
   jnum(fp, c->running_pct, 2);
   fprintf(fp, ",\"ext_per_field\":");
   if (c->ext_measured)
      jnum(fp, c->ext_per_field, 1);
   else
      fprintf(fp, "null");
   fprintf(fp, ",\"ext_clks_per_field\":");
   if (c->ext_measured)
      jnum(fp, c->ext_clks_per_field, 1);
   else
      fprintf(fp, "null");
   if (!is_dsp)
   {
      fprintf(fp, ",\"blit_wait_clks_per_field\":");
      jnum(fp, blit_wait, 1);
   }
   fprintf(fp, ",\"stalls_measured\":%s,\"stalls\":",
           c->stall_measured ? "true" : "false");
   if (!c->stall_measured)
      fprintf(fp, "null}");
   else
   {
      fprintf(fp, "{\"ticks_per_field\":");
      jnum(fp, c->ticks_per_field, 1);
      fprintf(fp, ",\"stall_pct\":");
      jnum(fp, c->stall_pct, 2);
      fprintf(fp, ",\"per_field\":{");
      for (i = 0; i < PERFADV_STALL_COUNT; i++)
      {
         fprintf(fp, "%s\"%s\":", i ? "," : "", stall_names[i]);
         jnum(fp, c->stall_per_field[i], 1);
      }
      fprintf(fp, "},\"top_raw_op\":");
      if (c->top_raw_op >= 0)
         jstr(fp, perf_advisor_op_name(is_dsp, c->top_raw_op));
      else
         fprintf(fp, "null");
      fprintf(fp, ",\"top_score_op\":");
      if (c->top_score_op >= 0)
         jstr(fp, perf_advisor_op_name(is_dsp, c->top_score_op));
      else
         fprintf(fp, "null");
      fprintf(fp, "}}");
   }
}

static void write_json(FILE *fp, const struct PerfAdvReport *r)
{
   int i;
   double ms = r->field_clks > 0.0 ? r->field_ms / r->field_clks : 0.0;

   fprintf(fp, "{\"report\":%lu,\"first_frame\":%lu,\"frames\":%lu,"
               "\"partial\":%s,\"bus_measured\":%s,"
               "\"blit_hold_measured\":%s,\"field_clks\":",
           (unsigned long)reports_done, (unsigned long)r->first_frame,
           (unsigned long)r->frames, r->partial ? "true" : "false",
           r->bus_measured ? "true" : "false",
           r->blit_hold_measured ? "true" : "false");
   jnum(fp, r->field_clks, 0);
   fprintf(fp, ",\"field_ms\":");
   jnum(fp, r->field_ms, 3);
   fprintf(fp, ",\"game\":{\"fps\":");
   jnum(fp, r->fps, 3);
   fprintf(fp, ",\"fps_source\":\"%s\",\"fields_per_second\":",
           r->fps_from_picture ? "picture" : "field_rate");
   jnum(fp, r->fields_per_second, 3);
   fprintf(fp, ",\"new_pictures\":%lu,\"picture_fields\":%lu}",
           (unsigned long)r->new_pictures, (unsigned long)r->picture_fields);
   fprintf(fp, ",\"bus_share_pct\":{");
   for (i = 0; i < PERFADV_HOLD_COUNT; i++)
   {
      fprintf(fp, "%s\"%s\":", i ? "," : "", holder_names[i]);
      jnum(fp, r->share_pct[i], 2);
   }
   fprintf(fp, "},\"oversubscribed\":%s,\"m68k\":{\"insns_per_field\":",
           r->oversubscribed ? "true" : "false");
   jnum(fp, r->m68k_insns_per_field, 1);
   fprintf(fp, ",\"bus_wait_pct\":");
   jnum(fp, r->m68k_wait_pct, 2);
   fprintf(fp, ",\"stopped_pct\":");
   jnum(fp, r->m68k_stopped_pct, 2);
   fprintf(fp, ",\"bus_clks_per_field\":");
   jnum(fp, r->m68k_bus_clks_per_field, 1);
   fprintf(fp, "},\"gpu\":");
   write_risc_json(fp, &r->gpu, 0, r->gpu_blit_wait_clks_per_field);
   fprintf(fp, ",\"dsp\":");
   write_risc_json(fp, &r->dsp, 1, 0.0);
   fprintf(fp, ",\"blitter\":{\"blits_per_field\":");
   jnum(fp, r->blits_per_field, 2);
   fprintf(fp, ",\"clks_per_blit\":");
   jnum(fp, r->clks_per_blit, 1);
   fprintf(fp, ",\"setup_writes_per_blit\":");
   jnum(fp, r->setup_writes_per_blit, 2);
   fprintf(fp, ",\"setup_clks_per_field\":");
   jnum(fp, r->setup_clks_per_field, 1);
   fprintf(fp, ",\"overhead_pct\":");
   jnum(fp, r->blit_overhead_pct, 2);
   fprintf(fp, "},\"op\":{\"lines_per_field\":");
   jnum(fp, r->op_lines_per_field, 1);
   fprintf(fp, ",\"objects_per_field\":");
   jnum(fp, r->op_objects_per_field, 1);
   fprintf(fp, ",\"objects_per_line\":");
   jnum(fp, r->op_objects_per_line, 2);
   fprintf(fp, "},\"ms_per_field\":{\"field\":");
   jnum(fp, r->field_ms, 3);
   fprintf(fp, ",\"m68k_run\":");
   jnum(fp, r->m68k_run_ms, 3);
   fprintf(fp, ",\"m68k_bus_wait\":");
   jnum(fp, r->m68k_wait_ms, 3);
   fprintf(fp, ",\"gpu_run\":");
   jnum(fp, r->gpu.run_ms, 3);
   fprintf(fp, ",\"gpu_bus\":");
   jnum(fp, r->gpu.bus_ms, 3);
   fprintf(fp, ",\"gpu_stall\":");
   if (r->gpu.stall_measured)
      jnum(fp, r->gpu.stall_ms, 3);
   else
      fprintf(fp, "null");
   fprintf(fp, ",\"dsp_run\":");
   jnum(fp, r->dsp.run_ms, 3);
   fprintf(fp, ",\"dsp_bus\":");
   jnum(fp, r->dsp.bus_ms, 3);
   fprintf(fp, ",\"dsp_stall\":");
   if (r->dsp.stall_measured)
      jnum(fp, r->dsp.stall_ms, 3);
   else
      fprintf(fp, "null");
   fprintf(fp, ",\"blitter\":");
   jnum(fp, r->blit_ms, 3);
   fprintf(fp, ",\"op\":");
   jnum(fp, r->op_ms, 3);
   fprintf(fp, "},\"hints\":[");
   for (i = 0; i < r->nhints; i++)
   {
      const struct PerfAdvHint *h = &r->hints[i];
      fprintf(fp, "%s{\"rank\":%d,\"id\":", i ? "," : "", i + 1);
      jstr(fp, h->id);
      fprintf(fp, ",\"processor\":");
      jstr(fp, h->processor);
      fprintf(fp, ",\"cost_clks_per_field\":");
      jnum(fp, h->cost_clks, 0);
      fprintf(fp, ",\"cost_ms_per_field\":");
      jnum(fp, h->cost_clks * ms, 3);
      fprintf(fp, ",\"saving_clks_per_field\":");
      jnum(fp, h->saving_clks, 0);
      fprintf(fp, ",\"saving_ms_per_field\":");
      jnum(fp, h->saving_clks * ms, 3);
      fprintf(fp, ",\"saving_kind\":");
      jstr(fp, h->saving_kind);
      fprintf(fp, ",\"rule\":");
      jstr(fp, h->rule);
      fprintf(fp, ",\"advice\":");
      jstr(fp, h->advice);
      fprintf(fp, ",\"ref\":");
      jstr(fp, h->ref);
      fprintf(fp, "}");
   }
   fprintf(fp, "]}\n");
}

static void stall_text(char *buf, size_t size, const struct PerfAdvRisc *c)
{
   if (!c->stall_measured)
   {
      snprintf(buf, size, "stalls not measured");
      return;
   }
   snprintf(buf, size, "stalls %.1f%% (score %.0f raw %.0f port %.0f flags %.0f "
           "extra %.0f other %.0f ticks/field)", c->stall_pct,
           c->stall_per_field[PERFADV_STALL_SCORE],
           c->stall_per_field[PERFADV_STALL_RAW],
           c->stall_per_field[PERFADV_STALL_PORT],
           c->stall_per_field[PERFADV_STALL_FLAGS],
           c->stall_per_field[PERFADV_STALL_EXTRA],
           c->stall_per_field[PERFADV_STALL_OTHER]);
}

static void write_log(const struct PerfAdvReport *r)
{
   char buf[1536];
   char st[160];
   char ext[64];
   char gst[32], dst[32];
   char bl[24];
   int i;
   double ms = r->field_clks > 0.0 ? r->field_ms / r->field_clks : 0.0;

   if (r->blit_hold_measured)
      snprintf(bl, sizeof(bl), "%.1f%%", r->share_pct[PERFADV_HOLD_BLITTER]);
   else
      snprintf(bl, sizeof(bl), "n/m");
   snprintf(buf, sizeof(buf), "[adviser] %lu fields%s of %.2f ms: bus OP "
            "%.1f%% blitter %s GPU %.1f%% DSP %.1f%% 68K %.1f%% refresh "
            "%.1f%% idle %.1f%%%s",
            (unsigned long)r->frames, r->partial ? " (partial)" : "",
            r->field_ms, r->share_pct[PERFADV_HOLD_OP], bl,
            r->share_pct[PERFADV_HOLD_GPU], r->share_pct[PERFADV_HOLD_DSP],
            r->share_pct[PERFADV_HOLD_M68K],
            r->share_pct[PERFADV_HOLD_REFRESH],
            r->share_pct[PERFADV_HOLD_IDLE],
            !r->bus_measured ? " (bus not measured: DRAM Timing is off)"
            : !r->blit_hold_measured ? " (blitter hold needs DRAM Timing "
                                       "Measured)" : "");
   out_log(buf);
   sprintf(buf, "[adviser] 68K %.0f insn/field, bus wait %.1f%%, stopped "
           "%.1f%%", r->m68k_insns_per_field, r->m68k_wait_pct,
           r->m68k_stopped_pct);
   out_log(buf);
   for (i = 0; i < 2; i++)
   {
      const struct PerfAdvRisc *c = i ? &r->dsp : &r->gpu;
      stall_text(st, sizeof(st), c);
      if (c->ext_measured)
         sprintf(ext, "%.0f ext loads/stores/field", c->ext_per_field);
      else
         snprintf(ext, sizeof(ext), "ext loads/stores not measured");
      sprintf(buf, "[adviser] %s %.0f insn/field, running %.1f%%, %s, %s",
              i ? "DSP" : "GPU", c->insns_per_field, c->running_pct, ext, st);
      out_log(buf);
   }
   sprintf(buf, "[adviser] blitter %.1f blits/field, %.0f clks/blit, %.1f "
           "setup writes/blit (%.1f%% of each blit)", r->blits_per_field,
           r->clks_per_blit, r->setup_writes_per_blit, r->blit_overhead_pct);
   out_log(buf);
   sprintf(buf, "[adviser] OP %.2f objects/line over %.0f lines/field (%.0f "
           "objects/field)", r->op_objects_per_line, r->op_lines_per_field,
           r->op_objects_per_field);
   out_log(buf);
   if (r->fps_from_picture)
      sprintf(buf, "[adviser] game %.2f fps while the picture changes (new "
              "picture on %lu of %lu fields at %.2f fields/s)", r->fps,
              (unsigned long)r->new_pictures,
              (unsigned long)r->picture_fields, r->fields_per_second);
   else
      sprintf(buf, "[adviser] game %.2f fps: the field rate, no picture was "
              "measured", r->fps);
   out_log(buf);
   if (r->gpu.stall_measured)
      sprintf(gst, "%.2f", r->gpu.stall_ms);
   else
      snprintf(gst, sizeof(gst), "n/m");
   if (r->dsp.stall_measured)
      sprintf(dst, "%.2f", r->dsp.stall_ms);
   else
      snprintf(dst, sizeof(dst), "n/m");
   sprintf(buf, "[adviser] ms/field: 68K run %.2f wait %.2f | GPU run %.2f "
           "bus %.2f stall %s | DSP run %.2f bus %.2f stall %s | blitter "
           "%.2f | OP %.2f",
           r->m68k_run_ms, r->m68k_wait_ms, r->gpu.run_ms, r->gpu.bus_ms,
           gst, r->dsp.run_ms, r->dsp.bus_ms, dst, r->blit_ms, r->op_ms);
   out_log(buf);
   if (r->nhints == 0)
      out_log("[adviser] no hints: no rule fired");
   for (i = 0; i < r->nhints; i++)
   {
      const struct PerfAdvHint *h = &r->hints[i];
      sprintf(buf, "[adviser] #%d %s (%s): costs %.2f ms/field, saves %s "
              "%.2f ms. %s. %s Ref: %s",
              i + 1, h->id, h->processor, h->cost_clks * ms,
              h->saving_kind[0] == 'u' ? "up to"
                 : h->saving_kind[0] == 'n' ? "(not estimated)" : "about",
              h->saving_clks * ms, h->rule, h->advice, h->ref);
      out_log(buf);
   }
}

static void emit_report(int partial)
{
   if (w_frames == 0)
      return;
   build_report(&last, partial);
   have_last = 1;
   if (out_file)
   {
      write_json(out_file, &last);
      fflush(out_file);
      if (ferror(out_file))
      {
         fclose(out_file);
         out_file = NULL;
         out_mask &= ~PERFADV_OUT_JSON;
         if (out_log)
            out_log("[adviser] writing the adviser file failed: JSON "
                    "output is off");
      }
   }
   if ((out_mask & PERFADV_OUT_LOG) && out_log)
      write_log(&last);
   reports_done++;
   clear_window();
}

/* ------------------------------------------------------------------ */
/* Configuration                                                         */
/* ------------------------------------------------------------------ */

static void reset_all(void)
{
   have_prev = 0;
   have_last = 0;
   frames_seen = 0;
   reports_done = 0;
   clear_field();
   clear_window();
   memset(&last, 0, sizeof(last));
}

void perf_advisor_shutdown(void)
{
   req_valid = 0;
   if (!perfAdvisorActive)
      return;
   if (w_frames > 0)
      emit_report(1);
   perfAdvisorActive = 0;
   if (out_file)
   {
      if (fclose(out_file) != 0 && out_log)
         out_log("[adviser] writing the adviser file failed: the file is "
                 "incomplete");
      out_file = NULL;
   }
   out_mask = 0;
   out_log = NULL;
}

void perf_advisor_configure(int mask, const char *json_path, uint32_t every,
                            uint32_t skip, perf_advisor_log_t log_fn)
{
   if (!json_path)
      json_path = "";
   if (every == 0)
      every = 1;
   if ((mask & PERFADV_OUT_JSON)
       && (!json_path[0] || strlen(json_path) >= PA_PATH_MAX))
      mask &= ~PERFADV_OUT_JSON;
   if (mask == 0)
   {
      perf_advisor_shutdown();
      return;
   }
   if (req_valid && mask == req_mask && every == req_every
       && skip == req_skip
       && (!(mask & PERFADV_OUT_JSON) || strcmp(json_path, req_path) == 0))
   {
      if (perfAdvisorActive)
         out_log = log_fn;
      return;
   }
   perf_advisor_shutdown();
   reset_all();
   req_valid = 1;
   req_mask = mask;
   req_every = every;
   req_skip = skip;
   req_path[0] = '\0';
   if (mask & PERFADV_OUT_JSON)
      snprintf(req_path, sizeof(req_path), "%s", json_path);
   cfg_every = every;
   cfg_skip = skip;
   out_log = log_fn;
   if (mask & PERFADV_OUT_JSON)
   {
      out_file = fopen(json_path, "w");
      if (!out_file)
      {
         mask &= ~PERFADV_OUT_JSON;
         if (log_fn)
            log_fn("[adviser] could not open the adviser file for writing");
      }
   }
   if (mask == 0)
   {
      /* Log off and the file would not open: nothing to report to, but
       * keep the request so a repeat does not retry every option read. */
      out_log = NULL;
      return;
   }
   out_mask = mask;
   perfAdvisorActive = 1;
}
