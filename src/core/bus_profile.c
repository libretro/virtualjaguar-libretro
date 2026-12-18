/*
 * bus_profile.c -- per-frame bus-time profiler.  See bus_profile.h.
 */

#include "bus_profile.h"
#include "bus_trace.h"   /* bus_trace_observer_reset, bus_trace_owns_file,
                            * busTraceActive */
#include <stdio.h>
#include <string.h>

int busProfileActive = 0;

/* Keep in sync with enum BusProfCat. */
static const char *const busprof_names[BUSPROF_CAT_COUNT] =
{
   "m68k_wait_rom",
   "m68k_wait_dram",
   "m68k_wait_io",
   "gpu_bus",
   "dsp_bus",
   "op_hold",
   "refresh_hold",
   "risc_hold",
   "blit_hold",
   "blit_gpu_wait",
   "m68k_stalled"
};

/* Keep in sync with enum BusProfEvent. */
static const char *const busprof_ev_names[BUSPROF_EV_COUNT] =
{
   "dram_row_hits",
   "dram_page_misses",
   "refresh_cycles",
   "m68k_handovers"
};

/* The four holds, i.e. who kept the 68000 off the bus. */
static const int busprof_holders[4] =
{
   BUSPROF_OP_HOLD, BUSPROF_REFRESH_HOLD, BUSPROF_RISC_HOLD, BUSPROF_BLIT_HOLD
};
static const char *const busprof_holder_names[4] =
{
   "op", "refresh", "risc", "blitter"
};

#define BUSPROF_LOG_EVERY 60   /* frames between log lines */
#define BUSPROF_PATH_MAX  1024

static struct BusProfFrame cur;       /* frame in progress               */
static struct BusProfFrame last;      /* last closed frame               */
static int have_last = 0;
static uint32_t line_clks[BUSPROF_MAX_LINES];
/* OP, refresh and RISC holds of the halfline in progress.  The halfline
 * callback caps their sum before billing the 68K, so they are held here
 * until bus_profile_halfline() says how much was billed. */
static uint64_t hl_x100[BUSPROF_CAT_COUNT];

/* Totals since profiling started, for the closing summary. */
static double sum_x100[BUSPROF_CAT_COUNT];
static double max_x100[BUSPROF_CAT_COUNT];
static double sum_frame_clks;
static uint32_t frames_done;
static double sum_ev[BUSPROF_EV_COUNT];
static uint32_t worst_frame;          /* frame with the most 68K stall   */
static double worst_frame_stall_x100;

/* Totals since the last log line. */
static double win_x100[BUSPROF_CAT_COUNT];
static double win_ev[BUSPROF_EV_COUNT];
static double win_frame_clks;
static uint32_t win_frames;
static uint32_t win_worst_line;
static uint32_t win_worst_line_clks;

static int out_mask = 0;
static FILE *out_file = NULL;
static bus_profile_log_t out_log = NULL;

/* The last request as the caller made it.  out_mask can end up smaller
 * (the file would not open, or a write failed), and a repeat of the same
 * request must not restart the run because of that. */
static int req_valid = 0;
static int req_mask = 0;
static char req_path[BUSPROF_PATH_MAX];
/* The JSON file was left out because the bus trace held it, and the log
 * function the request named (out_log is cleared when nothing is left),
 * so bus_profile_trace_released can start the request again. */
static int req_yielded = 0;
static bus_profile_log_t req_log = NULL;

const char *bus_profile_cat_name(int cat)
{
   if (cat < 0 || cat >= BUSPROF_CAT_COUNT)
      return NULL;
   return busprof_names[cat];
}

const char *bus_profile_event_name(int ev)
{
   if (ev < 0 || ev >= BUSPROF_EV_COUNT)
      return NULL;
   return busprof_ev_names[ev];
}

const struct BusProfFrame *bus_profile_last(void)
{
   return have_last ? &last : NULL;
}

static void busprof_reset_totals(void)
{
   memset(&cur, 0, sizeof(cur));
   memset(&last, 0, sizeof(last));
   memset(line_clks, 0, sizeof(line_clks));
   memset(hl_x100, 0, sizeof(hl_x100));
   memset(sum_x100, 0, sizeof(sum_x100));
   memset(max_x100, 0, sizeof(max_x100));
   memset(win_x100, 0, sizeof(win_x100));
   memset(sum_ev, 0, sizeof(sum_ev));
   memset(win_ev, 0, sizeof(win_ev));
   have_last = 0;
   sum_frame_clks = 0.0;
   frames_done = 0;
   worst_frame = 0;
   worst_frame_stall_x100 = 0.0;
   win_frame_clks = 0.0;
   win_frames = 0;
   win_worst_line = 0;
   win_worst_line_clks = 0;
}

void bus_profile_add(int cat, uint32_t x100, uint32_t n)
{
   if (cat < 0 || cat >= BUSPROF_CAT_COUNT)
      return;
   if (cat == BUSPROF_OP_HOLD || cat == BUSPROF_REFRESH_HOLD
       || cat == BUSPROF_RISC_HOLD)
      hl_x100[cat] += x100;
   else
      cur.x100[cat] += x100;
   cur.count[cat] += n;
}

void bus_profile_event(int ev, uint32_t n)
{
   if (ev < 0 || ev >= BUSPROF_EV_COUNT)
      return;
   cur.ev[ev] += n;
}

/* Move the pending halfline holds into the frame.  billed_x100 is what the
 * 68K was charged for them; when the caller's cap cut the charge, each
 * holder keeps its share of what was billed.  Pass NULL to keep them
 * whole. */
static void busprof_commit_halfline(const uint64_t *billed_x100)
{
   static const int cats[3] =
   {
      BUSPROF_OP_HOLD, BUSPROF_REFRESH_HOLD, BUSPROF_RISC_HOLD
   };
   uint64_t sum = 0;
   int i;
   for (i = 0; i < 3; i++)
      sum += hl_x100[cats[i]];
   for (i = 0; i < 3; i++)
   {
      uint64_t v = hl_x100[cats[i]];
      if (billed_x100 && sum > *billed_x100)
         v = (v * *billed_x100) / sum;
      cur.x100[cats[i]] += v;
      hl_x100[cats[i]] = 0;
   }
}

void bus_profile_halfline(uint32_t halfline, uint32_t hold_clks,
                          uint32_t halfline_clks)
{
   uint32_t line = halfline >> 1;
   uint64_t billed = (uint64_t)hold_clks * 100u;
   busprof_commit_halfline(&billed);
   cur.frame_clks += halfline_clks;
   if (line < BUSPROF_MAX_LINES)
      line_clks[line] += hold_clks;
}

/* Index into busprof_holders[] of the largest hold, -1 when all are 0. */
static int busprof_top_holder(const double *x100)
{
   int i, top = -1;
   double best = 0.0;
   for (i = 0; i < 4; i++)
   {
      if (x100[busprof_holders[i]] > best)
      {
         best = x100[busprof_holders[i]];
         top = i;
      }
   }
   return top;
}

static double busprof_pct(double x100, double frame_clks)
{
   if (frame_clks <= 0.0)
      return 0.0;
   return x100 / frame_clks;   /* x100 / clks == percent */
}

/* A percentage as JSON, two decimals.  Written from integers: "%.2f"
 * prints a comma under a frontend's comma-decimal LC_NUMERIC, which is
 * not a JSON number. */
static void busprof_write_pct(FILE *fp, double pct)
{
   unsigned long v;
   if (!(pct > 0.0))
      pct = 0.0;
   if (pct > 1000000.0)
      pct = 1000000.0;
   v = (unsigned long)(pct * 100.0 + 0.5);
   fprintf(fp, "%lu.%02lu", v / 100ul, v % 100ul);
}

static void busprof_write_frame(const struct BusProfFrame *f)
{
   int i, top;
   double x[BUSPROF_CAT_COUNT];

   if (!out_file)
      return;
   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      x[i] = (double)f->x100[i];
   top = busprof_top_holder(x);
   fprintf(out_file, "{\"frame\":%lu,\"frame_clks\":%lu,\"clks\":{",
           (unsigned long)f->frame, (unsigned long)f->frame_clks);
   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%.0f", i ? "," : "", busprof_names[i],
              x[i] / 100.0);
   fprintf(out_file, "},\"count\":{");
   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%lu", i ? "," : "", busprof_names[i],
              (unsigned long)f->count[i]);
   fprintf(out_file, "},\"m68k_stalled_pct\":");
   busprof_write_pct(out_file,
         busprof_pct(x[BUSPROF_M68K_STALLED], (double)f->frame_clks));
   fprintf(out_file, ",\"top_holder\":");
   if (top >= 0)
      fprintf(out_file, "\"%s\"", busprof_holder_names[top]);
   else
      fprintf(out_file, "null");
   fprintf(out_file, ",\"worst_line\":%lu,\"worst_line_clks\":%lu",
           (unsigned long)f->worst_line, (unsigned long)f->worst_line_clks);
   fprintf(out_file, ",\"events\":{");
   for (i = 0; i < BUSPROF_EV_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%lu", i ? "," : "", busprof_ev_names[i],
              (unsigned long)f->ev[i]);
   fprintf(out_file, "}}\n");
}

/* A write to the file failed (disk full, device gone).  Stop writing so
 * the run does not go on producing a file that looks complete, and say so
 * once. */
static void busprof_drop_json(void)
{
   if (!out_file)
      return;
   fclose(out_file);
   out_file = NULL;
   out_mask &= ~BUSPROF_OUT_JSON;
   if (out_log)
      out_log("[bus] writing the bus profile file failed: the file is "
              "incomplete and JSON output is off");
   if (out_mask == 0)
   {
      busProfileActive = 0;
      out_log = NULL;
   }
}

/* Share of DRAM accesses that changed the row, in percent. */
static double busprof_miss_pct(const double *ev)
{
   double n = ev[BUSPROF_EV_DRAM_ROW_HIT] + ev[BUSPROF_EV_DRAM_PAGE_MISS];
   return n > 0.0 ? ev[BUSPROF_EV_DRAM_PAGE_MISS] * 100.0 / n : 0.0;
}

static void busprof_log_window(void)
{
   /* About 300 characters of text, 4 + 10 + 3 numbers and a name: room
    * for every number at its widest. */
   char buf[640];
   int top;

   if (!out_log || win_frames == 0)
      return;
   top = busprof_top_holder(win_x100);
   sprintf(buf,
           "[bus] %lu frames: 68K held off %.1f%% (blitter %.1f%% OP %.1f%% "
           "RISC %.1f%% refresh %.1f%%), 68K waits ROM %.1f%% DRAM %.1f%%, "
           "GPU bus %.1f%%, DSP bus %.1f%%, top holder %s, worst line %lu "
           "(%lu clks), DRAM row hits %.0f, page misses %.1f%% of %.0f, "
           "refresh %.0f, 68K handovers %.0f",
           (unsigned long)win_frames,
           busprof_pct(win_x100[BUSPROF_M68K_STALLED], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_BLIT_HOLD], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_OP_HOLD], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_RISC_HOLD], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_REFRESH_HOLD], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_M68K_WAIT_ROM], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_M68K_WAIT_DRAM], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_GPU_BUS], win_frame_clks),
           busprof_pct(win_x100[BUSPROF_DSP_BUS], win_frame_clks),
           top >= 0 ? busprof_holder_names[top] : "none",
           (unsigned long)win_worst_line,
           (unsigned long)win_worst_line_clks,
           win_ev[BUSPROF_EV_DRAM_ROW_HIT],
           busprof_miss_pct(win_ev),
           win_ev[BUSPROF_EV_DRAM_ROW_HIT] + win_ev[BUSPROF_EV_DRAM_PAGE_MISS],
           win_ev[BUSPROF_EV_REFRESH],
           win_ev[BUSPROF_EV_M68K_HANDOVER]);
   out_log(buf);
   memset(win_x100, 0, sizeof(win_x100));
   memset(win_ev, 0, sizeof(win_ev));
   win_frame_clks = 0.0;
   win_frames = 0;
   win_worst_line = 0;
   win_worst_line_clks = 0;
}

void bus_profile_end_frame(void)
{
   uint32_t i;
   double stall;

   /* Holds taken outside a halfline (tests, tools) were never capped. */
   busprof_commit_halfline(NULL);
   cur.worst_line = 0;
   cur.worst_line_clks = 0;
   for (i = 0; i < BUSPROF_MAX_LINES; i++)
   {
      if (line_clks[i] > cur.worst_line_clks)
      {
         cur.worst_line_clks = line_clks[i];
         cur.worst_line = i;
      }
   }
   cur.frame = frames_done;

   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
   {
      double v = (double)cur.x100[i];
      sum_x100[i] += v;
      win_x100[i] += v;
      if (v > max_x100[i])
         max_x100[i] = v;
   }
   for (i = 0; i < BUSPROF_EV_COUNT; i++)
   {
      sum_ev[i] += (double)cur.ev[i];
      win_ev[i] += (double)cur.ev[i];
   }
   sum_frame_clks += (double)cur.frame_clks;
   win_frame_clks += (double)cur.frame_clks;
   if (cur.worst_line_clks > win_worst_line_clks)
   {
      win_worst_line_clks = cur.worst_line_clks;
      win_worst_line = cur.worst_line;
   }
   stall = (double)cur.x100[BUSPROF_M68K_STALLED];
   if (stall > worst_frame_stall_x100)
   {
      worst_frame_stall_x100 = stall;
      worst_frame = cur.frame;
   }
   frames_done++;
   win_frames++;

   if (out_file)
   {
      busprof_write_frame(&cur);
      if (ferror(out_file))
         busprof_drop_json();
   }
   if ((out_mask & BUSPROF_OUT_LOG) && win_frames >= BUSPROF_LOG_EVERY)
      busprof_log_window();

   last = cur;
   have_last = 1;
   memset(&cur, 0, sizeof(cur));
   memset(line_clks, 0, sizeof(line_clks));
}

static void busprof_write_summary(void)
{
   int i, top;

   if (!out_file)
      return;
   top = busprof_top_holder(sum_x100);
   fprintf(out_file, "{\"summary\":true,\"frames\":%lu,\"avg_frame_clks\":%.0f,"
                     "\"avg_clks\":{",
           (unsigned long)frames_done,
           frames_done ? sum_frame_clks / (double)frames_done : 0.0);
   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%.0f", i ? "," : "", busprof_names[i],
              frames_done ? sum_x100[i] / 100.0 / (double)frames_done : 0.0);
   fprintf(out_file, "},\"max_clks\":{");
   for (i = 0; i < BUSPROF_CAT_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%.0f", i ? "," : "", busprof_names[i],
              max_x100[i] / 100.0);
   fprintf(out_file, "},\"m68k_stalled_pct\":");
   busprof_write_pct(out_file,
         busprof_pct(sum_x100[BUSPROF_M68K_STALLED], sum_frame_clks));
   fprintf(out_file, ",\"top_holder\":");
   if (top >= 0)
      fprintf(out_file, "\"%s\"", busprof_holder_names[top]);
   else
      fprintf(out_file, "null");
   fprintf(out_file, ",\"worst_frame\":%lu,\"worst_frame_stalled_clks\":%.0f",
           (unsigned long)worst_frame, worst_frame_stall_x100 / 100.0);
   fprintf(out_file, ",\"total_events\":{");
   for (i = 0; i < BUSPROF_EV_COUNT; i++)
      fprintf(out_file, "%s\"%s\":%.0f", i ? "," : "", busprof_ev_names[i],
              sum_ev[i]);
   fprintf(out_file, "},\"dram_page_miss_pct\":");
   busprof_write_pct(out_file, busprof_miss_pct(sum_ev));
   fprintf(out_file, "}\n");
}

void bus_profile_shutdown(void)
{
   req_valid = 0;
   if (!busProfileActive)
      return;
   busProfileActive = 0;
   if (out_mask & BUSPROF_OUT_LOG)
      busprof_log_window();
   if (out_file)
   {
      int failed;

      busprof_write_summary();
      /* stdio buffers, so a full disk can first show at the close */
      failed = ferror(out_file);
      if (fclose(out_file) != 0)
         failed = 1;
      out_file = NULL;
      if (failed && out_log)
         out_log("[bus] writing the bus profile file failed: the file is "
                 "incomplete");
   }
   out_mask = 0;
   out_log = NULL;
}

const char *bus_profile_json_path(void)
{
   return out_file ? req_path : NULL;
}

void bus_profile_configure(int mask, const char *json_path,
                           bus_profile_log_t log_fn)
{
   if (!json_path)
      json_path = "";
   if (mask & BUSPROF_OUT_JSON)
   {
      if (!json_path[0] || strlen(json_path) >= BUSPROF_PATH_MAX)
         mask &= ~BUSPROF_OUT_JSON;
   }
   if (mask == 0)
   {
      bus_profile_shutdown();
      return;
   }
   /* Same request as the last one: keep the run, its totals and its
    * file.  That holds when the file would not open or a write failed
    * too: the run goes on with what is left (the log, or nothing) and
    * the file is not tried again until the request changes.
    *
    * BUSPROF_OUT_QUIET produces no output, so a request that differs
    * only in it (the performance adviser came on or went off) is the
    * same run: a profile the user started keeps its totals and its file.
    * QUIET alone can still start a run that had stopped (nothing else
    * left to write to) or end one that only QUIET kept going. */
   /* That holds while the bus trace keeps the JSON file too, but not
    * once it has let it go: then the run starts again with its file. */
   if (req_valid
       && (mask & ~BUSPROF_OUT_QUIET) == (req_mask & ~BUSPROF_OUT_QUIET)
       && (!(mask & BUSPROF_OUT_JSON) || strcmp(json_path, req_path) == 0)
       && !(req_yielded && !bus_trace_owns_file(req_path)))
   {
      req_log = log_fn;
      req_mask = mask;
      out_mask = (out_mask & ~BUSPROF_OUT_QUIET) | (mask & BUSPROF_OUT_QUIET);
      if (out_mask && !busProfileActive)
      {
         busprof_reset_totals();
         busProfileActive = 1;
      }
      else if (!out_mask && busProfileActive)
         busProfileActive = 0;
      out_log = busProfileActive ? log_fn : NULL;
      return;
   }
   bus_profile_shutdown();
   busprof_reset_totals();
   /* A new run: its first DRAM access is a page miss (bus_trace.h).  A
    * running bus trace has had the observer follow every access, so its
    * open row is still right and is kept. */
   if (!busTraceActive)
      bus_trace_observer_reset();
   req_valid = 1;
   req_mask = mask;
   req_path[0] = '\0';
   if (mask & BUSPROF_OUT_JSON)   /* under BUSPROF_PATH_MAX: checked on entry */
      memcpy(req_path, json_path, strlen(json_path) + 1);
   req_yielded = 0;
   req_log = log_fn;
   out_log = log_fn;
   if ((mask & BUSPROF_OUT_JSON) && bus_trace_owns_file(json_path))
   {
      /* Opening it would truncate the bus trace. */
      req_yielded = 1;
      mask &= ~BUSPROF_OUT_JSON;
      if (log_fn)
         log_fn("[bus] Bus Profiler: the JSON path is the bus trace's "
                "file, so the JSON file is not written");
   }
   if (mask & BUSPROF_OUT_JSON)
   {
      out_file = fopen(json_path, "w");
      if (!out_file)
      {
         mask &= ~BUSPROF_OUT_JSON;
         if (log_fn)
            log_fn("[bus] could not open the bus profile file for writing");
      }
   }
   if (mask == 0)
   {
      out_log = NULL;
      return;
   }
   out_mask = mask;
   busProfileActive = 1;
}

void bus_profile_trace_released(void)
{
   char path[BUSPROF_PATH_MAX];

   if (!req_valid || !req_yielded || bus_trace_owns_file(req_path))
      return;
   memcpy(path, req_path, sizeof(path));
   bus_profile_configure(req_mask, path, req_log);
}
