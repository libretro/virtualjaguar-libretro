/*
 * instr_trace.c -- per-instruction GPU/DSP trace with the stall "gap"
 * (issue #1323).  See instr_trace.h for the design and
 * docs/instruction-trace.md for the columns.
 *
 * C89-clean.
 */
/* lstat() is POSIX, not ISO C: ask for it under a strict -std. */
#if defined(__unix__) && defined(__STRICT_ANSI__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 600
#endif
#include "instr_trace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../debug/gdbdisasm.h"

#if defined(__unix__) || defined(__APPLE__)
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#define ITRACE_HAVE_POSIX_STAT 1
#elif defined(_WIN32)
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <io.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define ITRACE_HAVE_WIN32_STAT 1
#endif

/* The pipeline model's stall counters (gpu.c, dsp.c).  Monotonic since
 * the processor's last reset; the trace reads their change across each
 * instruction, so it reuses the model's classification rather than
 * repeating it. */
extern uint64_t gpu_pipe_stall_score;
extern uint64_t gpu_pipe_stall_score_ext;
extern uint64_t gpu_pipe_stall_raw;
extern uint64_t gpu_pipe_stall_port;
extern uint64_t gpu_pipe_stall_flags;
extern uint64_t gpu_pipe_stall_extra;
extern uint64_t dsp_pipe_stall_score;
extern uint64_t dsp_pipe_stall_score_ext;
extern uint64_t dsp_pipe_stall_raw;
extern uint64_t dsp_pipe_stall_port;
extern uint64_t dsp_pipe_stall_flags;
extern uint64_t dsp_pipe_stall_extra;

/* TOM's register file: VC (the halfline counter) is at $F00006. */
extern uint8_t tomRam8[];

int instrTraceGPU = 0;
int instrTraceDSP = 0;

/* Counter order, and the order of the reason parts after them. */
enum
{
   K_SCORE = 0, K_SCORE_EXT, K_RAW, K_PORT, K_FLAGS, K_EXTRA, K__N
};

enum
{
   P_SCORE = 0, P_RAW, P_PORT, P_FLAGS, P_EXTRA, P_MEM, P_BRANCH, P_OTHER,
   P__N
};

static const char *const part_names[P__N] =
{
   "score", "raw", "port", "flags", "extra", "mem", "branch", "other"
};

static uint64_t *const it_ctr[ITRACE_CPU_COUNT][K__N] =
{
   { &gpu_pipe_stall_score, &gpu_pipe_stall_score_ext, &gpu_pipe_stall_raw,
     &gpu_pipe_stall_port, &gpu_pipe_stall_flags, &gpu_pipe_stall_extra },
   { &dsp_pipe_stall_score, &dsp_pipe_stall_score_ext, &dsp_pipe_stall_raw,
     &dsp_pipe_stall_port, &dsp_pipe_stall_flags, &dsp_pipe_stall_extra }
};

typedef struct
{
   uint64_t clock;          /* processor cycles before this instruction */
   uint32_t frame;
   uint32_t pc;
   uint32_t next_pc;
   uint32_t rn;
   uint32_t imm;            /* movei's immediate, for the disassembly */
   uint32_t base;
   uint32_t wait;
   uint32_t part[P__N];
   uint16_t vc;
   uint16_t opcode;
   uint8_t  cpu;
} itrace_rec;

/* Records held before they are formatted and written: bounds memory
 * whatever the window. */
#define ITRACE_BUF_RECORDS 4096u

static itrace_rec        *it_buf;
static unsigned           it_n;
static FILE              *it_file;
static instr_trace_log_t  it_log;
static int                it_configured;   /* a configuration is held  */
static int                it_done;         /* its window is over       */
static int                it_cap_logged;
static int                it_write_failed; /* a write, flush or close failed */
static int                it_status;       /* ITRACE_STATUS_*, kept across
                                            * it_stop for instr_trace_status */
static unsigned           it_mask;
static char               it_path[ITRACE_PATH_MAX];
/* Where the rows go until the file is complete (it_path + ".part"),
 * or it_path itself when it_direct is set. */
static char               it_part[ITRACE_PATH_MAX + sizeof(ITRACE_PART_SUFFIX)];
static int                it_direct;       /* writing in place: no rename */
static int                it_plain_only;   /* instr_trace_set_plain_only  */
static int                it_cfg_plain;    /* it_plain_only when configured */
static uint32_t           it_start_arg;    /* as given (0 = next)      */
static uint32_t           it_start;        /* resolved first frame     */
static uint32_t           it_count;
static uint32_t           it_max;
static uint32_t           it_frame;
static uint64_t           it_rows;         /* recorded and handed to it_flush */
static uint64_t           it_written;      /* in the file: flushed without error */
static uint64_t           it_dropped;
static uint64_t           it_cpu_rows[ITRACE_CPU_COUNT];
static uint64_t           it_clock[ITRACE_CPU_COUNT];
static uint64_t           it_last[ITRACE_CPU_COUNT][K__N];
static int                it_cpu_armed[ITRACE_CPU_COUNT];

/* Log lines are built in this buffer by each caller (no varargs). */
static char it_line[2 * ITRACE_PATH_MAX + 512];

static void it_emit(void)
{
   if (it_log)
      it_log(it_line);
}

static const char *mask_name(unsigned mask)
{
   if (mask == (ITRACE_MASK_GPU | ITRACE_MASK_DSP))
      return "GPU+DSP";
   return (mask & ITRACE_MASK_GPU) ? "GPU" : "DSP";
}

/* Decimal text of a 64-bit count, exact on every host: C89 has no %llu,
 * and `unsigned long` is 32-bit under Windows, so a cast to it would wrap
 * a long trace's clock.  buf holds at least ITRACE_U64_CHARS bytes. */
#define ITRACE_U64_CHARS 21
static const char *u64_dec(uint64_t v, char *buf)
{
   char rev[ITRACE_U64_CHARS - 1]; /* 2^64 - 1 has 20 digits */
   int n = 0, i;

   do
   {
      rev[n++] = (char)('0' + (int)(v % 10u));
      v /= 10u;
   } while (v);
   for (i = 0; i < n; i++)
      buf[i] = rev[n - 1 - i];
   buf[n] = '\0';
   return buf;
}

/* Disassembly without the "$addr: word  " prefix the shared
 * disassembler puts in front, with runs of spaces folded to one. */
static void disasm(const itrace_rec *r, char *out, size_t max)
{
   char tmp[96];
   const char *s;
   size_t n = 0;
   int prev_space = 0;

   GDBDisasmOne(r->cpu == ITRACE_CPU_GPU ? GDBDisasmGPUMnemonics
                                         : GDBDisasmDSPMnemonics,
                 (unsigned)(r->pc & 0xFFFFFF), r->opcode,
                 (unsigned short)(r->imm & 0xFFFF),
                 (unsigned short)(r->imm >> 16), tmp, (int)sizeof(tmp) - 1);
   tmp[sizeof(tmp) - 1] = '\0';
   s = strstr(tmp, ": ");
   s = s ? s + 2 : tmp;
   while (*s && *s != ' ')          /* the instruction word */
      s++;
   while (*s == ' ')
      s++;
   for (; *s && n + 1 < max; s++)
   {
      if (*s == ' ' && prev_space)
         continue;
      prev_space = (*s == ' ');
      out[n++] = *s;
   }
   while (n > 0 && out[n - 1] == ' ')
      n--;
   out[n] = '\0';
}

static void it_disarm(void);

/* Nonzero when the path exists and is not a plain file (a device such as
 * /dev/null, a FIFO, a symlink, a directory): such a path is written in
 * place, as given, and never removed or renamed over. */
static int it_path_is_special(const char *path)
{
#if defined(ITRACE_HAVE_POSIX_STAT)
   struct stat st;
   if (lstat(path, &st) != 0)
      return 0;
   return !S_ISREG(st.st_mode);
#elif defined(ITRACE_HAVE_WIN32_STAT)
   struct _stat st;
   DWORD attr = GetFileAttributesA(path);
   /* _stat() follows a link to its target: ask about the entry itself,
    * so a link is written through, as on POSIX, not replaced. */
   if (attr != INVALID_FILE_ATTRIBUTES
       && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
      return 1;
   if (_stat(path, &st) != 0)
      return 0;
   return !(st.st_mode & _S_IFREG);
#else
   (void)path;
   return 0;
#endif
}

/* Create the partial file new, never open it through what is already at
 * its name: an entry left there (an earlier partial trace, or a link
 * someone placed) is unlinked first -- which removes a link, not its
 * target -- and O_EXCL then refuses anything at the name, a link or a
 * dangling link included, so the trace can never truncate a file outside
 * the path it was given. */
static FILE *it_open_part(const char *part)
{
#if defined(ITRACE_HAVE_POSIX_STAT)
   FILE *f;
   int fd;
   (void)unlink(part);
   fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0666);
   if (fd < 0)
      return NULL;
   f = fdopen(fd, "w");
   if (!f)
      close(fd);
   return f;
#elif defined(ITRACE_HAVE_WIN32_STAT)
   FILE *f;
   int fd;
   (void)_unlink(part);
   fd = _open(part, _O_WRONLY | _O_CREAT | _O_EXCL | _O_TEXT,
              _S_IREAD | _S_IWRITE);
   if (fd < 0)
      return NULL;
   f = _fdopen(fd, "w");
   if (!f)
      _close(fd);
   return f;
#else
   return fopen(part, "w");
#endif
}

/* Format and write the buffered records.  Once a write has failed the
 * file is not written to again: its content past the last good flush is
 * unknown, so those rows, and every row after them, are recorded but not
 * counted as written, and the processors are disarmed at once. */
static void it_flush(void)
{
   unsigned i, k;
   char text[96], reason[64], clk[ITRACE_U64_CHARS], cyc[ITRACE_U64_CHARS];

   if (it_file && !it_write_failed)
   {
      for (i = 0; i < it_n; i++)
      {
         const itrace_rec *r = &it_buf[i];
         size_t rl = 0;

         disasm(r, text, sizeof(text));
         reason[0] = '\0';
         for (k = 0; k < P__N; k++)
         {
            if (!r->part[k])
               continue;
            rl += (size_t)snprintf(reason + rl, sizeof(reason) - rl, "%s%s",
                                   rl ? "+" : "", part_names[k]);
            if (rl >= sizeof(reason))
               rl = sizeof(reason) - 1;
         }
         fprintf(it_file,
                 "%s,%lu,%u,%s,%06lX,%04X,\"%s\",%06lX,%08lX,%s,%lu,%lu,%s",
                 r->cpu == ITRACE_CPU_GPU ? "gpu" : "dsp",
                 (unsigned long)r->frame, (unsigned)r->vc,
                 u64_dec(r->clock, clk), (unsigned long)r->pc,
                 (unsigned)r->opcode, text, (unsigned long)r->next_pc,
                 (unsigned long)r->rn,
                 u64_dec((uint64_t)r->base + r->wait, cyc),
                 (unsigned long)r->base, (unsigned long)r->wait,
                 reason[0] ? reason : "-");
         for (k = 0; k < P__N; k++)
            fprintf(it_file, ",%lu", (unsigned long)r->part[k]);
         fputc('\n', it_file);
      }
      /* The stream's error flag catches any failed write above. */
      if (fflush(it_file) != 0 || ferror(it_file))
         it_write_failed = 1;
      else
         it_written += it_n;
   }
   it_rows += it_n;
   it_n = 0;
   if (it_write_failed)
      it_disarm();
}

static void it_disarm(void)
{
   instrTraceGPU = 0;
   instrTraceDSP = 0;
   it_cpu_armed[ITRACE_CPU_GPU] = 0;
   it_cpu_armed[ITRACE_CPU_DSP] = 0;
}

/* Close the file and report.  The configuration is kept, so an
 * unchanged option does not restart a finished window.  cut_short: the
 * trace is being stopped before its window ended (option changed, game
 * unloaded), so it is not a whole trace and does not take the path. */
static void it_finish(int cut_short)
{
   char n_rows[ITRACE_U64_CHARS], n_gpu[ITRACE_U64_CHARS];
   char n_dsp[ITRACE_U64_CHARS], n_written[ITRACE_U64_CHARS];
   char n_dropped[ITRACE_U64_CHARS];

   it_disarm();
   if (!it_file)
      return;
   it_flush();
   if (fclose(it_file) != 0)
      it_write_failed = 1;
   it_file = NULL;
   /* Only a whole trace takes the name the caller asked for.  remove()
    * first: rename() does not replace an existing file on Windows. */
   if (!it_write_failed && !cut_short && !it_direct)
   {
      remove(it_path);
      if (rename(it_part, it_path) != 0)
         it_write_failed = 1;
   }
   it_status = it_write_failed ? ITRACE_STATUS_FAILED
             : cut_short       ? ITRACE_STATUS_STOPPED
                               : ITRACE_STATUS_COMPLETE;
   if (it_write_failed)
      snprintf(it_line, sizeof(it_line),
               "[itrace] writing %s failed: the trace is incomplete "
               "(%s instructions recorded, GPU %s, DSP %s; %s known "
               "written, to %s)", it_path, u64_dec(it_rows, n_rows),
               u64_dec(it_cpu_rows[ITRACE_CPU_GPU], n_gpu),
               u64_dec(it_cpu_rows[ITRACE_CPU_DSP], n_dsp),
               u64_dec(it_written, n_written), it_part);
   else if (cut_short)
      snprintf(it_line, sizeof(it_line),
               "[itrace] trace to %s stopped before its window ended "
               "(frames %lu-%lu, stopped at frame %lu): the trace is "
               "incomplete (%s instructions recorded, GPU %s, DSP %s; "
               "left at %s)", it_path, (unsigned long)it_start,
               (unsigned long)(it_start + it_count - 1),
               (unsigned long)it_frame, u64_dec(it_rows, n_rows),
               u64_dec(it_cpu_rows[ITRACE_CPU_GPU], n_gpu),
               u64_dec(it_cpu_rows[ITRACE_CPU_DSP], n_dsp), it_part);
   else
      snprintf(it_line, sizeof(it_line),
               "[itrace] wrote %s instructions (GPU %s, DSP %s) to %s",
               u64_dec(it_rows, n_rows),
               u64_dec(it_cpu_rows[ITRACE_CPU_GPU], n_gpu),
               u64_dec(it_cpu_rows[ITRACE_CPU_DSP], n_dsp), it_path);
   it_emit();
   if (it_rows >= it_max && !it_cap_logged)
   {
      /* Filled by the last instruction of a frame: no record call
       * dropped anything, so none logged it. */
      it_cap_logged = 1;
      snprintf(it_line, sizeof(it_line),
               "[itrace] row cap %lu reached in frame %lu; the rest of "
               "the window is not recorded", (unsigned long)it_max,
               (unsigned long)it_frame);
      it_emit();
   }
   if (it_dropped)
   {
      /* Only the slice that hit the cap reaches the hook after it (the
       * loops stop calling at their next slice): a lower bound. */
      snprintf(it_line, sizeof(it_line),
               "[itrace] row cap %lu reached: at least %s more "
               "instructions in the window were not recorded",
               (unsigned long)it_max, u64_dec(it_dropped, n_dropped));
      it_emit();
   }
}

static void it_stop(void)
{
   /* A file still open here is mid-window: instr_trace_frame_begin/end
    * close it, and set it_done, when the window ends. */
   it_finish(1);
   free(it_buf);
   it_buf = NULL;
   it_n = 0;
   it_configured = 0;
   it_done = 0;
}

int instr_trace_configure(unsigned cpu_mask, const char *path,
                          uint32_t start_frame, uint32_t frames,
                          uint32_t max_rows, instr_trace_log_t log_fn)
{
   it_log = log_fn;
   if (!path)
      path = "";
   cpu_mask &= ITRACE_MASK_GPU | ITRACE_MASK_DSP;
   if (frames == 0)
      frames = 1;
   if (max_rows == 0)
      max_rows = ITRACE_DEFAULT_MAX_ROWS;
   if (!cpu_mask || !path[0] || strlen(path) >= sizeof(it_path))
   {
      it_stop();
      if (cpu_mask && path[0])
         it_status = ITRACE_STATUS_FAILED;
      return path[0] == '\0' || cpu_mask == 0;
   }
   if (it_configured && cpu_mask == it_mask && !strcmp(path, it_path)
       && start_frame == it_start_arg && frames == it_count
       && max_rows == it_max && it_plain_only == it_cfg_plain)
      return 1;

   it_stop();
   it_direct = it_path_is_special(path);
   if (it_direct && it_plain_only)
   {
      /* Not opened at all: a link here may have been swapped in after
       * the caller checked the path. */
      it_status = ITRACE_STATUS_FAILED;
      snprintf(it_line, sizeof(it_line),
               "[itrace] %s is not a plain file: the instruction trace "
               "is not recorded", path);
      it_emit();
      return 0;
   }
   snprintf(it_part, sizeof(it_part), "%s%s", path,
            it_direct ? "" : ITRACE_PART_SUFFIX);
   it_buf = (itrace_rec *)malloc(ITRACE_BUF_RECORDS * sizeof(itrace_rec));
   /* A special path is opened as given; a plain one through a new
    * partial file, renamed over the path once the trace is whole. */
   it_file = !it_buf ? NULL
           : it_direct ? fopen(it_part, "w") : it_open_part(it_part);
   /* The header goes out at once, so a destination that takes no data
    * (a full disk) is refused here, like one that cannot be opened. */
   if (it_file
       && (fputs("cpu,frame,vc,clock,pc,opcode,disasm,next_pc,rn,cycles,base,"
                 "wait,reason,score,raw,port,flags,extra,mem,branch,other\n",
                 it_file) == EOF
           || fflush(it_file) != 0))
   {
      fclose(it_file);
      it_file = NULL;
      if (!it_direct)
         remove(it_part);
   }
   if (!it_file)
   {
      free(it_buf);
      it_buf = NULL;
      it_status = ITRACE_STATUS_FAILED;
      snprintf(it_line, sizeof(it_line),
               "[itrace] cannot write the instruction trace to %s", path);
      it_emit();
      return 0;
   }
   snprintf(it_path, sizeof(it_path), "%s", path);
   /* The trace replaces the file: an earlier one must not be mistaken
    * for this one if this one never completes. */
   if (!it_direct)
      remove(it_path);
   it_status    = ITRACE_STATUS_RECORDING;
   it_mask      = cpu_mask;
   it_start_arg = start_frame;
   it_start     = start_frame ? start_frame : it_frame + 1;
   it_count     = frames;
   it_max       = max_rows;
   it_rows      = 0;
   it_written   = 0;
   it_dropped   = 0;
   it_cap_logged = 0;
   it_write_failed = 0;
   it_cpu_rows[ITRACE_CPU_GPU] = 0;
   it_cpu_rows[ITRACE_CPU_DSP] = 0;
   it_configured = 1;
   it_cfg_plain  = it_plain_only;
   it_done       = 0;
   snprintf(it_line, sizeof(it_line),
            "[itrace] recording %s instructions, frames %lu-%lu, to %s",
            mask_name(cpu_mask), (unsigned long)it_start,
            (unsigned long)(it_start + frames - 1), it_path);
   it_emit();
   return 1;
}

static void it_arm(unsigned cpu)
{
   unsigned k;

   if (it_cpu_armed[cpu])
      return;
   for (k = 0; k < K__N; k++)
      it_last[cpu][k] = *it_ctr[cpu][k];
   it_clock[cpu] = 0;
   it_cpu_armed[cpu] = 1;
}

void instr_trace_frame_begin(void)
{
   it_frame++;
   if (!it_configured || it_done)
      return;
   if (it_frame < it_start)
      return;
   if (it_frame - it_start >= it_count)
   {
      it_finish(0);
      it_done = 1;
      return;
   }
   if (it_rows + it_n >= it_max)
      return;
   if (it_mask & ITRACE_MASK_GPU)
   {
      it_arm(ITRACE_CPU_GPU);
      instrTraceGPU = 1;
   }
   if (it_mask & ITRACE_MASK_DSP)
   {
      it_arm(ITRACE_CPU_DSP);
      instrTraceDSP = 1;
   }
}

void instr_trace_frame_end(void)
{
   if (!it_configured || it_done)
      return;
   if (it_n)
      it_flush();
   /* The window is over, the row cap is full, or the file stopped
    * taking data: close the file and report now, not when the window
    * would have ended, and stop paying for records nobody can keep. */
   if ((it_frame >= it_start && it_frame - it_start + 1 >= it_count)
       || it_rows >= it_max || it_write_failed)
   {
      it_finish(0);
      it_done = 1;
   }
}

uint32_t instr_trace_frame(void)
{
   return it_frame;
}

void instr_trace_set_plain_only(int on)
{
   it_plain_only = on ? 1 : 0;
}

void instr_trace_shutdown(void)
{
   it_stop();
   it_frame = 0;
   it_plain_only = 0;
}

void instr_trace_record(unsigned cpu, uint32_t pc, uint32_t next_pc,
                        uint16_t opcode, uint32_t rn, uint32_t imm,
                        uint32_t base, uint32_t bus, uint32_t bus_charged,
                        uint32_t core)
{
   itrace_rec *r;
   uint32_t d[K__N], wait, known, ext_wall, ext, score;
   unsigned k;

   if (cpu >= ITRACE_CPU_COUNT || !it_cpu_armed[cpu] || !it_buf)
      return;
   if (it_rows + it_n >= it_max)
   {
      it_dropped++;
      if (!it_cap_logged)
      {
         it_cap_logged = 1;
         snprintf(it_line, sizeof(it_line),
                  "[itrace] row cap %lu reached in frame %lu; the rest of "
                  "the window is not recorded", (unsigned long)it_max,
                  (unsigned long)it_frame);
         it_emit();
      }
      /* Nothing more fits: stop the exec loops calling at the next
       * slice.  it_dropped then counts only this slice's remainder, so
       * it_finish logs it as a lower bound. */
      instrTraceGPU = 0;
      instrTraceDSP = 0;
      return;
   }
   if (it_n >= ITRACE_BUF_RECORDS)
      it_flush();

   /* What the pipeline model's counters moved by across this
    * instruction.  A processor reset zeroes them: count from zero. */
   for (k = 0; k < K__N; k++)
   {
      uint64_t now = *it_ctr[cpu][k];
      uint64_t was = it_last[cpu][k];
      d[k] = (uint32_t)(now >= was ? now - was : now);
      it_last[cpu][k] = now;
   }

   r = &it_buf[it_n++];
   r->clock   = it_clock[cpu];
   r->frame   = it_frame;
   r->pc      = pc;
   r->next_pc = next_pc;
   r->rn      = rn;
   r->imm     = imm;
   r->opcode  = opcode;
   r->cpu     = (uint8_t)cpu;
   r->vc      = (uint16_t)(((unsigned)tomRam8[0x06] << 8) | tomRam8[0x07]);
   r->base    = base;
   /* What the exec loop charged: the wall-time stall in the processor's
    * cycles, plus the core stall. */
   wait       = bus_charged + core;
   r->wait    = wait;
   /* The wall-time stall is external bus/memory, plus a score-board
    * wait on an external load's data, which the model charges there and
    * counts in `score` too (ext_wall of it).  At a non-stock RISC clock
    * scale the loop charged bus_charged for the bus cycles: split that
    * in the same proportion, so score and mem are in charged cycles like
    * every other column and still add up to the wait. */
   ext_wall = bus < d[K_SCORE_EXT] ? bus : d[K_SCORE_EXT];
   if (bus_charged == bus)
      ext = ext_wall;
   else if (bus)
      ext = (uint32_t)(((uint64_t)ext_wall * bus_charged + bus / 2u) / bus);
   else
      ext = 0;
   score = d[K_SCORE] >= ext_wall ? d[K_SCORE] - ext_wall + ext : ext;
   r->part[P_SCORE] = score;
   r->part[P_RAW]   = d[K_RAW];
   r->part[P_PORT]  = d[K_PORT];
   r->part[P_FLAGS] = d[K_FLAGS];
   r->part[P_EXTRA] = d[K_EXTRA];
   r->part[P_MEM]   = bus_charged - ext;
   known = score + d[K_RAW] + d[K_PORT] + d[K_FLAGS] + d[K_EXTRA]
         + r->part[P_MEM];
   /* Everything else the model charged.  On a jump/jr that is the
    * taken branch's delay-slot instruction and pipeline refill (the
    * delay slot runs inside the branch, so it has no row of its own);
    * elsewhere the local-RAM load engine being busy, and the like. */
   r->part[P_BRANCH] = 0;
   r->part[P_OTHER]  = wait > known ? wait - known : 0;
   if ((opcode >> 10) == 52 || (opcode >> 10) == 53)
   {
      r->part[P_BRANCH] = r->part[P_OTHER];
      r->part[P_OTHER]  = 0;
   }
   it_clock[cpu] += (uint64_t)base + wait;
   it_cpu_rows[cpu]++;
}

unsigned instr_trace_parse_cpu(const char *s)
{
   if (!s)
      return 0;
   if (!strcmp(s, "gpu"))
      return ITRACE_MASK_GPU;
   if (!strcmp(s, "dsp"))
      return ITRACE_MASK_DSP;
   if (!strcmp(s, "both"))
      return ITRACE_MASK_GPU | ITRACE_MASK_DSP;
   return 0;
}

static int parse_u32(const char *s, size_t len, uint32_t *out)
{
   uint32_t v = 0;
   size_t i;

   if (len == 0 || len > 9)
      return 0;
   for (i = 0; i < len; i++)
   {
      if (s[i] < '0' || s[i] > '9')
         return 0;
      v = v * 10u + (uint32_t)(s[i] - '0');
   }
   *out = v;
   return 1;
}

int instr_trace_parse_window(const char *s, uint32_t *start, uint32_t *count)
{
   const char *colon;
   uint32_t a = 0, b = 0;

   if (!s)
      return 0;
   colon = strchr(s, ':');
   if (colon)
   {
      if (!parse_u32(s, (size_t)(colon - s), &a)
          || !parse_u32(colon + 1, strlen(colon + 1), &b))
         return 0;
   }
   else if (!parse_u32(s, strlen(s), &b))
      return 0;
   if (b == 0)
      return 0;
   *start = a;
   *count = b;
   return 1;
}

uint64_t instr_trace_rows(void)
{
   return it_rows + it_n;
}

uint64_t instr_trace_rows_written(void)
{
   return it_written;
}

uint64_t instr_trace_dropped(void)
{
   return it_dropped;
}

int instr_trace_status(void)
{
   return it_status;
}
