/*
 * bus_trace.c -- per-access bus trace and DRAM page observer.  See
 * bus_trace.h and docs/bus-profiler.md.
 */

#include "bus_trace.h"
#include "bus_arbiter.h"
#include "bus_profile.h"   /* bus_profile_json_path */
#include <errno.h>
#if defined(_MSC_VER) && _MSC_VER < 1900
#include <compat/msvc.h>  /* snprintf on MSVC before 2015 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/types.h>
#include <sys/stat.h>
#define BT_HAVE_POSIX_STAT 1
#endif

int busTraceActive = 0;
int busTraceArmed = 0;

#define BT_NO_ROW    0xFFFFFFFFu
#define BT_DRAM_END  0x200000u   /* populated DRAM is $0-$1FFFFF */
#define BT_PATH_MAX  1024
#define BT_SPEC_MAX  96
/* GPU / DSP DRAM access times kept for the trigger.  The scheduler runs
 * the GPU's whole slice (at most a halfline, ~850 clocks, of up to 2x
 * RISC cycles) before the DSP's for the same stretch, so each side must
 * still hold a slice's worth of accesses when the other one gets there:
 * when full, the older half is dropped, leaving at least BT_COINC / 2. */
#define BT_COINC     4096

enum { BT_PAGE_NONE = 0, BT_PAGE_HIT, BT_PAGE_MISS };

static const char *const bt_master_names[BT_MASTER_COUNT] =
{
   "68K", "GPU", "DSP", "OP", "BLT", "REF"
};
static const char bt_rw_chars[5] = { 'R', 'W', 'F', 'B', '-' };

struct BusTraceRec
{
   uint64_t tick;          /* when the master issued it (ready)         */
   uint64_t frame_tick;    /* the first system clock of its frame       */
   uint32_t frame;
   uint32_t addr;
   uint32_t data;
   uint32_t charge_x100;   /* what the model charged, sysclk-hundredths */
   uint32_t start_off;     /* clocks from ready to the bus cycle start  */
   uint32_t done_off;      /* clocks from ready to done                 */
   uint8_t master;
   uint8_t rw;
   uint8_t size;
   uint8_t page;
};

struct BusTraceNote
{
   uint32_t charge_x100;
   uint32_t start_off;
   uint32_t done_off;
   int pipe;
};

static bus_trace_clock_t bt_clock = NULL;
static bus_trace_log_t bt_log = NULL;
static FILE *bt_file = NULL;
static struct BusTraceSpec bt_spec;

/* The last request that started a trace, as the caller made it (see
 * bus_trace_configure). */
static int bt_req_valid = 0;
static char bt_req_spec[BT_SPEC_MAX];
static char bt_req_path[BT_PATH_MAX];
/* The last request that failed: tried again each time it is made, but
 * its error is said once. */
static int bt_fail_valid = 0;
static char bt_fail_spec[BT_SPEC_MAX];
static char bt_fail_path[BT_PATH_MAX];
static int bt_quiet = 0;

static uint32_t bt_frame;            /* frame being run, 1-based          */
static uint64_t bt_frame_tick;       /* its first system clock            */
static uint32_t bt_first_frame;      /* frame of the first line written   */
static int bt_recording;             /* past the start (or the trigger)   */
static uint32_t bt_written;          /* access lines written, pre-roll not */

static uint32_t bt_open_row = BT_NO_ROW;   /* the page observer */

static struct BusTraceNote bt_notes[BT_MASTER_COUNT];

/* Waiting for the GPU+DSP trigger: the last accesses, and the times of
 * the last GPU and DSP DRAM accesses. */
static struct BusTraceRec bt_ring[BUSTRACE_PREROLL];
static uint32_t bt_ring_head;
static uint32_t bt_ring_n;
static uint64_t bt_coinc[2][BT_COINC];   /* ascending */
static uint32_t bt_coinc_n[2];

void bus_trace_set_clock(bus_trace_clock_t fn)
{
   bt_clock = fn;
}

uint32_t bus_trace_lines(void)
{
   return bt_written;
}

uint32_t bus_trace_open_row(void)
{
   return bt_open_row;
}

void bus_trace_observer_reset(void)
{
   bt_open_row = BT_NO_ROW;
}

/* ------------------------------------------------------------------ */
/* Spec                                                                */
/* ------------------------------------------------------------------ */

/* A whole decimal number in [lo, hi] at *p; advances *p past it. */
static int bt_number(const char **p, uint32_t lo, uint32_t hi, uint32_t *out)
{
   const char *s = *p;
   uint32_t v = 0;
   int digits = 0;

   while (*s >= '0' && *s <= '9')
   {
      if (++digits > 9)
         return 0;
      v = v * 10u + (uint32_t)(*s - '0');
      s++;
   }
   if (!digits || v < lo || v > hi)
      return 0;
   *out = v;
   *p = s;
   return 1;
}

/* "gpudsp[:WINDOW]" at *p. */
static int bt_trigger(const char **p, struct BusTraceSpec *sp)
{
   if (strncmp(*p, "gpudsp", 6) != 0)
      return 0;
   *p += 6;
   sp->window = BUSTRACE_DEF_WINDOW;
   if (**p == ':')
   {
      (*p)++;
      if (!bt_number(p, 1, BUSTRACE_MAX_WINDOW, &sp->window))
         return 0;
   }
   return 1;
}

int bus_trace_parse_spec(const char *text, struct BusTraceSpec *out)
{
   struct BusTraceSpec sp;
   const char *p = text;

   if (!text || !out)
      return 0;
   memset(&sp, 0, sizeof(sp));
   sp.frame = 1;
   if (!bt_number(&p, 1, BUSTRACE_MAX_COUNT, &sp.count))
      return 0;
   if (*p == '@')
   {
      p++;
      if (*p == '\0')
         return 0;   /* "N@" names no start */
      if (*p == 'g')
      {
         if (!bt_trigger(&p, &sp))
            return 0;
      }
      else
      {
         if (*p >= '0' && *p <= '9'
             && !bt_number(&p, 1, 100000000u, &sp.frame))
            return 0;
         if (*p == '+')
         {
            p++;
            if (!bt_number(&p, 0, 100000000u, &sp.clk))
               return 0;
         }
         if (*p == ',')
         {
            p++;
            if (!bt_trigger(&p, &sp))
               return 0;
         }
      }
   }
   if (*p != '\0')
      return 0;
   *out = sp;
   return 1;
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

static void bt_say(const char *line)
{
   if (bt_log && !bt_quiet)
      bt_log(line);
}

static void bt_close(const char *how)
{
   char buf[160];
   int failed;

   busTraceActive = 0;
   busTraceArmed = 0;
   if (!bt_file)
      return;
   if (bt_written)
      fprintf(bt_file, "# end%s: %lu accesses, frames %lu to %lu\n", how,
              (unsigned long)bt_written, (unsigned long)bt_first_frame,
              (unsigned long)bt_frame);
   else
      fprintf(bt_file, "# end%s: no accesses\n", how);
   failed = ferror(bt_file);
   if (fclose(bt_file) != 0)
      failed = 1;
   bt_file = NULL;
   if (failed)
      bt_say("[bus] writing the bus trace failed: the file is incomplete");
   else if (!how[0])
   {
      sprintf(buf, "[bus] bus trace written: %lu accesses",
              (unsigned long)bt_written);
      bt_say(buf);
   }
}

/* 1 when the line is in the file; 0 when the write failed (the trace is
 * then closed and off). */
static int bt_write(const struct BusTraceRec *r, long seq)
{
   /* From the start of the record's own frame, which for a pre-roll line
    * can be an earlier one than the frame being run. */
   long ready = (long)(r->tick >= r->frame_tick ? r->tick - r->frame_tick
                                                : 0u);
   const char *page = r->page == BT_PAGE_HIT ? "hit"
                    : r->page == BT_PAGE_MISS ? "miss" : "-";
   unsigned long c = (unsigned long)r->charge_x100;

   if (r->tick < r->frame_tick)
      ready = -(long)(r->frame_tick - r->tick);
   fprintf(bt_file, "%ld %lu %ld %s %c %06lx ", seq, (unsigned long)r->frame,
           ready, bt_master_names[r->master], bt_rw_chars[r->rw],
           (unsigned long)r->addr);
   switch (r->size)
   {
      case 1:  fprintf(bt_file, "%02lx", (unsigned long)(r->data & 0xFFu)); break;
      case 2:  fprintf(bt_file, "%04lx", (unsigned long)(r->data & 0xFFFFu)); break;
      default: fprintf(bt_file, "%08lx", (unsigned long)r->data); break;
   }
   /* Charge from integers: "%.2f" prints a comma under a frontend's
    * comma-decimal LC_NUMERIC. */
   fprintf(bt_file, " %u %lu.%02lu %ld %ld %s\n", (unsigned)r->size,
           c / 100ul, c % 100ul, ready + (long)r->start_off,
           ready + (long)r->done_off, page);
   if (ferror(bt_file))
   {
      fclose(bt_file);
      bt_file = NULL;
      busTraceActive = 0;
      busTraceArmed = 0;
      bt_say("[bus] writing the bus trace failed: the file is incomplete "
             "and the trace is off");
      return 0;
   }
   return 1;
}

/* The access is in the file: count it, stop at the end. */
static void bt_emit(const struct BusTraceRec *r)
{
   if (!bt_file)
      return;
   if (!bt_write(r, (long)bt_written))
      return;   /* not written: not counted */
   if (bt_written == 0)
      bt_first_frame = r->frame;
   bt_written++;
   if (bt_written >= bt_spec.count)
      bt_close("");
}

/* ------------------------------------------------------------------ */
/* Observer and recording                                              */
/* ------------------------------------------------------------------ */

static int bt_observe(uint32_t addr)
{
   uint32_t row;
   int miss;

   /* Only the 2 MB that is populated ($0-$1FFFFF) has rows.  Writes to
    * $200000-$7FFFFF fall on no device (jaguar.c drops them) and the
    * 68000 reads nothing there, so an access there opens no row. */
   if (addr >= BT_DRAM_END)
      return BT_PAGE_NONE;
   row = addr >> 12;
   miss = row != bt_open_row;
   bt_open_row = row;
   if (busProfileActive && busArbiter.enabled)
      bus_profile_event(miss ? BUSPROF_EV_DRAM_PAGE_MISS
                             : BUSPROF_EV_DRAM_ROW_HIT, 1);
   return miss ? BT_PAGE_MISS : BT_PAGE_HIT;
}

static uint64_t bt_now(int master)
{
   return bt_clock ? bt_clock(master) : 0u;
}

/* First index in side `side`'s times that is >= tick. */
static uint32_t bt_coinc_find(int side, uint64_t tick)
{
   uint32_t lo = 0, hi = bt_coinc_n[side];

   while (lo < hi)
   {
      uint32_t mid = lo + (hi - lo) / 2u;
      if (bt_coinc[side][mid] < tick)
         lo = mid + 1u;
      else
         hi = mid;
   }
   return lo;
}

/* GPU+DSP trigger: is there a DRAM access by the other one within the
 * window of `tick`?  Emulation order is not time order (a slice's GPU
 * accesses are all made before its DSP ones), so both sides keep their
 * recent times, sorted, and each new access is checked against the
 * other's nearest. */
static int bt_coincide(int side, uint64_t tick, uint64_t *other_tick)
{
   int o = side ^ 1;
   uint32_t i = bt_coinc_find(o, tick);
   uint64_t best = 0, d, best_d = 0;
   int found = 0;
   uint64_t *t;

   if (i < bt_coinc_n[o])
   {
      best = bt_coinc[o][i];
      best_d = best - tick;
      found = 1;
   }
   if (i > 0)
   {
      d = tick - bt_coinc[o][i - 1u];
      if (!found || d <= best_d)
      {
         best = bt_coinc[o][i - 1u];
         best_d = d;
         found = 1;
      }
   }
   if (found && best_d <= bt_spec.window)
   {
      *other_tick = best;
      return 1;
   }
   /* Keep this one, in order (a master's times only go forward, but
    * allow for a step back). */
   t = bt_coinc[side];
   if (bt_coinc_n[side] == BT_COINC)
   {
      memmove(t, t + BT_COINC / 2u, (BT_COINC / 2u) * sizeof(*t));
      bt_coinc_n[side] = BT_COINC / 2u;
   }
   i = bt_coinc_n[side];
   if (i > 0 && t[i - 1u] > tick)
   {
      i = bt_coinc_find(side, tick);
      memmove(t + i + 1u, t + i, (bt_coinc_n[side] - i) * sizeof(*t));
   }
   t[i] = tick;
   bt_coinc_n[side]++;
   return 0;
}

static void bt_flush_ring(void)
{
   uint32_t i, start;
   long n = (long)bt_ring_n;

   start = (bt_ring_head + BUSTRACE_PREROLL - bt_ring_n) % BUSTRACE_PREROLL;
   for (i = 0; i < bt_ring_n && bt_file; i++)
      bt_write(&bt_ring[(start + i) % BUSTRACE_PREROLL], (long)i - n);
   bt_ring_n = 0;
   bt_ring_head = 0;
}

static void bt_record(struct BusTraceRec *r)
{
   if (bt_recording)
   {
      bt_emit(r);
      return;
   }
   if (r->frame == bt_spec.frame && r->tick >= r->frame_tick
       && r->tick - r->frame_tick < bt_spec.clk)
      return;   /* before the start clock */
   if (!bt_spec.window)
   {
      bt_recording = 1;
      bt_emit(r);
      return;
   }
   /* Waiting for the GPU+DSP trigger: keep a pre-roll. */
   {
      uint64_t other = 0;
      int hit = 0;
      int side = r->master == BT_GPU ? 0 : r->master == BT_DSP ? 1 : -1;
      if (side >= 0 && r->addr < BT_DRAM_END)
         hit = bt_coincide(side, r->tick, &other);
      if (!hit)
      {
         bt_ring[bt_ring_head] = *r;
         bt_ring_head = (bt_ring_head + 1u) % BUSTRACE_PREROLL;
         if (bt_ring_n < BUSTRACE_PREROLL)
            bt_ring_n++;
         return;
      }
      fprintf(bt_file, "# trigger: %s %06lx and %s DRAM %lu clks apart; "
                       "%lu earlier accesses follow (negative seq)\n",
              bt_master_names[r->master], (unsigned long)r->addr,
              side == 0 ? "DSP" : "GPU",
              (unsigned long)(other > r->tick ? other - r->tick
                                              : r->tick - other),
              (unsigned long)bt_ring_n);
      bt_flush_ring();
      bt_recording = 1;
      bt_emit(r);
   }
}

static void bt_take_note(int master, struct BusTraceRec *r)
{
   struct BusTraceNote *n = &bt_notes[master];
   uint32_t charge = (n->charge_x100 + 50u) / 100u;

   r->charge_x100 = n->charge_x100;
   if (n->pipe)
   {
      r->start_off = n->start_off;
      r->done_off = n->done_off;
   }
   else
   {
      r->start_off = 0;
      r->done_off = charge;
   }
   memset(n, 0, sizeof(*n));
}

void bus_trace_access(int master, int rw, uint32_t addr, uint32_t data,
                      int size)
{
   struct BusTraceRec r;
   int page;

   if (master < 0 || master >= BT_MASTER_COUNT)
      return;
   addr &= 0xFFFFFFu;
   page = bt_observe(addr);
   /* A long the 68000 makes as two word cycles can start two bytes
    * before a 4 KB boundary: its second cycle opens the next row.  One
    * record, but the observer follows both rows (and a miss in either
    * makes the record's page a miss). */
   if (page != BT_PAGE_NONE && size > 1
       && ((addr + (uint32_t)size - 1u) & 0xFFFu) < (addr & 0xFFFu)
       && bt_observe(addr + (uint32_t)size - 1u) == BT_PAGE_MISS)
      page = BT_PAGE_MISS;
   if (!busTraceActive || !bt_file)
      return;
   r.tick = bt_now(master);
   r.frame = bt_frame;
   r.frame_tick = bt_frame_tick;
   r.addr = addr;
   r.data = data;
   r.master = (uint8_t)master;
   r.rw = (uint8_t)rw;
   r.size = (uint8_t)size;
   r.page = (uint8_t)page;
   bt_take_note(master, &r);
   if (master == BT_M68K)
   {
      /* A 68000 bus cycle is 8 system clocks before any wait state; a
       * long is two of them. */
      uint32_t cyc = size == 4 ? 16u : 8u;
      r.done_off += cyc;
   }
   bt_record(&r);
}

void bus_trace_note(int master, uint32_t charge_x100)
{
   if (master < 0 || master >= BT_MASTER_COUNT)
      return;
   bt_notes[master].charge_x100 += charge_x100;
}

void bus_trace_note_pipe(int master, uint32_t start_off, uint32_t done_off)
{
   if (master < 0 || master >= BT_MASTER_COUNT)
      return;
   bt_notes[master].pipe = 1;
   bt_notes[master].start_off = start_off;
   bt_notes[master].done_off = done_off;
}

/* A blit or a refresh: no single address, and the observer cannot follow
 * the row through it, so the next access starts from no open row. */
static void bt_event(int master, int clock_of, int rw, uint32_t addr,
                     uint32_t data, uint32_t clks)
{
   struct BusTraceRec r;

   bt_open_row = BT_NO_ROW;
   if (!busTraceActive || !bt_file)
      return;
   r.tick = bt_now(clock_of);
   r.frame = bt_frame;
   r.frame_tick = bt_frame_tick;
   r.addr = addr & 0xFFFFFFu;
   r.data = data;
   r.charge_x100 = clks * 100u;
   r.start_off = 0;
   r.done_off = clks;
   r.master = (uint8_t)master;
   r.rw = (uint8_t)rw;
   r.size = 0;
   r.page = BT_PAGE_NONE;
   bt_record(&r);
}

/* A blit starts when its B_CMD write is made: at the writer's place in
 * time (the GPU's or the DSP's own, in its slice), not the 68000's. */
void bus_trace_blit(int by, uint32_t dst_base, uint32_t cmd, uint32_t clks)
{
   if (by != BT_GPU && by != BT_DSP)
      by = BT_M68K;
   bt_event(BT_BLITTER, by, BT_BLIT, dst_base, cmd, clks);
}

void bus_trace_refresh(uint32_t cycles, uint32_t clks)
{
   bt_event(BT_REFRESH, BT_REFRESH, BT_NONE, 0, cycles, clks);
}

/* ------------------------------------------------------------------ */
/* Frames and configuration                                            */
/* ------------------------------------------------------------------ */

static void bt_go_active(void)
{
   if (busTraceActive)
      return;
   memset(bt_notes, 0, sizeof(bt_notes));
   busTraceActive = 1;
}

/* Called as each frame starts to run.  A trace set up while content
 * loads (before the hardware is reset and booted) waits here: frame 1 is
 * the first frame run, and nothing from the load and the reset is
 * recorded or counted against N. */
void bus_trace_begin_frame(void)
{
   if (!busTraceArmed)
      return;
   bt_frame++;
   bt_frame_tick = bt_now(BT_M68K);
   if (bt_frame >= bt_spec.frame)
      bt_go_active();
}

static void bt_stop(void)
{
   bt_req_valid = 0;
   bt_close(" (stopped before the count was reached)");
   bt_recording = 0;
}

void bus_trace_shutdown(void)
{
   bt_stop();
   bt_fail_valid = 0;   /* the next load says a failure again */
   bus_profile_trace_released();
}

int bus_trace_same_file(const char *a, const char *b)
{
#ifdef BT_HAVE_POSIX_STAT
   struct stat sa, sb;
#endif

   if (!a || !b || !a[0] || !b[0])
      return 0;
   if (strcmp(a, b) == 0)
      return 1;
#ifdef BT_HAVE_POSIX_STAT
   if (stat(a, &sa) == 0 && stat(b, &sb) == 0)
      return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#endif
   return 0;
}

int bus_trace_owns_file(const char *path)
{
   return bt_req_valid && bus_trace_same_file(path, bt_req_path);
}

/* Start the trace bus_trace_configure asked for: 1 when it runs. */
static int bt_start(const char *spec, const char *path)
{
   struct BusTraceSpec sp;
   const char *prof = bus_profile_json_path();

   if (strlen(spec) >= BT_SPEC_MAX || strlen(path) >= BT_PATH_MAX)
   {
      bt_say("[bus] Bus Trace: the spec or the file path is too long");
      return 0;
   }
   if (!bus_trace_parse_spec(spec, &sp))
   {
      bt_say("[bus] Bus Trace: the spec is not N[@FRAME][+CLK][,gpudsp[:W]]: "
             "no trace");
      return 0;
   }
   if (prof && bus_trace_same_file(path, prof))
   {
      /* Opening it would truncate the running profile. */
      bt_say("[bus] Bus Trace: the trace path is the bus profile's JSON "
             "file: no trace");
      return 0;
   }
   bt_file = fopen(path, "w");
   if (!bt_file)
   {
      char msg[400];
      const char *why = strerror(errno);
      snprintf(msg, sizeof(msg), "[bus] could not open the bus trace file "
               "'%.240s%s' for writing: %.80s", path,
               strlen(path) > 240 ? "..." : "", why ? why : "?");
      bt_say(msg);
      return 0;
   }
   bt_spec = sp;
   bt_frame = 0;        /* no frame run yet: the first begins frame 1 */
   bt_frame_tick = 0;
   bt_first_frame = 0;
   bt_recording = 0;
   bt_written = 0;
   bt_ring_head = bt_ring_n = 0;
   bt_coinc_n[0] = bt_coinc_n[1] = 0;
   /* Nothing followed the row since the last observation, unless the
    * profiler is running: then its open row is right, and kept. */
   if (!busProfileActive)
      bt_open_row = BT_NO_ROW;
   memset(bt_notes, 0, sizeof(bt_notes));

   fprintf(bt_file, "# Virtual Jaguar bus trace 1 (docs/bus-profiler.md)\n");
   fprintf(bt_file, "# spec %s: %lu accesses from frame %lu, %lu clks in",
           spec, (unsigned long)sp.count, (unsigned long)sp.frame,
           (unsigned long)sp.clk);
   if (sp.window)
      fprintf(bt_file, ", after GPU and DSP DRAM accesses within %lu clks",
              (unsigned long)sp.window);
   fprintf(bt_file, "\n# dram_timing %s\n",
           !busArbiter.enabled ? "disabled"
           : busArbiter.measured ? "measured" : "enabled");
   fprintf(bt_file, "# times are system clocks from the frame's start; "
                    "lines are in emulation order\n");
   fprintf(bt_file, "# seq frame ready master rw addr data size charge "
                    "start done page\n");
   if (ferror(bt_file))
   {
      fclose(bt_file);
      bt_file = NULL;
      bt_say("[bus] writing the bus trace failed: no trace");
      return 0;
   }
   busTraceArmed = 1;   /* recording waits for bus_trace_begin_frame */
   return 1;
}

int bus_trace_configure(const char *spec, const char *path,
                        bus_trace_log_t log_fn)
{
   int ok, again;

   if (!spec)
      spec = "";
   if (!path)
      path = "";
   if (!spec[0] || !path[0])
   {
      bus_trace_shutdown();
      return 1;
   }
   /* Same request as the last one that started: keep the run (or the
    * finished file). */
   if (bt_req_valid && strcmp(spec, bt_req_spec) == 0
       && strcmp(path, bt_req_path) == 0)
   {
      bt_log = log_fn;
      return 1;
   }
   /* A request that failed is tried again (the directory may exist by
    * now), but its error is not said again. */
   again = bt_fail_valid && strcmp(spec, bt_fail_spec) == 0
        && strcmp(path, bt_fail_path) == 0;
   bt_stop();
   bt_log = log_fn;
   bt_quiet = again;
   ok = bt_start(spec, path);
   bt_quiet = 0;
   if (!ok)
   {
      bt_fail_valid = strlen(spec) < BT_SPEC_MAX && strlen(path) < BT_PATH_MAX;
      if (bt_fail_valid)
      {
         snprintf(bt_fail_spec, sizeof(bt_fail_spec), "%s", spec);
         snprintf(bt_fail_path, sizeof(bt_fail_path), "%s", path);
      }
      bus_profile_trace_released();
      return 0;
   }
   bt_fail_valid = 0;
   bt_req_valid = 1;
   snprintf(bt_req_spec, sizeof(bt_req_spec), "%s", spec);
   snprintf(bt_req_path, sizeof(bt_req_path), "%s", path);
   bus_profile_trace_released();   /* the old file, if not this one */
   return 1;
}
