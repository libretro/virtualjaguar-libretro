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
#define BUSTL_PEND_MAX  64u     /* charges waiting for the 68000's clock */
/* Snapshot: the kept spans, an idle span before, between and after them,
 * and one more each time a gap crosses a scanline start. */
#define BUSTL_SNAP_MAX  (2u * BUSTL_MAX_SPANS + 1u + BUSTL_MAX_MARKS)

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
static struct BusTlSpan *snap = NULL;   /* BUSTL_SNAP_MAX                 */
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

/* Charges the 68000's clock has not reached yet (a RISC ahead of it in the
 * slice, or a charge queued behind its master's previous one past the
 * 68000): which frame they belong to and which scanline they land on are
 * not known until it gets there, so they wait here, in arrival order, and
 * are merged, kept or dropped only then.  A ring; see bustl_add(). */
struct bustl_pend
{
   uint32_t at;     /* clocks from frame start: where it is placed        */
   uint32_t raw;    /* where its master's own clock put it (<= at)        */
   uint32_t len;
   uint8_t  master;
};
static struct bustl_pend pend[BUSTL_PEND_MAX];
static uint32_t pend_head, npend;
static uint32_t pend_min;               /* <= every waiting charge's `at` */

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

static uint32_t bustl_rel(uint64_t t)
{
   return t > frame_start ? (uint32_t)(t - frame_start) : 0u;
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

/* Record `len` clocks of `master` at `rel` clocks into the frame, now that
 * its frame and its scanline are known: dropped outside the range, merged
 * into the master's previous span when back to back, else a span of its
 * own -- or, past the cap, counted as dropped. */
static void bustl_keep(int master, uint32_t rel, uint32_t len)
{
   uint16_t line = bustl_line_at(rel);
   int32_t i;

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
   last_idx[master] = (int32_t)nwork;
   nwork++;
}

/* Keep every waiting charge the 68000's clock (`m68k`, clocks into the
 * frame) has passed: every halfline start up to it is known, and the
 * frame cannot end before it.  In arrival order, so a master's charges
 * merge in order: they are placed in order, so one waits only while all
 * its later ones do. */
static void bustl_flush(uint32_t m68k)
{
   uint32_t i, kept = 0, lo = 0xFFFFFFFFu;

   if (npend == 0 || m68k <= pend_min)
      return;
   for (i = 0; i < npend; i++)
   {
      struct bustl_pend p = pend[(pend_head + i) % BUSTL_PEND_MAX];
      if (p.at < m68k)
         bustl_keep(p.master, p.at, p.len);
      else
      {
         pend[(pend_head + kept) % BUSTL_PEND_MAX] = p;
         kept++;
         if (p.at < lo)
            lo = p.at;
      }
   }
   npend = kept;
   pend_min = lo;
}

/* Record `len` clocks of bus time for `master` from absolute clock `abs`
 * (its own clock said `raw`).  A charge behind the 68000's clock is kept
 * at once; one at or ahead of it waits until the 68000 passes it, or the
 * frame ends (bus_timeline_end_frame decides then by `raw`). */
static void bustl_add(int master, uint64_t abs, uint64_t raw, uint32_t len)
{
   uint32_t rel, m68k;
   struct bustl_pend *p;

   if (len == 0)
      return;
   rel = bustl_rel(abs);
   m68k = bustl_rel(bustl_now(BUSTL_M68K));
   bustl_flush(m68k);
   if (rel < m68k)
   {
      bustl_keep(master, rel, len);
      return;
   }
   if (npend == BUSTL_PEND_MAX)
   {
      /* Full (a master billed far past the 68000's clock): keep the
       * oldest now, on the scanline known so far, in this frame. */
      p = &pend[pend_head];
      bustl_keep(p->master, p->at, p->len);
      pend_head = (pend_head + 1) % BUSTL_PEND_MAX;
      npend--;
   }
   if (npend == 0)
      pend_min = 0xFFFFFFFFu;
   p = &pend[(pend_head + npend) % BUSTL_PEND_MAX];
   p->at = rel;
   p->raw = bustl_rel(raw);
   p->len = len;
   p->master = (uint8_t)master;
   npend++;
   if (rel < pend_min)
      pend_min = rel;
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

static void bustl_idle_piece(uint32_t *n, uint32_t from, uint32_t to,
                             uint16_t line)
{
   struct BusTlSpan *s;
   if (to <= from || !bustl_in_range(line))
      return;
   s = &snap[(*n)++];
   s->start = from;
   s->len = to - from;
   s->busy = to - from;
   s->line = line;
   s->master = BUSTL_IDLE;
   s->reserved = 0;
   snapf.busy[BUSTL_IDLE] += to - from;
}

/* Idle over [from, to), one span a scanline: a gap that crosses a line's
 * start is cut there, so every line of the range has a span starting on
 * it.  `mk` walks the halfline starts; gaps come in clock order. */
static void bustl_emit_idle(uint32_t *n, uint32_t *mk, uint32_t from,
                            uint32_t to)
{
   uint32_t at = from;
   uint16_t line;

   if (to <= from)
      return;
   while (*mk < nmarks && marks[*mk].rel <= from)
      (*mk)++;
   line = bustl_line_at(from);
   while (*mk < nmarks && marks[*mk].rel < to)
   {
      const struct bustl_mark *mm = &marks[(*mk)++];
      if (mm->line == line)
         continue;
      bustl_idle_piece(n, at, mm->rel, line);
      at = mm->rel;
      line = mm->line;
   }
   bustl_idle_piece(n, at, to, line);
}

/* Sort the frame's spans (work[0..nin)) into snap[], with idle spans in the
 * window's gaps. */
static void bustl_snapshot(uint32_t nin, uint32_t frame_clks)
{
   uint32_t i, n = 0, mk = 0, cover, wend;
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
         bustl_emit_idle(&n, &mk, cover, s->start < wend ? s->start : wend);
      if (end > cover)
         cover = end;
      snap[n++] = *s;
      snapf.busy[s->master] += s->busy;
   }
   if (win_seen && cover < wend)
      bustl_emit_idle(&n, &mk, cover, wend);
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
   npend = 0;   /* placed against the old start: not this recording's */
}

void bus_timeline_end_frame(void)
{
   uint64_t now;
   uint32_t f, i, kept, nm;
   int captured = 0;

   now = bustl_now(BUSTL_M68K);
   f = now > frame_start ? (uint32_t)(now - frame_start) : 0u;

   kept = 0;
   if (busTimelineActive)
   {
      /* The waiting charges: one whose own clock is at or past the end (a
       * RISC ahead of the 68000 in the last slice) is the next frame's
       * and keeps waiting; the rest are this frame's, now that all its
       * halfline starts are known.  One only queued past the end behind
       * its master's earlier spans stays here: that is this frame's bus
       * time, billed past its end (the arbiter can bill a master more
       * than the frame lasted).  Carrying it would push the row later and
       * later, frame after frame. */
      for (i = 0; i < npend; i++)
      {
         struct bustl_pend p = pend[(pend_head + i) % BUSTL_PEND_MAX];
         if (p.raw < f)
            bustl_keep(p.master, p.at, p.len);
         else
            pend[(pend_head + kept++) % BUSTL_PEND_MAX] = p;
      }
      bustl_close_segment(f);
      if (eff_capture == 0 || frame_no == eff_capture)
      {
         bustl_snapshot(nwork, f);
         captured = 1;
      }
   }
   npend = kept;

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
   frame_start = now;
   frame_no++;
   /* Each row starts the next frame at the clock, or after its carried
    * charge: queueing never crosses a frame boundary. */
   {
      int m;
      for (m = 0; m < BUSTL_MASTER_COUNT; m++)
         cursor[m] = now;
      pend_min = 0xFFFFFFFFu;
      for (i = 0; i < npend; i++)
      {
         struct bustl_pend *p = &pend[(pend_head + i) % BUSTL_PEND_MAX];
         uint64_t end;
         p->at -= f;    /* at >= raw >= f */
         p->raw -= f;
         if (p->at < pend_min)
            pend_min = p->at;
         end = now + p->at + p->len;
         if (end > cursor[p->master])
            cursor[p->master] = end;
      }
   }

   if (captured && !eff_dbg && eff_capture != 0)
   {
      /* Frame N is in: write it and stop.  The same request again does
       * not record it again. */
      bustl_write_files();
      opt_done = 1;
      npend = 0;
      busTimelineActive = 0;
      busTimelineOn = 0;
      return;
   }
   busTimelineActive = busTimelineOn
                       && (eff_capture == 0 || frame_no == eff_capture);
   if (!busTimelineActive)
      npend = 0;
}

static void bustl_free(void)
{
   free(work);
   free(snap);
   work = NULL;
   snap = NULL;
   have_snap = 0;
   npend = 0;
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
      snap = (struct BusTlSpan *)malloc(BUSTL_SNAP_MAX * sizeof(*snap));
   if (!work || !snap)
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
   npend = 0;
   pend_head = 0;
   pend_min = 0xFFFFFFFFu;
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
      snprintf(dst, BUSTL_PATH_MAX, "%s", src);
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
   snprintf(opt_csv, sizeof(opt_csv), "%s", csv);
   snprintf(opt_json, sizeof(opt_json), "%s", json);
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
