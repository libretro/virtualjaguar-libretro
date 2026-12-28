/*
 * bus_timeline.c -- bus ownership timeline.  See bus_timeline.h.
 */

#include "bus_timeline.h"

#include <compat/msvc.h>  /* snprintf shim for MSVC < 2015 (buildbot msvc05/10) */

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
static int      opt_restart_on_load;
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
static uint32_t nmerged;                /* joins that cost spans their place */
static int32_t  last_idx[BUSTL_MASTER_COUNT];
static uint64_t cursor[BUSTL_MASTER_COUNT];
static uint32_t frac_x100[BUSTL_MASTER_COUNT];   /* hundredths not yet billed */
static uint64_t frame_start;
static int      need_start;             /* waiting for the next frame start */
static uint32_t frame_no;               /* frame in progress, 1-based    */
static struct bustl_mark marks[BUSTL_MAX_MARKS];
static uint32_t nmarks;
static uint16_t carry_line;             /* line in progress at frame start */
static uint32_t seg_start;              /* start of the halfline in progress */
static uint16_t seg_line;
static uint32_t win_lo, win_hi, win_clks;
static int      win_seen;

/* Charges the 68000's clock has not passed the end of yet (a RISC ahead of
 * it in the slice, a charge queued behind its master's previous one, or one
 * still running): which frame they belong to and which scanlines they cover
 * are not known until it gets there, so they wait here, in arrival order,
 * and are cut, merged or kept only then.  A charge that starts where its
 * master's last waiting one ends joins it (nothing is lost: every clock of
 * it is billed).  Each other one has an entry of its own, so it keeps its
 * own place; only past BUSTL_PEND_MAX entries are two of a master's
 * neighbouring ones joined; see bustl_pend_join(). */
struct bustl_pend
{
   uint32_t at;      /* clocks from frame start: where it is placed        */
   uint32_t len;     /* clocks from its first to its last clock            */
   uint32_t busy;    /* clocks billed inside it (< len only once joined)   */
   uint32_t raw_lo;  /* its master's own clock at its first charge (<= at) */
   uint32_t raw_hi;  /* and at its last                                    */
   /* Once joined, its charges are kept as up to two groups by own clock,
    * so a frame end between them splits it exactly: busy_a clocks charged
    * at [raw_lo, a_hi], the rest at [b_lo, raw_hi], a_hi < b_lo.  busy_a
    * is 0 for one group. */
   uint32_t busy_a;
   uint32_t a_hi;
   uint32_t b_lo;
   uint16_t approx;  /* joins that lost a charge's place or frame          */
   uint8_t  master;
};

/* A group of a waiting entry's charges: own clocks [lo, hi], `busy`
 * clocks billed. */
struct bustl_grp
{
   uint32_t lo, hi, busy;
};
static struct bustl_pend *pend = NULL;  /* BUSTL_PEND_MAX                 */
static uint32_t npend;
static uint32_t pend_due;               /* <= every waiting charge's end */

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

/* Index of the first halfline start after `rel` (nmarks if none). */
static uint32_t bustl_mark_after(uint32_t rel)
{
   uint32_t lo = 0, hi = nmarks;
   while (lo < hi)
   {
      uint32_t mid = lo + (hi - lo) / 2;
      if (marks[mid].rel <= rel)
         lo = mid + 1;
      else
         hi = mid;
   }
   return lo;
}

/* Scanline at `rel` clocks into the frame: the last halfline start at or
 * before it. */
static uint16_t bustl_line_at(uint32_t rel)
{
   uint32_t k = bustl_mark_after(rel);
   return k ? marks[k - 1].line : carry_line;
}

static uint32_t bustl_rel(uint64_t t)
{
   return t > frame_start ? (uint32_t)(t - frame_start) : 0u;
}

static void bustl_reset_frame(void)
{
   int i;
   nwork = 0;
   nmerged = 0;
   for (i = 0; i < BUSTL_MASTER_COUNT; i++)
      last_idx[i] = -1;
   nmarks = 0;
   seg_start = 0;
   seg_line = carry_line;
   win_lo = win_hi = win_clks = 0;
   win_seen = 0;
}

/* No scanline starts in (from, to]: every clock from `from` to `to` is on
 * the line in progress at `from`.  (Comparing the two lines is not enough:
 * the line carried in at the frame start comes round again at its end.) */
static int bustl_one_line(uint32_t from, uint32_t to)
{
   uint32_t k   = bustl_mark_after(from);
   uint32_t end = bustl_mark_after(to);
   uint16_t line = bustl_line_at(from);

   for (; k < end; k++)
      if (marks[k].line != line)
         return 0;
   return 1;
}

/* One pass over work[]: join each span into its row's previous one when
 * the gap between them is at most `gap` (and, `strict`, both are on one
 * scanline with no line start between them, so the joined span's `line`
 * is every clock's), a span at most once a pass, until `need` are joined.  Counts only
 * unless `apply`.  Returns how many it joins. */
static uint32_t bustl_join_pass(uint32_t gap, uint32_t need, int strict,
                                int apply)
{
   int32_t  last[BUSTL_MASTER_COUNT];
   uint32_t last_end[BUSTL_MASTER_COUNT];
   uint16_t last_line[BUSTL_MASTER_COUNT];
   int      joinable[BUSTL_MASTER_COUNT];
   uint32_t i, n = 0, joined = 0;
   int m;

   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
   {
      last[m] = -1;
      last_end[m] = 0;
      last_line[m] = 0;
      joinable[m] = 0;
   }
   for (i = 0; i < nwork; i++)
   {
      struct BusTlSpan s = work[i];
      uint32_t d;
      m = s.master;
      d = s.start > last_end[m] ? s.start - last_end[m] : 0u;
      if (joined < need && joinable[m] && d <= gap
          && (!strict || (s.line == last_line[m]
                          && bustl_one_line(last_end[m] - 1u, s.start))))
      {
         if (apply)
         {
            struct BusTlSpan *p = &work[last[m]];
            p->len = s.start + s.len - p->start;
            p->busy += s.busy;
         }
         last_end[m] = s.start + s.len;
         joinable[m] = 0;
         joined++;
         if (!apply && joined >= need)
            break;
         continue;
      }
      if (apply)
         work[n] = s;
      last[m] = (int32_t)n;
      last_end[m] = s.start + s.len;
      last_line[m] = s.line;
      joinable[m] = 1;
      n++;
   }
   if (apply)
   {
      nwork = n;
      for (m = 0; m < BUSTL_MASTER_COUNT; m++)
         last_idx[m] = last[m];
   }
   return joined;
}

/* work[] is full: make room by joining a quarter of the spans into their
 * row's previous span, across the smallest gaps.  A joined span keeps every
 * clock it was billed (`busy`); its gaps read as its own, not as idle.  So
 * every charge still shows, the idle row never covers billed time, and
 * memory stays at BUSTL_MAX_SPANS. */
static void bustl_compact(void)
{
   uint32_t need = BUSTL_MAX_SPANS / 4u, lo = 0, hi = 0xFFFFFFFFu, can;
   int strict = 1;

   can = bustl_join_pass(hi, need, 1, 0);
   if (can == 0)
   {
      /* Nothing joins within a scanline.  Cannot happen: a row's spans on
       * one line are neighbours, and BUSTL_MAX_SPANS spans in six rows over
       * at most BUSTL_MAX_LINE + 2 stretches of a line always put two in
       * one.  Join across anyway, so a slot frees. */
      strict = 0;
      can = bustl_join_pass(hi, need, 0, 0);
   }
   if (can == 0)
      return;
   /* The smallest gap limit that joins as many. */
   while (lo < hi)
   {
      uint32_t mid = lo + (hi - lo) / 2;
      if (bustl_join_pass(mid, can, strict, 0) >= can)
         hi = mid;
      else
         lo = mid + 1;
   }
   nmerged += bustl_join_pass(hi, can, strict, 1);
}

/* Merge `len` billed clocks of `master` at `rel` on `line` into the
 * master's previous span, when that is on the same scanline and back to
 * back with them.  A span never runs on from one scanline into the next:
 * each line's first clock starts a span (bustl_settle cuts a charge there,
 * and the window's ruler reads the line starts from the spans). */
static int bustl_merge_last(int master, uint32_t rel, uint32_t len,
                            uint16_t line)
{
   int32_t i = last_idx[master];
   uint32_t end = rel + len;

   if (i < 0 || work[i].line != line || rel < work[i].start
       || rel > work[i].start + work[i].len + BUSTL_MERGE_GAP)
      return 0;
   if (end > work[i].start + work[i].len)
      work[i].len = end - work[i].start;
   work[i].busy += len;
   return 1;
}

/* Add `len` billed clocks of `master` at `rel`, on `line` (of the range):
 * merged into the master's previous span when back to back on the same
 * line, else a span of its own. */
static void bustl_keep(int master, uint32_t rel, uint32_t len, uint16_t line)
{
   if (bustl_merge_last(master, rel, len, line))
      return;
   if (nwork >= BUSTL_MAX_SPANS)
   {
      bustl_compact();
      if (nwork >= BUSTL_MAX_SPANS)
         return;   /* unreachable: compaction always frees a slot */
      /* The row's last span may have grown to reach this one. */
      if (bustl_merge_last(master, rel, len, line))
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

/* Record `busy` clocks of `master` over [rel, rel + len), now that its
 * frame and every halfline start it covers are known: it is cut at each
 * scanline start, and only its clocks on the range's lines are kept.  A
 * joined entry (busy < len, see bustl_pend_join) is taken as billed from
 * its start, its gaps at its end. */
static void bustl_settle(int master, uint32_t rel, uint32_t len,
                         uint32_t busy)
{
   uint32_t end = rel + len, at = rel, mk = bustl_mark_after(rel);
   uint16_t line = mk ? marks[mk - 1].line : carry_line;

   while (at < end && busy > 0)
   {
      uint32_t to = end;
      uint16_t next = line;
      for (; mk < nmarks && marks[mk].rel < end; mk++)
         if (marks[mk].line != line)
         {
            to = marks[mk].rel;
            next = marks[mk].line;
            mk++;
            break;
         }
      if (to > at)
      {
         uint32_t piece = to - at;
         uint32_t take = busy < piece ? busy : piece;
         if (bustl_in_range(line))
            bustl_keep(master, at, take, line);
         busy -= take;
      }
      at = to;
      line = next;
   }
}

/* Settle every waiting charge the 68000's clock (`m68k`, clocks into the
 * frame) has passed the end of: every halfline start up to it is known,
 * and the frame cannot end before it.  In arrival order, so a master's
 * charges merge in order (they are placed in order, so one waits only
 * while all its later ones do). */
static void bustl_flush(uint32_t m68k)
{
   uint32_t i, kept = 0, due = 0xFFFFFFFFu;

   if (npend == 0 || m68k < pend_due)
      return;
   for (i = 0; i < npend; i++)
   {
      struct bustl_pend p = pend[i];
      if (p.at + p.len <= m68k)
      {
         bustl_settle(p.master, p.at, p.len, p.busy);
         nmerged += p.approx;
      }
      else
      {
         pend[kept++] = p;
         if (p.at + p.len < due)
            due = p.at + p.len;
      }
   }
   npend = kept;
   pend_due = due;
}

/* An entry's groups into g[0..1]; returns how many. */
static uint32_t bustl_grp_get(const struct bustl_pend *p, struct bustl_grp *g)
{
   if (p->busy_a == 0)
   {
      g[0].lo = p->raw_lo;
      g[0].hi = p->raw_hi;
      g[0].busy = p->busy;
      return 1;
   }
   g[0].lo = p->raw_lo;
   g[0].hi = p->a_hi;
   g[0].busy = p->busy_a;
   g[1].lo = p->b_lo;
   g[1].hi = p->raw_hi;
   g[1].busy = p->busy - p->busy_a;
   return 2;
}

/* Set an entry's charges from n (1..4) groups: groups that share an own
 * clock are one, and past two the two closest are joined, so the one gap
 * kept is the widest (a frame end in it splits the entry exactly). */
static void bustl_grp_put(struct bustl_pend *p, struct bustl_grp *g,
                          uint32_t n)
{
   uint32_t i, j, k, best;
   struct bustl_grp t;

   for (i = 1; i < n; i++)
      for (j = i; j > 0 && g[j].lo < g[j - 1].lo; j--)
      {
         t = g[j];
         g[j] = g[j - 1];
         g[j - 1] = t;
      }
   for (i = 1, k = 0; i < n; i++)
   {
      if (g[i].lo <= g[k].hi)
      {
         if (g[i].hi > g[k].hi)
            g[k].hi = g[i].hi;
         g[k].busy += g[i].busy;
      }
      else
         g[++k] = g[i];
   }
   n = k + 1;
   while (n > 2)
   {
      best = 0;
      for (i = 1; i + 1 < n; i++)
         if (g[i + 1].lo - g[i].hi < g[best + 1].lo - g[best].hi)
            best = i;
      g[best].hi = g[best + 1].hi;
      g[best].busy += g[best + 1].busy;
      for (i = best + 1; i + 1 < n; i++)
         g[i] = g[i + 1];
      n--;
   }
   p->raw_lo = g[0].lo;
   p->raw_hi = g[n - 1].hi;
   p->busy = g[0].busy + (n > 1 ? g[1].busy : 0u);
   p->busy_a = n > 1 ? g[0].busy : 0u;
   p->a_hi = g[0].hi;
   p->b_lo = g[n - 1].lo;
}

/* Join y's charges into x's groups. */
static void bustl_grp_join(struct bustl_pend *x, const struct bustl_pend *y)
{
   struct bustl_grp g[4];
   uint32_t n = bustl_grp_get(x, g);
   n += bustl_grp_get(y, g + n);
   bustl_grp_put(x, g, n);
}

/* Two waiting charges of one master, x then y, go to the same frame
 * whatever the frame's end turns out to be: both behind the 68000's clock,
 * or charged at the same own clock. */
static int bustl_pend_same(const struct bustl_pend *x,
                           const struct bustl_pend *y, uint32_t m68k)
{
   return (x->raw_hi < m68k && y->raw_hi < m68k)
          || (x->raw_lo == y->raw_hi && x->raw_hi == y->raw_lo);
}

/* Joining x then y loses nothing: y starts where x ends and both are
 * billed in full, so the joined entry is billed in full too. */
static int bustl_pend_exact(const struct bustl_pend *x,
                            const struct bustl_pend *y)
{
   return x->busy == x->len && y->busy == y->len && x->approx == 0
          && y->approx == 0 && y->at == x->at + x->len;
}

/* The queue is full (more than BUSTL_PEND_MAX charges past the 68000's
 * clock): join two neighbouring charges of one master into one entry,
 * settling nothing.  Preferred: two that go to the same frame whatever its
 * end turns out to be, then two back to back (nothing lost), then the
 * closest.  Any other join keeps the clocks but not where each was billed
 * (a joined entry is settled as billed from its start), so it is counted
 * in the frame's `merged`.  Which frame each clock goes to is kept by own
 * clock (see bustl_grp_put): exact for a frame end between its groups.  Six rows in BUSTL_PEND_MAX entries always leave
 * a pair. */
static void bustl_pend_join(uint32_t m68k)
{
   int32_t  prev[BUSTL_MASTER_COUNT];
   uint32_t i, best_i = 0, best_j = 0, best_gap = 0;
   int      best_rank = 4, m;
   struct bustl_pend *a, *b;

   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
      prev[m] = -1;
   for (i = 0; i < npend; i++)
   {
      m = pend[i].master;
      if (prev[m] >= 0)
      {
         const struct bustl_pend *x = &pend[prev[m]], *y = &pend[i];
         uint32_t xend = x->at + x->len;
         uint32_t gap = y->at > xend ? y->at - xend : 0u;
         int rank = (bustl_pend_same(x, y, m68k) ? 0 : 2)
                    + (bustl_pend_exact(x, y) ? 0 : 1);
         if (rank < best_rank || (rank == best_rank && gap < best_gap))
         {
            best_rank = rank;
            best_gap = gap;
            best_i = (uint32_t)prev[m];
            best_j = i;
         }
      }
      prev[m] = (int32_t)i;
   }
   if (best_rank > 3)
      return;   /* unreachable: see above */
   a = &pend[best_i];
   b = &pend[best_j];
   a->approx = (uint16_t)(a->approx + b->approx + (best_rank ? 1 : 0));
   a->len = b->at + b->len - a->at;
   bustl_grp_join(a, b);
   for (i = best_j + 1; i < npend; i++)
      pend[i - 1] = pend[i];
   npend--;
   pend_due = 0xFFFFFFFFu;
   for (i = 0; i < npend; i++)
      if (pend[i].at + pend[i].len < pend_due)
         pend_due = pend[i].at + pend[i].len;
}

/* Record `len` clocks of bus time for `master` from absolute clock `abs`
 * (its own clock said `raw`).  A charge the 68000's clock has passed the
 * end of is settled at once; any other waits until it does, or the frame
 * ends (bus_timeline_end_frame decides then by `raw`). */
static void bustl_add(int master, uint64_t abs, uint64_t raw, uint32_t len)
{
   uint32_t rel, m68k;
   struct bustl_pend *p;

   if (len == 0)
      return;
   rel = bustl_rel(abs);
   m68k = bustl_rel(bustl_now(BUSTL_M68K));
   bustl_flush(m68k);
   if (rel + len <= m68k)
   {
      bustl_settle(master, rel, len, len);
      return;
   }
   /* Back to back with the master's last waiting charge: join it. */
   if (npend)
   {
      uint32_t i = npend;
      while (i-- > 0)
         if (pend[i].master == master)
         {
            struct bustl_pend one;
            one.at = rel;
            one.len = len;
            one.busy = len;
            one.raw_lo = one.raw_hi = bustl_rel(raw);
            one.busy_a = 0;
            one.approx = 0;
            one.master = (uint8_t)master;
            if (bustl_pend_exact(&pend[i], &one)
                && bustl_pend_same(&pend[i], &one, m68k))
            {
               pend[i].len += len;
               bustl_grp_join(&pend[i], &one);
               return;   /* its end only grew: pend_due still holds */
            }
            break;
         }
   }
   if (npend == BUSTL_PEND_MAX)
      bustl_pend_join(m68k);
   if (npend == 0)
      pend_due = 0xFFFFFFFFu;
   p = &pend[npend++];
   p->at = rel;
   p->len = len;
   p->busy = len;
   p->raw_lo = p->raw_hi = bustl_rel(raw);
   p->busy_a = 0;
   p->a_hi = p->raw_hi;
   p->b_lo = p->raw_lo;
   p->approx = 0;
   p->master = (uint8_t)master;
   if (rel + len < pend_due)
      pend_due = rel + len;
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

/* `x100` hundredths of a clock: whole clocks are billed, the rest carried
 * to the master's next access (as the arbiter carries its own), so a frame
 * of fractional measured waits adds up to what was charged. */
void bus_timeline_access(int master, uint32_t x100)
{
   uint32_t len;
   if (master < 0 || master >= BUSTL_IDLE || x100 == 0)
      return;
   x100 += frac_x100[master];
   len = x100 / 100u;
   frac_x100[master] = x100 % 100u;
   if (len == 0)
      return;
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
   uint64_t now, ws, due;
   uint32_t carry0, k;

   if (n == 0 || clks_each == 0 || period == 0)
      return;
   /* The arbiter has already folded `elapsed` into its carry: undo that to
    * find where in the window the first refresh fell.  Refresh k falls
    * (k + 1) * period - carry0 into the window.  After MEMCON2 shortens
    * the period the carry can already exceed it: those refreshes were
    * due before the window and are placed at its start. */
   carry0 = carry_after + n * period - elapsed;
   now = bustl_now(BUSTL_REFRESH);
   ws = now > elapsed ? now - elapsed : 0;
   for (k = 0; k < n; k++)
   {
      due = (uint64_t)(k + 1u) * period;
      due = due > carry0 ? due - carry0 : 0;
      bustl_place(BUSTL_REFRESH, ws + due, clks_each);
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

   if (need_start)
   {
      /* The frame in progress started before this recording: only its
       * line is kept, the one the first recorded frame starts on. */
      carry_line = line;
      return;
   }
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

   qsort(work, nin, sizeof(work[0]), bustl_cmp);
   memset(&snapf, 0, sizeof(snapf));
   snapf.frame = frame_no;
   snapf.frame_clks = frame_clks;
   snapf.first_line = eff_first;
   snapf.last_line = eff_last;
   snapf.window_start = win_seen ? win_lo : 0;
   snapf.window_clks = win_seen ? win_clks : 0;
   snapf.merged = nmerged;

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
    * option is read before JaguarInit on a load), or inside a frame (the
    * debugger, halted mid-frame): the first frame is the next whole one,
    * and recording starts here, where it really starts. */
   need_start = 0;
   now = bustl_now(BUSTL_M68K);
   frame_start = now;
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
      cursor[m] = now;
   bustl_reset_frame();
   npend = 0;
   pend_due = 0xFFFFFFFFu;
   busTimelineActive = (eff_capture == 0 || eff_capture == frame_no);
}

/* Charges joined under queue pressure that fall on both sides of the
 * frame's end `f`: settle those charged before it here and leave the rest
 * in `p`, by own clock, as for a single charge.  Exact unless a group
 * spans the end (then shared by own clock).  The head is placed from the
 * entry's start, the rest from the end or after the head.  Its joins are
 * counted in the frame that settles its first clocks.  Returns whether
 * anything is left. */
static int bustl_pend_split(struct bustl_pend *p, uint32_t f)
{
   struct bustl_grp g[2], t[2];
   uint32_t n = bustl_grp_get(p, g), nt = 0, k;
   uint32_t head = 0, tail, s, end = p->at + p->len, room;

   for (k = 0; k < n; k++)
   {
      if (g[k].hi < f)
         head += g[k].busy;
      else if (g[k].lo >= f)
         t[nt++] = g[k];
      else
      {
         uint32_t h = (uint32_t)((uint64_t)g[k].busy * (f - g[k].lo)
                                 / ((uint64_t)g[k].hi - g[k].lo + 1u));
         head += h;
         t[nt] = g[k];
         t[nt].lo = f;
         t[nt].busy -= h;
         nt++;
      }
   }
   tail = p->busy - head;
   s = p->at + head > f ? p->at + head : f;   /* end > raw_hi >= f */
   room = end - s;
   if (tail > room)
   {
      /* A shared group's estimate is more than fits after the end. */
      uint32_t over = tail - room;
      head += over;
      tail = room;
      for (k = 0; k < nt && over; k++)
      {
         uint32_t d = t[k].busy < over ? t[k].busy : over;
         t[k].busy -= d;
         over -= d;
      }
   }
   if (head)
   {
      bustl_settle(p->master, p->at, s - p->at, head);
      nmerged += p->approx;
      p->approx = 0;
   }
   if (tail == 0)
      return 0;
   for (k = 0, n = 0; k < nt; k++)
      if (t[k].busy)
         t[n++] = t[k];
   p->at = s;
   p->len = end - s;
   bustl_grp_put(p, t, n);
   return 1;
}

void bus_timeline_end_frame(void)
{
   uint64_t now;
   uint32_t f, i, kept, nm;
   int captured = 0;

   /* Requested inside this frame: its first part was not recorded, so it
    * is not frame 1.  Recording starts at the next frame start. */
   if (need_start)
      return;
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
         struct bustl_pend p = pend[i];
         if (p.raw_hi < f)
         {
            bustl_settle(p.master, p.at, p.len, p.busy);
            nmerged += p.approx;
         }
         else if (p.raw_lo >= f)
            pend[kept++] = p;
         else if (bustl_pend_split(&p, f))
            pend[kept++] = p;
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
      pend_due = 0xFFFFFFFFu;
      for (i = 0; i < npend; i++)
      {
         struct bustl_pend *p = &pend[i];
         uint64_t end;
         p->at -= f;    /* at >= raw_lo >= f */
         p->raw_lo -= f;
         p->raw_hi -= f;
         p->a_hi -= f;
         p->b_lo -= f;
         if (p->at + p->len < pend_due)
            pend_due = p->at + p->len;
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
   free(pend);
   work = NULL;
   snap = NULL;
   pend = NULL;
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

static void bustl_restart(uint32_t next_frame);

/* Recompute what is in effect from the two requests. */
static int bustl_apply(void)
{
   int on, use_dbg = 0;
   uint32_t cap = 0, first = 0, last = BUSTL_MAX_LINE;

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
   if (!pend)
      pend = (struct bustl_pend *)malloc(BUSTL_PEND_MAX * sizeof(*pend));
   if (!work || !snap || !pend)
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
   bustl_restart(1);
   return 1;
}

/* Record again from scratch: nothing captured, nothing waiting, and
 * next_frame numbers the next whole frame. */
static void bustl_restart(uint32_t next_frame)
{
   int m;
   uint64_t now;

   have_snap = 0;
   now = bustl_now(BUSTL_M68K);
   frame_start = now;
   /* Nothing is recorded until bus_timeline_begin_frame(): the request
    * may come mid-frame (the debugger, halted inside one), and the rest
    * of that frame is not a whole frame. */
   need_start = 1;
   frame_no = next_frame;
   carry_line = 0;
   for (m = 0; m < BUSTL_MASTER_COUNT; m++)
   {
      cursor[m] = now;
      frac_x100[m] = 0;
   }
   bustl_reset_frame();
   npend = 0;
   pend_due = 0xFFFFFFFFu;
   busTimelineOn = 1;
   busTimelineActive = 0;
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
       && opt_restart_on_load == req->restart_on_load
       && opt_last == last && strcmp(csv, opt_csv) == 0
       && strcmp(json, opt_json) == 0)
      return;
   opt_on = 1;
   opt_done = 0;
   opt_frame = req->capture_frame;
   opt_restart_on_load = req->restart_on_load;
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

void bus_timeline_state_loaded(void)
{
   /* Off, or its frame N already written (eff_valid stays set then, but
    * recording is off): nothing to restart. */
   if (eff_valid && busTimelineOn)
   {
      /* Only end_frame advances frame_no. A partial frame is retried
       * even when we count speculative executions across restores. */
      bustl_restart(eff_capture && !opt_restart_on_load ? frame_no : 1);
   }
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

/* After a write that failed part way: leave the file empty, so no partial
 * timeline passes for a whole one (a whole file always has a header). */
static void bustl_truncate(const char *path)
{
   FILE *fp = fopen(path, "w");
   if (fp)
      fclose(fp);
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
   if (failed)
      bustl_truncate(path);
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
   fprintf(fp, "},\n\"spans_kept\":%lu,\"spans_merged\":%lu,\n"
               "\"span_fields\":[\"master\",\"start\",\"len\",\"busy\",\"line\"],\n"
               "\"spans\":[",
           (unsigned long)f->nspans, (unsigned long)f->merged);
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
   if (failed)
      bustl_truncate(path);
   return !failed;
}
