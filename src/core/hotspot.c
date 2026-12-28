/*
 * hotspot.c -- per-processor hot-spot profiler.  See hotspot.h.
 */

/* The report's temporary file is created exclusively (see hs_open_tmp):
 * POSIX open()/fdopen() on Unix-likes, the CRT's _open() and
 * MoveFileExA() on Windows, plain stdio elsewhere (consoles). */
#if defined(HOTSPOT_TEST_STDIO_FILES)
/* test/test_hotspot_stdio only: the plain-stdio fallback on any host. */
#elif defined(_WIN32) && !defined(_XBOX)
#define HS_FILE_WIN32 1
#elif defined(__unix__) || defined(__APPLE__) || defined(__HAIKU__)
#define HS_FILE_POSIX 1
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200112L   /* fdopen() under a strict -std=c99 */
#endif
#endif

#include "hotspot.h"
#if defined(_MSC_VER) && _MSC_VER < 1900
#include <compat/msvc.h>  /* snprintf on MSVC before 2015 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(HS_FILE_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <process.h>
#include <errno.h>
#elif defined(HS_FILE_POSIX)
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#else
#include <errno.h>
#endif

int hotspotActive  = 0;
int hotspotEnabled = 0;

/* RISC local RAM: indexed directly, one slot per 16-bit word. */
#define HS_GPU_RAM_BASE  0x00F03000u
#define HS_GPU_RAM_SIZE  0x1000u
#define HS_DSP_RAM_BASE  0x00F1B000u
#define HS_DSP_RAM_SIZE  0x2000u

/* Open-addressed hashes (power-of-two sizes).  A typical title runs a few
 * thousand distinct 68K instructions in a window; the RISCs run almost
 * everything from local RAM, so their outside-RAM tables stay small. */
#define HS_M68K_HASH_BITS 15            /* 32768 PCs */
#define HS_RISC_HASH_BITS 11            /* 2048 PCs per RISC */
#define HS_MAX_PROBE      32

#define HS_PATH_MAX 1024
#define HS_LOG_TOP  8                   /* entries per processor in a log line */

static const char *const hs_proc_key[HOTSPOT_PROC_COUNT] = { "m68k", "gpu", "dsp" };
static const char *const hs_proc_label[HOTSPOT_PROC_COUNT] = { "68K", "GPU", "DSP" };

enum
{
   HS_REG_DRAM = 0,
   HS_REG_CART,
   HS_REG_BOOT,
   HS_REG_GPU_RAM,
   HS_REG_DSP_RAM,
   HS_REG_IO,
   HS_REG_OTHER,
   HS_REG_COUNT
};

static const char *const hs_region_names[HS_REG_COUNT] =
{
   "DRAM", "cart", "boot ROM", "GPU RAM", "DSP RAM", "I/O", "other"
};

struct hs_table
{
   /* Direct-indexed local RAM (RISCs only). */
   uint32_t  local_base;
   uint32_t  local_size;             /* bytes; 0 = none */
   uint64_t *local_count;
   uint64_t *local_stall;
   /* Hash for everything else.  A slot is empty while its count is 0. */
   uint32_t  hash_shift;
   uint32_t  hash_mask;
   uint32_t *hash_key;
   uint64_t *hash_count;
   uint64_t *hash_stall;             /* NULL for the 68K */
   /* Window totals. */
   uint64_t  total;
   uint64_t  stall_total;
   uint64_t  untracked;
   uint64_t  untracked_stall;
   /* Stall ticks a delay slot (or nested slots) already took from the
    * instruction now running, to come off its own charge (RISCs only). */
   uint32_t  slot_pending;
};

struct hs_entry
{
   uint32_t pc;
   uint64_t count;
   uint64_t stall;
};

static struct hs_table tables[HOTSPOT_PROC_COUNT];

static int out_mask = 0;
static hotspot_log_t out_log = NULL;
static char json_path[HS_PATH_MAX];
static char json_tmp[HS_PATH_MAX + 48];
static uint32_t json_tmp_seq;        /* makes each temporary name unique */
static uint32_t win_period = HOTSPOT_DEFAULT_FRAMES;
static uint32_t skip_frames = 0;
static uint32_t top_n = HOTSPOT_DEFAULT_TOP;

static uint32_t frame_no;            /* frames since profiling started */
static uint32_t win_first;           /* first frame of the window      */
static uint32_t win_frames;          /* frames in the window so far    */
static uint32_t win_index;           /* windows reported so far        */

/* The last request as made, so a repeat leaves the run alone. */
static int req_valid = 0;
static struct HotspotConfig req;
static char req_path[HS_PATH_MAX];

/* ------------------------------------------------------------------ */

static int hs_region(uint32_t addr)
{
   addr &= 0x00FFFFFFu;
   if (addr < 0x00800000u)
      return HS_REG_DRAM;            /* 2 MB, mirrored up to $7FFFFF */
   if (addr < 0x00E00000u)
      return HS_REG_CART;
   if (addr < 0x00E40000u)
      return HS_REG_BOOT;
   if (addr - HS_GPU_RAM_BASE < HS_GPU_RAM_SIZE)
      return HS_REG_GPU_RAM;
   if (addr - HS_DSP_RAM_BASE < HS_DSP_RAM_SIZE)
      return HS_REG_DSP_RAM;
   if (addr >= 0x00F00000u && addr < 0x00F20000u)
      return HS_REG_IO;
   return HS_REG_OTHER;
}

const char *hotspot_region_name(uint32_t addr)
{
   return hs_region_names[hs_region(addr)];
}

static void hs_free_tables(void)
{
   int p;

   for (p = 0; p < HOTSPOT_PROC_COUNT; p++)
   {
      free(tables[p].local_count);
      free(tables[p].local_stall);
      free(tables[p].hash_key);
      free(tables[p].hash_count);
      free(tables[p].hash_stall);
   }
   memset(tables, 0, sizeof(tables));
}

static int hs_alloc_table(struct hs_table *t, uint32_t local_base,
                          uint32_t local_size, unsigned hash_bits,
                          int with_stall)
{
   uint32_t n = 1u << hash_bits;

   t->local_base = local_base;
   t->local_size = local_size;
   if (local_size)
   {
      t->local_count = (uint64_t *)calloc(local_size / 2, sizeof(uint64_t));
      t->local_stall = (uint64_t *)calloc(local_size / 2, sizeof(uint64_t));
      if (!t->local_count || !t->local_stall)
         return 0;
   }
   t->hash_shift = 32u - hash_bits;
   t->hash_mask  = n - 1u;
   t->hash_key   = (uint32_t *)calloc(n, sizeof(uint32_t));
   t->hash_count = (uint64_t *)calloc(n, sizeof(uint64_t));
   if (!t->hash_key || !t->hash_count)
      return 0;
   if (with_stall)
   {
      t->hash_stall = (uint64_t *)calloc(n, sizeof(uint64_t));
      if (!t->hash_stall)
         return 0;
   }
   return 1;
}

static int hs_alloc_tables(void)
{
   memset(tables, 0, sizeof(tables));
   if (!hs_alloc_table(&tables[HOTSPOT_M68K], 0, 0, HS_M68K_HASH_BITS, 0)
       || !hs_alloc_table(&tables[HOTSPOT_GPU], HS_GPU_RAM_BASE,
                          HS_GPU_RAM_SIZE, HS_RISC_HASH_BITS, 1)
       || !hs_alloc_table(&tables[HOTSPOT_DSP], HS_DSP_RAM_BASE,
                          HS_DSP_RAM_SIZE, HS_RISC_HASH_BITS, 1))
   {
      hs_free_tables();
      return 0;
   }
   return 1;
}

static void hs_clear_tables(void)
{
   int p;

   for (p = 0; p < HOTSPOT_PROC_COUNT; p++)
   {
      struct hs_table *t = &tables[p];
      uint32_t n = t->hash_mask + 1u;

      if (t->local_count)
         memset(t->local_count, 0, (t->local_size / 2) * sizeof(uint64_t));
      if (t->local_stall)
         memset(t->local_stall, 0, (t->local_size / 2) * sizeof(uint64_t));
      if (t->hash_key)
         memset(t->hash_key, 0, n * sizeof(uint32_t));
      if (t->hash_count)
         memset(t->hash_count, 0, n * sizeof(uint64_t));
      if (t->hash_stall)
         memset(t->hash_stall, 0, n * sizeof(uint64_t));
      t->total = t->stall_total = t->untracked = t->untracked_stall = 0;
      t->slot_pending = 0;
   }
}

/* ------------------------------------------------------------------ */
/* Hot path (only reached while hotspotActive)                         */

static void hs_hash_add(struct hs_table *t, uint32_t pc, uint32_t stall)
{
   uint32_t i = (pc * 2654435761u) >> t->hash_shift;
   unsigned n;

   for (n = 0; n < HS_MAX_PROBE; n++)
   {
      if (t->hash_count[i] == 0)
      {
         t->hash_key[i] = pc;
         t->hash_count[i] = 1;
         if (t->hash_stall)
            t->hash_stall[i] = stall;
         return;
      }
      if (t->hash_key[i] == pc)
      {
         t->hash_count[i]++;
         if (t->hash_stall)
            t->hash_stall[i] += stall;
         return;
      }
      i = (i + 1u) & t->hash_mask;
   }
   t->untracked++;
   t->untracked_stall += stall;
}

void hotspot_m68k(uint32_t pc)
{
   struct hs_table *t = &tables[HOTSPOT_M68K];

   t->total++;
   hs_hash_add(t, pc & 0x00FFFFFFu, 0);
}

/* One RISC instruction at pc, charged stall_ticks.  Even local-RAM PCs
 * index the flat array; odd ones (a jump can land a RISC on one) would
 * share their word's slot there, so they go to the hash under their exact
 * address. */
static void hs_risc_add(struct hs_table *t, uint32_t pc, uint32_t stall_ticks)
{
   uint32_t off = pc - t->local_base;

   t->total++;
   t->stall_total += stall_ticks;
   if (off < t->local_size && !(off & 1u))
   {
      t->local_count[off >> 1]++;
      t->local_stall[off >> 1] += stall_ticks;
      return;
   }
   hs_hash_add(t, pc, stall_ticks);
}

void hotspot_risc(int proc, uint32_t pc, uint32_t stall_ticks)
{
   struct hs_table *t = &tables[proc];
   uint32_t taken = t->slot_pending;

   /* Ticks its delay slot already accounted for are not this branch's. */
   t->slot_pending = 0;
   hs_risc_add(t, pc, stall_ticks > taken ? stall_ticks - taken : 0u);
}

void hotspot_risc_slot(int proc, uint32_t pc, uint32_t span, uint32_t issue)
{
   struct hs_table *t = &tables[proc];
   uint32_t nested = t->slot_pending;

   /* span includes whatever a nested slot (this slot itself a taken
    * branch) already took; the owner of this slot gives up all of span
    * plus the issue ticks it was charged for this slot. */
   hs_risc_add(t, pc, span > nested ? span - nested : 0u);
   t->slot_pending = span + issue;
}

uint64_t hotspot_count(int proc, uint32_t pc, uint64_t *stall_ticks)
{
   struct hs_table *t;
   uint32_t off, i;
   unsigned n;

   if (stall_ticks)
      *stall_ticks = 0;
   if (proc < 0 || proc >= HOTSPOT_PROC_COUNT || !tables[proc].hash_count)
      return 0;
   t = &tables[proc];
   if (proc == HOTSPOT_M68K)
      pc &= 0x00FFFFFFu;
   off = pc - t->local_base;
   if (off < t->local_size && !(off & 1u))
   {
      if (stall_ticks)
         *stall_ticks = t->local_stall[off >> 1];
      return t->local_count[off >> 1];
   }
   i = (pc * 2654435761u) >> t->hash_shift;
   for (n = 0; n < HS_MAX_PROBE && t->hash_count[i]; n++)
   {
      if (t->hash_key[i] == pc)
      {
         if (stall_ticks && t->hash_stall)
            *stall_ticks = t->hash_stall[i];
         return t->hash_count[i];
      }
      i = (i + 1u) & t->hash_mask;
   }
   return 0;
}

/* ------------------------------------------------------------------ */
/* Reporting                                                           */

/* Order: larger key first, then the lower address (deterministic). */
static int hs_before(const struct hs_entry *a, const struct hs_entry *b,
                     int by_stall)
{
   uint64_t ka = by_stall ? a->stall : a->count;
   uint64_t kb = by_stall ? b->stall : b->count;

   if (ka != kb)
      return ka > kb;
   return a->pc < b->pc;
}

static void hs_offer(struct hs_entry *top, uint32_t *n, uint32_t cap,
                     const struct hs_entry *e, int by_stall)
{
   uint32_t i;

   if (by_stall ? e->stall == 0 : e->count == 0)
      return;
   if (*n == cap && !hs_before(e, &top[cap - 1], by_stall))
      return;
   i = (*n < cap) ? (*n)++ : cap - 1;
   while (i > 0 && hs_before(e, &top[i - 1], by_stall))
   {
      top[i] = top[i - 1];
      i--;
   }
   top[i] = *e;
}

struct hs_summary
{
   struct hs_entry top[HOTSPOT_MAX_TOP];
   struct hs_entry top_stall[HOTSPOT_MAX_TOP];
   uint32_t n_top;
   uint32_t n_stall;
   uint32_t distinct;
   uint64_t region[HS_REG_COUNT];
};

static void hs_summarise(int proc, struct hs_summary *s)
{
   const struct hs_table *t = &tables[proc];
   struct hs_entry e;
   uint32_t i, n;

   memset(s, 0, sizeof(*s));
   n = t->local_size / 2;
   for (i = 0; i < n; i++)
   {
      if (!t->local_count[i])
         continue;
      e.pc    = t->local_base + i * 2u;
      e.count = t->local_count[i];
      e.stall = t->local_stall[i];
      s->distinct++;
      s->region[hs_region(e.pc)] += e.count;
      hs_offer(s->top, &s->n_top, top_n, &e, 0);
      hs_offer(s->top_stall, &s->n_stall, top_n, &e, 1);
   }
   n = t->hash_mask + 1u;
   for (i = 0; i < n; i++)
   {
      if (!t->hash_count[i])
         continue;
      e.pc    = t->hash_key[i];
      e.count = t->hash_count[i];
      e.stall = t->hash_stall ? t->hash_stall[i] : 0;
      s->distinct++;
      s->region[hs_region(e.pc)] += e.count;
      hs_offer(s->top, &s->n_top, top_n, &e, 0);
      hs_offer(s->top_stall, &s->n_stall, top_n, &e, 1);
   }
}

static double hs_pct(uint64_t part, uint64_t whole)
{
   return whole ? (double)part * 100.0 / (double)whole : 0.0;
}

static void hs_write_entries(FILE *fp, const struct hs_entry *v, uint32_t n,
                             const struct hs_table *t)
{
   uint32_t i;

   fputc('[', fp);
   for (i = 0; i < n; i++)
      fprintf(fp, "%s{\"pc\":\"0x%06lX\",\"addr\":%lu,\"region\":\"%s\","
                  "\"count\":%.0f,\"pct\":%.3f,"
                  "\"stall_ticks\":%.0f,\"stall_pct\":%.3f}",
              i ? "," : "", (unsigned long)v[i].pc, (unsigned long)v[i].pc,
              hs_region_names[hs_region(v[i].pc)], (double)v[i].count,
              hs_pct(v[i].count, t->total), (double)v[i].stall,
              hs_pct(v[i].stall, t->stall_total));
   fputc(']', fp);
}

/* Create json_tmp, a new file next to the report, and open it for writing.
 * Exclusive creation: an existing file -- or a symlink planted under the
 * name -- is never opened, truncated or written through; another name is
 * tried instead.  The name carries the process id and a sequence number,
 * so it is not predictable from the report's path alone. */
static FILE *hs_open_tmp(void)
{
   unsigned tries;

   for (tries = 0; tries < 16; tries++)
   {
#if defined(HS_FILE_WIN32)
      int fd;
      FILE *fp;

      sprintf(json_tmp, "%s.%lu-%lu.tmp", json_path,
              (unsigned long)_getpid(), (unsigned long)json_tmp_seq++);
      fd = _open(json_tmp, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                 _S_IREAD | _S_IWRITE);
      if (fd < 0)
      {
         if (errno == EEXIST)
            continue;
         return NULL;
      }
      fp = _fdopen(fd, "wb");
      if (!fp)
      {
         _close(fd);
         remove(json_tmp);
      }
      return fp;
#elif defined(HS_FILE_POSIX)
      int fd, flags = O_WRONLY | O_CREAT | O_EXCL;
      FILE *fp;

#ifdef O_CLOEXEC
      flags |= O_CLOEXEC;
#endif
      sprintf(json_tmp, "%s.%lu-%lu.tmp", json_path,
              (unsigned long)getpid(), (unsigned long)json_tmp_seq++);
      /* O_EXCL with O_CREAT fails on any existing name, a dangling or
       * live symlink included (POSIX open()). */
      fd = open(json_tmp, flags, 0644);
      if (fd < 0)
      {
         if (errno == EEXIST)
            continue;
         return NULL;
      }
      fp = fdopen(fd, "w");
      if (!fp)
      {
         close(fd);
         remove(json_tmp);
      }
      return fp;
#else
      /* No exclusive create in C89 stdio: skip any name that already
       * opens, which is the best a platform without one allows (these are
       * single-user consoles). */
      FILE *fp;

      sprintf(json_tmp, "%s.%lu-%lu.tmp", json_path,
              (unsigned long)time(NULL), (unsigned long)json_tmp_seq++);
      fp = fopen(json_tmp, "rb");
      if (fp)
      {
         fclose(fp);
         continue;
      }
      return fopen(json_tmp, "wb");
#endif
   }
   return NULL;
}

/* Put json_tmp in place of the report.  On failure the previous report,
 * if any, is left where it was (and json_tmp is the caller's to remove). */
static int hs_install_tmp(void)
{
#if defined(HS_FILE_WIN32)
   /* rename() will not replace an existing file on Windows; this does,
    * in one step, and leaves the old report alone when it fails. */
   return MoveFileExA(json_tmp, json_path,
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#elif defined(HS_FILE_POSIX)
   /* Atomic: a reader polling the report sees the old one or the new. */
   return rename(json_tmp, json_path) == 0;
#else
   /* Elsewhere rename() may refuse to replace.  Move the old report aside
    * rather than deleting it, so a failure can put it back.  The name it
    * moves to is one nothing opens under: a file of the user's there is
    * never removed or replaced.  A name is taken when renaming it to
    * itself succeeds, and free when that fails with ENOENT: neither opens
    * it, so a FIFO there cannot block the write and an unreadable file is
    * not taken for free (Qodo on #1337).  Where rename() answers with
    * another errno, or ENOENT is not defined, a name that cannot be
    * opened counts as free, as before.  A name taken between this check
    * and the move is still safe where rename() will not replace, which is
    * why this path is taken at all. */
   char old_path[HS_PATH_MAX + 32];
   unsigned tries;
   FILE *probe;

   if (rename(json_tmp, json_path) == 0)
      return 1;
   for (tries = 0; tries < 16; tries++)
   {
      sprintf(old_path, "%s.%u.old", json_path, tries);
      errno = 0;
      if (rename(old_path, old_path) == 0)
         continue;
#ifdef ENOENT
      if (errno == ENOENT)
         break;
#endif
      probe = fopen(old_path, "rb");
      if (!probe)
         break;
      fclose(probe);
   }
   if (tries == 16)
      return 0;
   if (rename(json_path, old_path) != 0)
      return 0;
   if (rename(json_tmp, json_path) != 0)
   {
      rename(old_path, json_path);
      return 0;
   }
   remove(old_path);
   return 1;
#endif
}

static int hs_write_json(int final)
{
   FILE *fp;
   int p, r, failed;

   fp = hs_open_tmp();
   if (!fp)
      return 0;
   fprintf(fp, "{\"schema_version\":1,\"window\":{\"index\":%lu,"
               "\"first_frame\":%lu,\"last_frame\":%lu,\"frames\":%lu,"
               "\"final\":%s},\"top_n\":%lu,\n\"processors\":{",
           (unsigned long)win_index, (unsigned long)win_first,
           (unsigned long)(win_first + win_frames - 1u),
           (unsigned long)win_frames, final ? "true" : "false",
           (unsigned long)top_n);
   for (p = 0; p < HOTSPOT_PROC_COUNT; p++)
   {
      const struct hs_table *t = &tables[p];
      struct hs_summary s;

      hs_summarise(p, &s);
      fprintf(fp, "%s\n\"%s\":{\"instructions\":%.0f,\"stall_ticks\":%.0f,"
                  "\"distinct_pcs\":%lu,\"untracked\":%.0f,"
                  "\"untracked_stall_ticks\":%.0f,\"regions\":{",
              p ? "," : "", hs_proc_key[p], (double)t->total,
              (double)t->stall_total, (unsigned long)s.distinct,
              (double)t->untracked, (double)t->untracked_stall);
      for (r = 0; r < HS_REG_COUNT; r++)
         fprintf(fp, "%s\"%s\":%.0f", r ? "," : "", hs_region_names[r],
                 (double)s.region[r]);
      fprintf(fp, "},\n \"top\":");
      hs_write_entries(fp, s.top, s.n_top, t);
      fprintf(fp, ",\n \"top_stalls\":");
      hs_write_entries(fp, s.top_stall, s.n_stall, t);
      fputc('}', fp);
   }
   fprintf(fp, "}}\n");
   failed = ferror(fp);
   if (fclose(fp) != 0)
      failed = 1;
   if (failed)
   {
      remove(json_tmp);
      return 0;
   }
   /* Replace the previous report in one step, so a reader polling the
    * file never sees half of one. */
   if (!hs_install_tmp())
   {
      remove(json_tmp);
      return 0;
   }
   return 1;
}

static void hs_log_window(void)
{
   /* Each entry is at most ~32 chars; HS_LOG_TOP of them plus a prefix
    * fits easily. */
   char line[640];
   char *q;
   int p;
   uint32_t i, n;

   sprintf(line, "[hotspot] frames %lu-%lu: 68K %.0f instr, GPU %.0f, DSP %.0f",
           (unsigned long)win_first,
           (unsigned long)(win_first + win_frames - 1u),
           (double)tables[HOTSPOT_M68K].total,
           (double)tables[HOTSPOT_GPU].total,
           (double)tables[HOTSPOT_DSP].total);
   out_log(line);
   for (p = 0; p < HOTSPOT_PROC_COUNT; p++)
   {
      const struct hs_table *t = &tables[p];
      struct hs_summary s;

      if (!t->total)
         continue;
      hs_summarise(p, &s);
      q = line + sprintf(line, "[hotspot] %s top:", hs_proc_label[p]);
      n = s.n_top < HS_LOG_TOP ? s.n_top : HS_LOG_TOP;
      for (i = 0; i < n; i++)
         q += sprintf(q, "%s %06lX %s %.1f%%", i ? "," : "",
                      (unsigned long)s.top[i].pc,
                      hs_region_names[hs_region(s.top[i].pc)],
                      hs_pct(s.top[i].count, t->total));
      out_log(line);
      if (!t->stall_total)
         continue;
      q = line + sprintf(line, "[hotspot] %s stalls (%.0f ticks):",
                         hs_proc_label[p], (double)t->stall_total);
      n = s.n_stall < HS_LOG_TOP ? s.n_stall : HS_LOG_TOP;
      for (i = 0; i < n; i++)
         q += sprintf(q, "%s %06lX %.1f%%", i ? "," : "",
                      (unsigned long)s.top_stall[i].pc,
                      hs_pct(s.top_stall[i].stall, t->stall_total));
      out_log(line);
   }
}

static void hs_report(int final)
{
   if (!win_frames)
      return;
   win_index++;
   if ((out_mask & HOTSPOT_OUT_LOG) && out_log)
      hs_log_window();
   if (out_mask & HOTSPOT_OUT_JSON)
   {
      if (!hs_write_json(final))
      {
         out_mask &= ~HOTSPOT_OUT_JSON;
         if (out_log)
            out_log("[hotspot] could not write the hot-spot file; "
                    "JSON output is off until the option changes");
      }
   }
}

void hotspot_end_frame(void)
{
   frame_no++;
   if (!hotspotActive)
   {
      /* Still in the skipped frames: start counting with the next. */
      if (frame_no >= skip_frames)
      {
         hotspotActive = 1;
         win_first = frame_no + 1u;
         win_frames = 0;
      }
      return;
   }
   win_frames++;
   if (win_frames >= win_period)
   {
      hs_report(0);
      hs_clear_tables();
      win_first = frame_no + 1u;
      win_frames = 0;
   }
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */

void hotspot_shutdown(void)
{
   req_valid = 0;
   if (!hotspotEnabled)
      return;
   if (hotspotActive)
      hs_report(1);
   hotspotActive = 0;
   hotspotEnabled = 0;
   hs_free_tables();
   out_mask = 0;
   out_log = NULL;
}

static int hs_same_request(const struct HotspotConfig *c, const char *path)
{
   return req_valid && c->out_mask == req.out_mask && c->frames == req.frames
          && c->skip == req.skip && c->top_n == req.top_n
          && (!(c->out_mask & HOTSPOT_OUT_JSON) || strcmp(path, req_path) == 0);
}

int hotspot_configure(const struct HotspotConfig *cfg, hotspot_log_t log_fn)
{
   struct HotspotConfig c;
   const char *path;

   if (!cfg)
   {
      hotspot_shutdown();
      return 0;
   }
   c = *cfg;
   path = c.json_path ? c.json_path : "";
   if ((c.out_mask & HOTSPOT_OUT_JSON)
       && (!path[0] || strlen(path) >= HS_PATH_MAX))
      c.out_mask &= ~HOTSPOT_OUT_JSON;
   if (c.out_mask == 0)
   {
      hotspot_shutdown();
      return 0;
   }
   if (hs_same_request(&c, path))
   {
      if (hotspotEnabled)
         out_log = log_fn;
      return hotspotEnabled;
   }

   hotspot_shutdown();
   req_valid = 1;
   req = c;
   req_path[0] = '\0';
   if (c.out_mask & HOTSPOT_OUT_JSON)
      snprintf(req_path, sizeof(req_path), "%s", path);
   req.json_path = req_path;

   if (!hs_alloc_tables())
   {
      /* Not remembered: the same request may find the memory later. */
      req_valid = 0;
      if (log_fn)
         log_fn("[hotspot] out of memory: hot-spot profiler is off");
      return 0;
   }
   out_log = log_fn;
   out_mask = c.out_mask;
   json_path[0] = '\0';
   if (out_mask & HOTSPOT_OUT_JSON)
      snprintf(json_path, sizeof(json_path), "%s", path);
   win_period = c.frames ? c.frames : HOTSPOT_DEFAULT_FRAMES;
   skip_frames = c.skip;
   top_n = c.top_n ? c.top_n : HOTSPOT_DEFAULT_TOP;
   if (top_n > HOTSPOT_MAX_TOP)
      top_n = HOTSPOT_MAX_TOP;
   frame_no = 0;
   win_index = 0;
   win_frames = 0;
   win_first = 1;
   hotspotEnabled = 1;
   hotspotActive = (skip_frames == 0);
   return 1;
}
