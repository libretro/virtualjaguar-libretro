/*
 * bus_timeline.c -- bus ownership timeline.  See bus_timeline.h.
 */

#include "bus_timeline.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int busTimelineActive = 0;
int busTimelineOn = 0;

/* Keep in sync with enum BusTlMaster. */
static const char *const bustl_names[BUSTL_MASTER_COUNT] =
{
   "m68k", "gpu", "dsp", "blitter", "op", "refresh", "idle"
};

#define BUSTL_PATH_MAX  1024
#define BUSTL_MAX_MARKS 2304u   /* halfline starts a frame: 2048 + slack */

struct bustl_mark
{
   uint32_t rel;    /* clocks from frame start */
   uint16_t line;
};

static bus_timeline_clock_t clock_fn = NULL;
static bus_timeline_log_t log_cb = NULL;

/* The two requests: the option / environment one and the debugger's. */
static int      opt_on = 0;
static int      opt_done = 0;           /* its frame N is written: stay off */
static uint32_t opt_frame, opt_first, opt_last;
static char     opt_csv[BUSTL_PATH_MAX];
static char     opt_json[BUSTL_PATH_MAX];
static int      dbg_on = 0;
static uint32_t dbg_first, dbg_last;

/* What is in effect (the debugger's request wins while on). */
static int      eff_valid = 0;
static int      eff_dbg = 0;
static uint32_t eff_capture, eff_first, eff_last;

/* Recording state. */
static struct BusTlSpan *work = NULL;   /* BUSTL_MAX_SPANS                */
static uint32_t *work_raw = NULL;       /* where each span's clock put it,
                                           before queueing behind its
                                           master's previous span          */
static struct BusTlSpan *snap = NULL;   /* 2 * BUSTL_MAX_SPANS + 1        */
static uint32_t nwork;
static uint32_t ndropped;
static uint64_t dropped_busy[BUSTL_MASTER_COUNT];
static int32_t  last_idx[BUSTL_MASTER_COUNT];
static uint64_t cursor[BUSTL_MASTER_COUNT];
static uint64_t frame_start;
static int      need_start;             /* frame_start not latched yet */
static uint32_t frame_no;               /* frame in progress, 1-based    */
static struct bustl_mark marks[BUSTL_MAX_MARKS];
static uint32_t nmarks;
static uint16_t carry_line;             /* line in progress at frame start */
static uint32_t seg_start;              /* start of the halfline in progress */
static uint16_t seg_line;
static uint32_t win_lo, win_hi, win_clks;
static int      win_seen;

static struct BusTlFrame snapf;
static int have_snap = 0;

const char *bus_timeline_master_name(int master)
{
   if (master < 0 || master >= BUSTL_MASTER_COUNT)
      return NULL;
   return bustl_names[master];
}

void bus_timeline_set_clock(bus_timeline_clock_t fn)
{
   clock_fn = fn;
}

const struct BusTlFrame *bus_timeline_last(void)
{
   return have_snap ? &snapf : NULL;
}

static uint64_t bustl_now(int master)
{
   double t;
   if (!clock_fn)
      return 0;
   t = clock_fn(master);
   if (!(t > 0.0))
      return 0;
   return (uint64_t)(t + 0.5);
}

static int bustl_in_range(uint32_t line)
{
   return line >= eff_first && line <= eff_last;
}

/* Scanline at `rel` clocks into the frame: the last halfline start at or
 * before it. */
static uint16_t bustl_line_at(uint32_t rel)
{
   uint32_t lo, hi;
   if (nmarks == 0 || rel < marks[0].rel)
      return carry_line;
   if (rel >= marks[nmarks - 1].rel)
      return marks[nmarks - 1].line;
   lo = 0;
   hi = nmarks - 1;   /* marks[lo].rel <= rel < marks[hi].rel */
   while (hi - lo > 1)
   {
      uint32_t mid = lo + (hi - lo) / 2;
      if (marks[mid].rel <= rel)
         lo = mid;
      else
         hi = mid;
   }
   return marks[lo].line;
}

static void bustl_reset_frame(void)
{
   int i;
   nwork = 0;
   ndropped = 0;
   for (i = 0; i < BUSTL_MASTER_COUNT; i++)
   {
      dropped_busy[i] = 0;
      last_idx[i] = -1;
   }
   nmarks = 0;
   seg_start = 0;
   seg_line = carry_line;
   win_lo = win_hi = win_clks = 0;
   win_seen = 0;
}

/* Record `len` clocks of bus time for `master` from absolute clock `abs`
 * (its own clock said `raw`). */
static void bustl_add(int master, uint64_t abs, uint64_t raw, uint32_t len)
{
   uint32_t rel;
   uint16_t line;
   int32_t i;

   if (len == 0)
      return;
   rel = abs > frame_start ? (uint32_t)(abs - frame_start) : 0u;
   line = bustl_line_at(rel);
   if (!bustl_in_range(line))
      return;
   i = last_idx[master];
   if (i >= 0 && rel >= work[i].start
       && rel <= work[i].start + work[i].len + BUSTL_MERGE_GAP)
   {
      uint32_t end = rel + len;
      if (end > work[i].start + work[i].len)
         work[i].len = end - work[i].start;
      work[i].busy += len;
      return;
   }
   if (nwork >= BUSTL_MAX_SPANS)
   {
      ndropped++;
      dropped_busy[master] += len;
      last_idx[master] = -1;
      return;
   }
   work[nwork].start = rel;
   work[nwork].len = len;
   work[nwork].busy = len;
   work[nwork].line = line;
   work[nwork].master = (uint8_t)master;
   work[nwork].reserved = 0;
   work_raw[nwork] = raw > frame_start ? (uint32_t)(raw - frame_start) : 0u;
   last_idx[master] = (int32_t)nwork;
   nwork++;
}

/* A master's own spans never overlap: each starts where it is, or where
 * its previous one ended. */
static void bustl_place(int master, uint64_t at, uint32_t len)
{
   uint64_t raw = at;
   if (at < cursor[master])
      at = cursor[master];
   cursor[master] = at + len;
   bustl_add(master, at, raw, len);
}

void bus_timeline_access(int master, uint32_t x100)
{
   uint32_t len;
   if (master < 0 || master >= BUSTL_IDLE || x100 == 0)
      return;
   len = (x100 + 50u) / 100u;
   if (len == 0)
      len = 1;
   bustl_place(master, bustl_now(master), len);
}

void bus_timeline_blit(int launcher, uint32_t clks)
{
   if (clks == 0 || launcher < 0 || launcher >= BUSTL_IDLE)
      return;
   bustl_place(BUSTL_BLITTER, bustl_now(launcher), clks);
}

void bus_timeline_op(uint32_t clks)
{
   bustl_place(BUSTL_OP, bustl_now(BUSTL_OP), clks);
}

void bus_timeline_refresh(uint32_t elapsed, uint32_t carry_after,
                          uint32_t period, uint32_t n, uint32_t clks_each)
{
   uint64_t now, ws, at;
   uint32_t carry0, k;

   if (n == 0 || clks_each == 0 || period == 0)
      return;
   /* The arbiter has already folded `elapsed` into its carry: undo that to
    * find where in the window the first refresh fell. */
   carry0 = carry_after + n * period - elapsed;
   now = bustl_now(BUSTL_REFRESH);
   ws = now > elapsed ? now - elapsed : 0;
   at = ws + (uint64_t)(period - carry0);
   for (k = 0; k < n; k++)
   {
      bustl_place(BUSTL_REFRESH, at, clks_each);
      at += period;
   }
}

/* Close the halfline segment [seg_start, end) for the range window. */
static void bustl_close_segment(uint32_t end)
{
   if (end < seg_start || !bustl_in_range(seg_line))
      return;
   if (!win_seen)
   {
      win_lo = seg_start;
      win_seen = 1;
   }
   win_hi = end;
   win_clks += end - seg_start;
}

void bus_timeline_halfline(uint32_t vc)
{
   uint64_t now;
   uint32_t rel;
   uint16_t line = (uint16_t)(((vc & 0x7FFu) >> 1) & 0x3FFu);

   now = bustl_now(BUSTL_M68K);
   rel = now > frame_start ? (uint32_t)(now - frame_start) : 0u;
   bustl_close_segment(rel);
   seg_start = rel;
   seg_line = line;
   if (nmarks < BUSTL_MAX_MARKS)
   {
      marks[nmarks].rel = rel;
      marks[nmarks].line = line;
      nmarks++;
   }
}

static int bustl_cmp(const void *a, const void *b)
{
   const struct BusTlSpan *x = (const struct BusTlSpan *)a;
   const struct BusTlSpan *y = (const struct BusTlSpan *)b;
   if (x->start != y->start)
      return x->start < y->start ? -1 : 1;
   if (x->master != y->master)
      return x->master < y->master ? -1 : 1;
   if (x->len != y->len)
      return x->len < y->len ? -1 : 1;
   if (x->busy != y->busy)
      return x->busy < y->busy ? -1 : 1;
   if (x->line != y->line)
      return x->line < y->line ? -1 : 1;
   return 0;
}

static void bustl_emit_idle(uint32_t *n, uint32_t from, uint32_t to)
{
   struct BusTlSpan *s;
   if (to <= from)
      return;
   s = &snap[(*n)++];
   s->start = from;
   s->len = to - from;
   s->busy = to - from;
   s->line = bustl_line_at(from);
   s->master = BUSTL_IDLE;
   s->reserved = 0;
   snapf.busy[BUSTL_IDLE] += to - from;
}

/* Sort the frame's spans (work[0..nin)) into snap[], with idle spans in the
 * window's gaps. */
static void bustl_snapshot(uint32_t nin, uint32_t frame_clks)
{
   uint32_t i, n = 0, cover, wend;
   int m;

   qsort(work, nin, sizeof(work[0]), bustl_cmp);
   memset(&snapf, 0, sizeof(snapf));
   snapf.frame = frame_no;
   snapf.frame_clks = frame_clks;
   snapf.first_line = eff_first;
   snapf.last_line = eff_last;
   snapf.window_start = win_seen ? win_lo : 0;
   snapf.window_clks = win_seen ? win_clks : 0;
   snapf.dropped = ndropped;
   for (m = 0; m < BUSTL_IDLE; m++)
      snapf.busy[m] = dropped_busy[m];

   cover = snapf.window_start;
   wend = win_seen ? win_hi : 0;
   for (i = 0; i < nin; i++)
   {
      const struct BusTlSpan *s = &work[i];
      uint32_t end = s->start + s->len;
      if (win_seen && s->start > cover && cover < wend)
         bustl_emit_idle(&n, cover, s->start < wend ? s->start : wend);
      if (end > cover)
         cover = end;
      snap[n++] = *s;
      snapf.busy[s->master] += s->busy;
   }
   if (win_seen && cover < wend)
      bustl_emit_idle(&n, cover, wend);
   snapf.nspans = n;
   snapf.spans = snap;
   have_snap = 1;
}

static void bustl_log(const char *msg)
{
   if (log_cb)
      log_cb(msg);
}

static void bustl_write_files(void)
{
   char buf[BUSTL_PATH_MAX + 96];
   if (opt_csv[0])
   {
      if (bus_timeline_write_csv(&snapf, opt_csv))
         sprintf(buf, "[bus timeline] frame %lu written to %s",
                 (unsigned long)snapf.frame, opt_csv);
      else
         sprintf(buf, "[bus timeline] could not write %s", opt_csv);
      bustl_log(buf);
   }
   if (opt_json[0])
   {
      if (bus_timeline_write_json(&snapf, opt_json))
         sprintf(buf, "[bus timeline] frame %lu written to %s",
                 (unsigned long)snapf.frame, opt_json);
      else
         sprintf(buf, "[bus timeline] could not write %s", opt_json);
      bustl_log(buf);
   }
}

void bus_timeline_begin_frame(void)
{
   int m;
   uint64_t now;
   if (!need_start)
      return;
   /* The request may have come before the core's clock existed (the
    * option is read before JaguarInit on a load), or emulation may have
    * run since: start the first frame where it really starts. */
   need_start = 0;
   now = bustl_now(BUSTL_M68K);
   frame_start = now;
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
      cursor[m] = now;
}

void bus_timeline_end_frame(void)
{
   uint64_t now;
   uint32_t f, i, nin, ncarry, nm;
   int captured = 0;

   now = bustl_now(BUSTL_M68K);
   f = now > frame_start ? (uint32_t)(now - frame_start) : 0u;

   if (busTimelineActive)
   {
      /* Spans whose own clock is at or past the frame's end (a RISC
       * ahead of the 68000 in the last slice) belong to the next frame:
       * move them to the back.  A span only queued past the end behind
       * its master's earlier ones stays: that is this frame's bus time,
       * billed past its end (the arbiter can bill a master more than
       * the frame lasted).  Carrying it would push the row later and
       * later, frame after frame. */
      nin = 0;
      for (i = 0; i < nwork; i++)
      {
         if (work_raw[i] < f)
         {
            if (i != nin)
            {
               struct BusTlSpan t = work[nin];
               uint32_t r = work_raw[nin];
               work[nin] = work[i];
               work[i] = t;
               work_raw[nin] = work_raw[i];
               work_raw[i] = r;
            }
            nin++;
         }
      }
      ncarry = nwork - nin;
      bustl_close_segment(f);
      if (eff_capture == 0 || frame_no == eff_capture)
      {
         /* The carried spans sit behind nin; save them before the sort
          * (it only touches work[0..nin)). */
         bustl_snapshot(nin, f);
         captured = 1;
      }
      for (i = 0; i < ncarry; i++)
      {
         work[i] = work[nin + i];
         work_raw[i] = work_raw[nin + i] - f;
         work[i].start = work[i].start >= f ? work[i].start - f : 0u;
      }
   }
   else
      ncarry = 0;

   /* Halfline starts at or after the end move to the next frame too. */
   carry_line = nmarks ? marks[nmarks - 1].line : seg_line;
   nm = 0;
   for (i = 0; i < nmarks; i++)
      if (marks[i].rel >= f)
      {
         marks[nm].rel = marks[i].rel - f;
         marks[nm].line = marks[i].line;
         nm++;
      }
   {
      uint32_t keep_seg = seg_start >= f ? seg_start - f : 0u;
      uint16_t keep_line = seg_line;
      bustl_reset_frame();
      seg_start = keep_seg;
      seg_line = keep_line;
   }
   nmarks = nm;
   nwork = ncarry;
   frame_start = now;
   frame_no++;
   /* Each row starts the next frame at the clock, or after its carried
    * span: queueing never crosses a frame boundary. */
   {
      int m;
      for (m = 0; m < BUSTL_MASTER_COUNT; m++)
         cursor[m] = now;
      for (i = 0; i < ncarry; i++)
      {
         uint64_t end = now + work[i].start + work[i].len;
         if (end > cursor[work[i].master])
            cursor[work[i].master] = end;
      }
   }

   if (captured && !eff_dbg && eff_capture != 0)
   {
      /* Frame N is in: write it and stop.  The same request again does
       * not record it again. */
      bustl_write_files();
      opt_done = 1;
      busTimelineActive = 0;
      busTimelineOn = 0;
      return;
   }
   busTimelineActive = busTimelineOn
                       && (eff_capture == 0 || frame_no == eff_capture);
}

static void bustl_free(void)
{
   free(work);
   free(work_raw);
   free(snap);
   work = NULL;
   work_raw = NULL;
   snap = NULL;
   have_snap = 0;
}

static void bustl_stop(void)
{
   busTimelineActive = 0;
   busTimelineOn = 0;
   eff_valid = 0;
   bustl_free();
}

/* Recompute what is in effect from the two requests. */
static int bustl_apply(void)
{
   int on, use_dbg = 0, m;
   uint32_t cap = 0, first = 0, last = BUSTL_MAX_LINE;
   uint64_t now;

   if (dbg_on)
   {
      on = 1;
      use_dbg = 1;
      first = dbg_first;
      last = dbg_last;
   }
   else if (opt_on && !opt_done)
   {
      on = 1;
      cap = opt_frame;
      first = opt_first;
      last = opt_last;
   }
   else
      on = 0;

   if (!on)
   {
      bustl_stop();
      return 1;
   }
   if (eff_valid && eff_dbg == use_dbg && eff_capture == cap
       && eff_first == first && eff_last == last)
      return 1;

   if (!work)
      work = (struct BusTlSpan *)malloc(BUSTL_MAX_SPANS * sizeof(*work));
   if (!snap)
      snap = (struct BusTlSpan *)malloc((2u * BUSTL_MAX_SPANS + 1u) * sizeof(*snap));
   if (!work_raw)
      work_raw = (uint32_t *)malloc(BUSTL_MAX_SPANS * sizeof(*work_raw));
   if (!work || !work_raw || !snap)
   {
      bustl_stop();
      bustl_log("[bus timeline] out of memory: recording is off");
      return 0;
   }
   eff_valid = 1;
   eff_dbg = use_dbg;
   eff_capture = cap;
   eff_first = first;
   eff_last = last;
   have_snap = 0;
   now = bustl_now(BUSTL_M68K);
   frame_start = now;
   need_start = 1;   /* bus_timeline_begin_frame() latches the real start */
   frame_no = 1;
   carry_line = 0;
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
      cursor[m] = now;
   bustl_reset_frame();
   busTimelineOn = 1;
   busTimelineActive = (cap == 0 || cap == 1);
   return 1;
}

static void bustl_range(uint32_t *first, uint32_t *last)
{
   if (*first > BUSTL_MAX_LINE)
      *first = BUSTL_MAX_LINE;
   if (*last > BUSTL_MAX_LINE)
      *last = BUSTL_MAX_LINE;
   if (*last < *first)
      *last = *first;
}

static void bustl_copy_path(char *dst, const char *src)
{
   if (src && strlen(src) < BUSTL_PATH_MAX)
      strcpy(dst, src);
   else
      dst[0] = '\0';
}

void bus_timeline_configure(const struct BusTlRequest *req,
                            bus_timeline_log_t log_fn)
{
   char csv[BUSTL_PATH_MAX], json[BUSTL_PATH_MAX];
   uint32_t first, last;

   log_cb = log_fn;
   if (!req || !req->on)
   {
      if (opt_on)
      {
         opt_on = 0;
         bustl_apply();
      }
      return;
   }
   first = req->first_line;
   last = req->last_line;
   bustl_range(&first, &last);
   bustl_copy_path(csv, req->csv_path);
   bustl_copy_path(json, req->json_path);
   if (opt_on && opt_frame == req->capture_frame && opt_first == first
       && opt_last == last && strcmp(csv, opt_csv) == 0
       && strcmp(json, opt_json) == 0)
      return;
   opt_on = 1;
   opt_done = 0;
   opt_frame = req->capture_frame;
   opt_first = first;
   opt_last = last;
   strcpy(opt_csv, csv);
   strcpy(opt_json, json);
   /* A new request is a new recording, even with the same range. */
   if (!dbg_on)
      eff_valid = 0;
   bustl_apply();
}

int bus_timeline_debug(int on, uint32_t first_line, uint32_t last_line)
{
   if (!on)
   {
      if (!dbg_on)
         return 1;
      dbg_on = 0;
      /* Back to the option's request, from the start. */
      eff_valid = 0;
      return bustl_apply();
   }
   bustl_range(&first_line, &last_line);
   dbg_on = 1;
   dbg_first = first_line;
   dbg_last = last_line;
   return bustl_apply();
}

void bus_timeline_shutdown(void)
{
   opt_on = 0;
   opt_done = 0;
   dbg_on = 0;
   opt_csv[0] = '\0';
   opt_json[0] = '\0';
   bustl_stop();
}

/* A percentage with two decimals, from integers: "%.2f" prints a comma
 * under a comma-decimal LC_NUMERIC. */
static void bustl_write_pct(FILE *fp, uint64_t part, uint64_t whole)
{
   uint64_t v;
   if (whole == 0)
   {
      fprintf(fp, "0.00");
      return;
   }
   v = (part * 10000u + whole / 2u) / whole;
   fprintf(fp, "%lu.%02lu", (unsigned long)(v / 100u),
           (unsigned long)(v % 100u));
}

int bus_timeline_write_csv(const struct BusTlFrame *f, const char *path)
{
   FILE *fp;
   uint32_t i;
   int failed;

   if (!f || !path || !path[0])
      return 0;
   fp = fopen(path, "w");
   if (!fp)
      return 0;
   fprintf(fp, "frame,master,start,len,busy,line\n");
   for (i = 0; i < f->nspans; i++)
   {
      const struct BusTlSpan *s = &f->spans[i];
      fprintf(fp, "%lu,%s,%lu,%lu,%lu,%u\n", (unsigned long)f->frame,
              bustl_names[s->master < BUSTL_MASTER_COUNT ? s->master : BUSTL_IDLE],
              (unsigned long)s->start, (unsigned long)s->len,
              (unsigned long)s->busy, (unsigned)s->line);
   }
   failed = ferror(fp);
   if (fclose(fp) != 0)
      failed = 1;
   return !failed;
}

int bus_timeline_write_json(const struct BusTlFrame *f, const char *path)
{
   FILE *fp;
   uint32_t i;
   int m, failed;

   if (!f || !path || !path[0])
      return 0;
   fp = fopen(path, "w");
   if (!fp)
      return 0;
   fprintf(fp, "{\"frame\":%lu,\"frame_clks\":%lu,\"first_line\":%lu,"
               "\"last_line\":%lu,\"window_start\":%lu,\"window_clks\":%lu,\n",
           (unsigned long)f->frame, (unsigned long)f->frame_clks,
           (unsigned long)f->first_line, (unsigned long)f->last_line,
           (unsigned long)f->window_start, (unsigned long)f->window_clks);
   fprintf(fp, "\"busy_clks\":{");
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
      fprintf(fp, "%s\"%s\":%lu", m ? "," : "", bustl_names[m],
              (unsigned long)f->busy[m]);
   fprintf(fp, "},\n\"share_pct\":{");
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
   {
      fprintf(fp, "%s\"%s\":", m ? "," : "", bustl_names[m]);
      bustl_write_pct(fp, f->busy[m], f->window_clks);
   }
   fprintf(fp, "},\n\"spans_kept\":%lu,\"spans_dropped\":%lu,\n"
               "\"span_fields\":[\"master\",\"start\",\"len\",\"busy\",\"line\"],\n"
               "\"spans\":[",
           (unsigned long)f->nspans, (unsigned long)f->dropped);
   for (i = 0; i < f->nspans; i++)
   {
      const struct BusTlSpan *s = &f->spans[i];
      fprintf(fp, "%s[\"%s\",%lu,%lu,%lu,%u]", i ? ",\n" : "\n",
              bustl_names[s->master < BUSTL_MASTER_COUNT ? s->master : BUSTL_IDLE],
              (unsigned long)s->start, (unsigned long)s->len,
              (unsigned long)s->busy, (unsigned)s->line);
   }
   fprintf(fp, "\n]}\n");
   failed = ferror(fp);
   if (fclose(fp) != 0)
      failed = 1;
   return !failed;
}
