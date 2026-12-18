/* test_instr_trace.c -- unit test for the instruction trace module
 * (src/core/instr_trace.c, issue #1323), without the core.
 *
 * Build (make test does this):
 *   cc -O2 -Wall -std=c99 -I. -Isrc -Isrc/core -Ilibretro-common/include \
 *      -o test/test_instr_trace test/test_instr_trace.c src/core/instr_trace.c
 *
 * The module reads the GPU/DSP pipeline model's stall counters and TOM's
 * VC register, so this file defines them and plays the exec loop: it
 * moves the counters the way gpu.c/dsp.c do for an instruction, calls
 * instr_trace_record(), and checks the CSV row that comes out.
 *
 * Covers: the window (start frame, length, nothing before or after),
 * each reason column (score, raw, port, flags, extra, mem, branch,
 * other) and that the parts add up to the wait, the external-load split
 * between score and mem, the wall-time stall as the loop charged it at a
 * non-stock RISC clock scale, a counter reset mid-window, the disassembly
 * (movei shows its immediate, not a late-written Rn), the row cap (also
 * filled exactly by a frame's last instruction), clock and cycles values
 * past 2^32 printed whole, an idempotent reconfigure, the
 * option/env parsers, an unwritable path, a link planted at path.part
 * (never written through), plain-only mode refusing a link at the path
 * itself (instr_trace_set_plain_only, vjbench), and a destination that stops
 * taking data (the trace stops, reports itself incomplete, counts no row
 * of the failed flush as written, and leaves no file at the path, only
 * path.part; a complete trace is renamed to the path), and a trace cut
 * short by unloading or turning the option off mid-window (status
 * stopped, logged as incomplete, rows left at path.part, nothing at the
 * path).
 *
 * The real hooks in gpu.c/dsp.c are covered by test_instr_trace_core.c.
 */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 600   /* getrlimit, SIGXFSZ under -std=c99 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../src/core/instr_trace.h"

/* What instr_trace.c expects from gpu.c, dsp.c and tom.c. */
uint64_t gpu_pipe_stall_score, gpu_pipe_stall_score_ext, gpu_pipe_stall_raw,
         gpu_pipe_stall_port, gpu_pipe_stall_flags, gpu_pipe_stall_extra;
uint64_t dsp_pipe_stall_score, dsp_pipe_stall_score_ext, dsp_pipe_stall_raw,
         dsp_pipe_stall_port, dsp_pipe_stall_flags, dsp_pipe_stall_extra;
uint8_t tomRam8[0x4000];

static int passes, fails;
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; \
   printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char logbuf[8192];
static void log_line(const char *line)
{
   strncat(logbuf, line, sizeof(logbuf) - strlen(logbuf) - 2);
   strcat(logbuf, "\n");
}

#define OP(opc, r1, r2) ((uint16_t)(((opc) << 10) | ((r1) << 5) | (r2)))

/* ---- reading the CSV back ------------------------------------------- */
#define MAX_ROWS 64
#define NCOL 21
static char rows[MAX_ROWS][NCOL][64];
static int  nrows;
static char header[1024];

static const char *const COLS[NCOL] = {
   "cpu", "frame", "vc", "clock", "pc", "opcode", "disasm", "next_pc", "rn",
   "cycles", "base", "wait", "reason", "score", "raw", "port", "flags",
   "extra", "mem", "branch", "other"
};

static int col(const char *name)
{
   int i;
   for (i = 0; i < NCOL; i++)
      if (!strcmp(COLS[i], name))
         return i;
   return -1;
}

static const char *cell(int row, const char *name) { return rows[row][col(name)]; }
static long num(int row, const char *name) { return strtol(cell(row, name), NULL, 10); }

static int read_csv(const char *path)
{
   FILE *f = fopen(path, "r");
   char line[1024];
   nrows = 0;
   header[0] = '\0';
   if (!f)
      return 0;
   if (fgets(line, sizeof(line), f))
      snprintf(header, sizeof(header), "%s", line);
   while (nrows < MAX_ROWS && fgets(line, sizeof(line), f))
   {
      const char *p = line;
      int c = 0, inq = 0;
      size_t n = 0;
      for (; *p && *p != '\n' && c < NCOL; p++)
      {
         if (*p == '"') { inq = !inq; continue; }
         if (*p == ',' && !inq) { rows[nrows][c][n] = '\0'; c++; n = 0; continue; }
         if (n + 1 < sizeof(rows[0][0]))
            rows[nrows][c][n++] = *p;
      }
      if (c < NCOL)
         rows[nrows][c][n] = '\0';
      CHECK(c == NCOL - 1, "row %d has %d columns", nrows, c + 1);
      nrows++;
   }
   fclose(f);
   return 1;
}

/* One instruction as the exec loop reports it, after moving the
 * counters the way the pipeline model would. */
typedef struct
{
   uint16_t op;
   uint32_t rn;
   uint32_t base, bus, core;
   uint32_t score, score_ext, raw, port, flags, extra;
   uint32_t imm;              /* movei's immediate (0 for the rest) */
} instr;

/* bus_charged: the wall-time stall as the exec loop charged it (bus
 * itself at the stock clock scale). */
static void run_gpu_charged(uint32_t pc, const instr *in, uint32_t bus_charged)
{
   gpu_pipe_stall_score     += in->score;
   gpu_pipe_stall_score_ext += in->score_ext;
   gpu_pipe_stall_raw       += in->raw;
   gpu_pipe_stall_port      += in->port;
   gpu_pipe_stall_flags     += in->flags;
   gpu_pipe_stall_extra     += in->extra;
   instr_trace_record(ITRACE_CPU_GPU, pc, pc + 2, in->op, in->rn, in->imm,
                      in->base, in->bus, bus_charged, in->core);
}

static void run_gpu(uint32_t pc, const instr *in)
{
   run_gpu_charged(pc, in, in->bus);
}

static int exists(const char *p)
{
   FILE *f = fopen(p, "r");
   if (!f)
      return 0;
   fclose(f);
   return 1;
}

static void check_sums(void)
{
   int r;
   for (r = 0; r < nrows; r++)
   {
      long parts = num(r, "score") + num(r, "raw") + num(r, "port")
                 + num(r, "flags") + num(r, "extra") + num(r, "mem")
                 + num(r, "branch") + num(r, "other");
      CHECK(num(r, "cycles") == num(r, "base") + num(r, "wait"),
            "row %d: cycles = base + wait", r);
      CHECK(parts == num(r, "wait"), "row %d: parts %ld add up to wait %ld",
            r, parts, num(r, "wait"));
   }
}

int main(void)
{
   const char *path = "/tmp/vj_test_instr_trace.csv";
   const char *part = "/tmp/vj_test_instr_trace.csv.part";
   uint32_t s, c;
   int r;

   printf("=== instruction trace module (issue #1323) ===\n");

   /* ---- parsers ------------------------------------------------------ */
   CHECK(instr_trace_parse_cpu("gpu") == ITRACE_MASK_GPU, "parse gpu");
   CHECK(instr_trace_parse_cpu("dsp") == ITRACE_MASK_DSP, "parse dsp");
   CHECK(instr_trace_parse_cpu("both") == (ITRACE_MASK_GPU | ITRACE_MASK_DSP), "parse both");
   CHECK(instr_trace_parse_cpu("disabled") == 0 && instr_trace_parse_cpu(NULL) == 0,
         "parse off");
   CHECK(instr_trace_parse_window("12:3", &s, &c) && s == 12 && c == 3, "window 12:3");
   CHECK(instr_trace_parse_window("5", &s, &c) && s == 0 && c == 5, "window 5");
   CHECK(!instr_trace_parse_window("5:0", &s, &c), "window count 0 refused");
   CHECK(!instr_trace_parse_window("x:3", &s, &c) && !instr_trace_parse_window("3:", &s, &c)
         && !instr_trace_parse_window("", &s, &c), "window junk refused");

   /* ---- a two-frame window starting at frame 3 ------------------------ */
   instr_trace_shutdown();
   CHECK(instr_trace_status() == ITRACE_STATUS_NONE, "no trace yet");
   {
      FILE *stale = fopen(path, "w");      /* an earlier run's trace */
      if (stale)
      {
         fputs("stale\n", stale);
         fclose(stale);
      }
   }
   CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 3, 2, 0, log_line),
         "configure");
   CHECK(instr_trace_status() == ITRACE_STATUS_RECORDING, "recording");
   CHECK(!exists(path) && exists(part),
         "the earlier file is gone; rows go to path.part while recording");
   CHECK(strstr(logbuf, "recording GPU instructions, frames 3-4") != NULL,
         "start line logged: %s", logbuf);
   instr_trace_frame_begin();                       /* frame 1 */
   CHECK(!instrTraceGPU, "frame 1 is before the window");
   {
      instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0,0,0,0,0,0 };
      run_gpu(0xF03000, &add);                      /* must be ignored */
   }
   instr_trace_frame_end();
   instr_trace_frame_begin();                       /* frame 2 */
   instr_trace_frame_end();
   instr_trace_frame_begin();                       /* frame 3 */
   CHECK(instrTraceGPU && !instrTraceDSP, "frame 3: GPU armed, DSP not");
   tomRam8[6] = 0x00; tomRam8[7] = 0x2A;            /* VC = 42 */
   {
      /*                op                rn          base bus core  sc sce raw port fl ex imm */
      instr add   = { OP(0, 1, 2),        5,          1,   0,  0,    0, 0,  0,  0,  0, 0 };
      instr raw   = { OP(0, 2, 3),        7,          1,   0,  2,    0, 0,  2,  0,  0, 0 };
      instr port  = { OP(4, 5, 6),        0,          1,   0,  1,    0, 0,  0,  1,  0, 0 };
      instr flags = { OP(1, 7, 8),        0,          1,   0,  1,    0, 0,  0,  0,  1, 0 };
      /* load-use on an EXTERNAL load: 5 ticks of score charged as wall
       * time, plus 3 of gateway wait = mem */
      instr sext  = { OP(41, 9, 10),      0,          1,   8,  0,    5, 5,  0,  0,  0, 0 };
      /* DIV quotient (core-time score) on an indexed load (+2 extra) */
      instr score = { OP(43, 1, 11),      0,          1,   0,  6,    4, 0,  0,  0,  0, 2 };
      /* movei whose register an external load's late write-back then
       * replaced (issue #811): rn is the register, the disassembly the
       * immediate that ran */
      instr movei = { OP(38, 0, 5),       0x12345678, 3,   0,  2,    0, 0,  0,  0,  0, 2, 0x00F03000 };
      /* taken jr: delay slot + refill, unclassified -> branch */
      instr jr    = { OP(53, 0x1F, 0),    0,          1,   0,  4,    0, 0,  0,  0,  0, 0 };
      /* local-RAM engine busy: unclassified, not a branch -> other */
      instr local = { OP(41, 12, 13),     0,          1,   0,  1,    0, 0,  0,  0,  0, 0 };
      run_gpu(0xF03100, &add);
      run_gpu(0xF03102, &raw);
      run_gpu(0xF03104, &port);
      run_gpu(0xF03106, &flags);
      run_gpu(0xF03108, &sext);
      run_gpu(0xF0310A, &score);
      run_gpu(0xF0310C, &movei);
      run_gpu(0xF03112, &jr);
      run_gpu(0xF03114, &local);
      /* A DSP instruction while only the GPU is traced: no row. */
      instr_trace_record(ITRACE_CPU_DSP, 0xF1B000, 0xF1B002, OP(0, 1, 2), 0, 0, 1, 0, 0, 0);
   }
   instr_trace_frame_end();
   CHECK(instrTraceGPU, "still armed between the window's frames");
   instr_trace_frame_begin();                       /* frame 4 */
   /* A GPU reset zeroes the counters mid-window: a counter that went
    * down counts from zero instead of wrapping. */
   gpu_pipe_stall_raw = 0;
   {
      instr raw = { OP(0, 2, 3), 0, 1, 0, 1, 0, 0, 1, 0, 0, 0 };
      run_gpu(0xF03200, &raw);
   }
   instr_trace_frame_end();                          /* window over */
   CHECK(!instrTraceGPU, "disarmed after the last frame");
   CHECK(strstr(logbuf, "wrote 10 instructions (GPU 10, DSP 0)") != NULL,
         "summary logged: %s", logbuf);
   CHECK(instr_trace_status() == ITRACE_STATUS_COMPLETE && exists(path) && !exists(part),
         "complete: renamed from path.part to the path");
   CHECK(instr_trace_rows() == 10 && instr_trace_rows_written() == 10,
         "10 rows recorded and written");
   instr_trace_frame_begin();                       /* frame 5 */
   CHECK(!instrTraceGPU, "frame 5 is after the window");
   instr_trace_frame_end();

   CHECK(read_csv(path), "trace file readable");
   CHECK(!strcmp(header, "cpu,frame,vc,clock,pc,opcode,disasm,next_pc,rn,cycles,"
                         "base,wait,reason,score,raw,port,flags,extra,mem,branch,other\n"),
         "header: %s", header);
   CHECK(nrows == 10, "10 rows (got %d)", nrows);
   check_sums();
   if (nrows == 10)
   {
      CHECK(!strcmp(cell(0, "cpu"), "gpu") && num(0, "frame") == 3
            && num(0, "vc") == 42, "row 0: gpu, frame 3, vc 42");
      CHECK(!strcmp(cell(0, "pc"), "F03100") && !strcmp(cell(0, "opcode"), "0022")
            && !strcmp(cell(0, "next_pc"), "F03102") && !strcmp(cell(0, "rn"), "00000005"),
            "row 0: pc/opcode/next_pc/rn");
      CHECK(!strcmp(cell(0, "disasm"), "add r1, r2"), "row 0 disasm '%s'", cell(0, "disasm"));
      CHECK(!strcmp(cell(0, "reason"), "-") && num(0, "wait") == 0, "row 0: no wait");
      CHECK(num(0, "clock") == 0 && num(1, "clock") == 1 && num(2, "clock") == 4,
            "clock accumulates cycles");
      CHECK(!strcmp(cell(1, "reason"), "raw") && num(1, "raw") == 2, "row 1: raw");
      CHECK(!strcmp(cell(2, "reason"), "port") && num(2, "port") == 1, "row 2: port");
      CHECK(!strcmp(cell(3, "reason"), "flags") && num(3, "flags") == 1, "row 3: flags");
      CHECK(!strcmp(cell(4, "reason"), "score+mem") && num(4, "score") == 5
            && num(4, "mem") == 3 && num(4, "wait") == 8,
            "row 4: external load-use splits into score 5 + mem 3 (%s %ld %ld)",
            cell(4, "reason"), num(4, "score"), num(4, "mem"));
      CHECK(!strcmp(cell(5, "reason"), "score+extra") && num(5, "score") == 4
            && num(5, "extra") == 2 && num(5, "mem") == 0, "row 5: core score + extra");
      CHECK(!strcmp(cell(6, "disasm"), "movei #$00F03000, r5")
            && !strcmp(cell(6, "rn"), "12345678"),
            "row 6 movei: disasm '%s' shows the immediate, rn %s the register",
            cell(6, "disasm"), cell(6, "rn"));
      CHECK(!strcmp(cell(6, "reason"), "extra") && num(6, "cycles") == 5, "row 6: movei");
      CHECK(!strcmp(cell(7, "reason"), "branch") && num(7, "branch") == 4
            && num(7, "other") == 0, "row 7: taken jr -> branch");
      CHECK(!strncmp(cell(7, "disasm"), "jr ", 3), "row 7 disasm '%s'", cell(7, "disasm"));
      CHECK(!strcmp(cell(8, "reason"), "other") && num(8, "other") == 1, "row 8: other");
      CHECK(num(9, "frame") == 4 && num(9, "raw") == 1,
            "row 9: frame 4, raw counted from a reset counter (%ld)", num(9, "raw"));
   }

   /* ---- the same settings again change nothing -------------------------- */
   CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 3, 2, 0, log_line), "reconfigure");
   CHECK(read_csv(path) && nrows == 10, "an unchanged reconfigure keeps the file (%d)", nrows);
   instr_trace_frame_begin();
   CHECK(!instrTraceGPU, "and does not restart a finished window");
   instr_trace_frame_end();

   /* ---- a non-stock RISC clock scale ------------------------------------
    * The loop charges the wall-time stall rescaled (bus_charged): every
    * cycle column is in those charged cycles, and the score-board wait on
    * an external load's data, which is part of the bus stall, is rescaled
    * in the same proportion. */
   CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
         "configure a window for the scaled clock");
   instr_trace_frame_begin();
   {
      /*                op             rn base bus core  sc sce raw port fl ex */
      instr sext  = { OP(41, 9, 10),   0, 1,   8,  0,    5, 5,  0,  0,  0, 0 };
      instr mem1  = { OP(41, 9, 11),   0, 1,   1,  1,    0, 0,  1,  0,  0, 0 };
      instr add   = { OP(0, 1, 2),     0, 1,   0,  0,    0, 0,  0,  0,  0, 0 };
      run_gpu_charged(0xF03100, &sext, 16);        /* 200%: 8 sysclks = 16 */
      run_gpu_charged(0xF03102, &sext, 4);         /*  50%: 8 sysclks = 4  */
      run_gpu_charged(0xF03104, &mem1, 0);         /*  25%: 1 sysclk, 0 yet */
      run_gpu_charged(0xF03106, &add, 0);
   }
   instr_trace_frame_end();
   CHECK(read_csv(path) && nrows == 4, "4 scaled rows (got %d)", nrows);
   check_sums();
   if (nrows == 4)
   {
      CHECK(num(0, "wait") == 16 && num(0, "cycles") == 17 && num(0, "score") == 10
            && num(0, "mem") == 6,
            "200%%: wait 16 = score 10 + mem 6 (%ld %ld %ld)",
            num(0, "wait"), num(0, "score"), num(0, "mem"));
      CHECK(num(1, "wait") == 4 && num(1, "score") == 3 && num(1, "mem") == 1,
            "50%%: wait 4 = score 3 + mem 1 (%ld %ld %ld)",
            num(1, "wait"), num(1, "score"), num(1, "mem"));
      CHECK(num(2, "wait") == 1 && num(2, "raw") == 1 && num(2, "mem") == 0,
            "25%%: a 1-sysclk stall charged 0 cycles shows no mem (%ld %ld)",
            num(2, "wait"), num(2, "mem"));
      CHECK(num(1, "clock") == 17 && num(2, "clock") == 22 && num(3, "clock") == 24,
            "clock adds the charged cycles (%ld %ld %ld)",
            num(1, "clock"), num(2, "clock"), num(3, "clock"));
   }

   /* ---- start 0 = the next frame; the row cap ----------------------------- */
   logbuf[0] = '\0';
   CHECK(instr_trace_configure(ITRACE_MASK_GPU | ITRACE_MASK_DSP, path, 0, 1, 3, log_line),
         "configure next frame, cap 3");
   CHECK(strstr(logbuf, "frames 8-8") != NULL, "start 0 resolves to the next frame: %s", logbuf);
   instr_trace_frame_begin();                       /* frame 8 */
   CHECK(instrTraceGPU && instrTraceDSP, "both armed");
   for (r = 0; r < 5; r++)
   {
      instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
      run_gpu(0xF03000 + 2 * (uint32_t)r, &add);
   }
   CHECK(!instrTraceGPU && !instrTraceDSP, "the cap disarms both");
   CHECK(instr_trace_rows() == 3 && instr_trace_dropped() == 2,
         "3 rows, 2 dropped (%lu, %lu)", (unsigned long)instr_trace_rows(),
         (unsigned long)instr_trace_dropped());
   instr_trace_frame_end();
   CHECK(strstr(logbuf, "row cap 3 reached") != NULL, "cap logged: %s", logbuf);
   /* The loops stop calling the hook only at their next slice, so the
    * dropped count is a lower bound and the log says so. */
   CHECK(strstr(logbuf, "at least 2 more instructions") != NULL,
         "the dropped count is logged as a lower bound: %s", logbuf);
   CHECK(read_csv(path) && nrows == 3, "3 rows in the file (%d)", nrows);

   /* ---- the cap filled by a frame's last instruction ---------------------- */
   logbuf[0] = '\0';
   CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 3, 2, log_line),
         "configure a 3-frame window, cap 2");
   instr_trace_frame_begin();
   CHECK(instrTraceGPU, "armed");
   for (r = 0; r < 2; r++)
   {
      instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
      run_gpu(0xF03000 + 2 * (uint32_t)r, &add);
   }
   CHECK(instr_trace_dropped() == 0, "nothing dropped yet");
   instr_trace_frame_end();
   CHECK(!instrTraceGPU && !instrTraceDSP, "a full cap disarms at the frame's end");
   CHECK(strstr(logbuf, "wrote 2 instructions") != NULL
         && strstr(logbuf, "row cap 2 reached") != NULL,
         "file finished and the cap reported at once: %s", logbuf);
   CHECK(read_csv(path) && nrows == 2, "2 rows in the file (%d)", nrows);
   instr_trace_frame_begin();
   CHECK(!instrTraceGPU, "the rest of the window is not armed");
   instr_trace_frame_end();

   /* ---- off, and a path that cannot be written ---------------------------- */
   CHECK(instr_trace_configure(0, path, 0, 1, 0, log_line), "off is fine");
   CHECK(!instr_trace_configure(ITRACE_MASK_GPU, "/nonexistent-dir/x.csv", 0, 1, 0, log_line),
         "unwritable path refused");
   instr_trace_frame_begin();
   CHECK(!instrTraceGPU, "nothing armed after a refused configure");
   instr_trace_frame_end();

#ifndef _WIN32
   /* ---- a path that is not a plain file is written in place ------------- */
   {
      struct stat st;
      if (stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode))
      {
         instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
         logbuf[0] = '\0';
         CHECK(instr_trace_configure(ITRACE_MASK_GPU, "/dev/null", 0, 1, 0, log_line),
               "a device path is taken");
         instr_trace_frame_begin();
         run_gpu(0xF03000, &add);
         instr_trace_frame_end();
         CHECK(instr_trace_status() == ITRACE_STATUS_COMPLETE
               && strstr(logbuf, "wrote 1 instructions (GPU 1, DSP 0) to /dev/null") != NULL,
               "and written in place: %s", logbuf);
         CHECK(stat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode) && !exists("/dev/null.part"),
               "never removed or renamed over, and no .part beside it");
      }
   }

   /* ---- a link planted at path.part is never written through ------------
    * The partial file is created new: a link (or anything else) already at
    * that name is removed as a name, and its target, a file the trace was
    * never given, keeps its content. */
   {
      const char *victim = "/tmp/vj_test_instr_trace_victim.txt";
      char got[32] = "";
      struct stat st;
      instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
      FILE *v;

      remove(path);
      remove(part);
      v = fopen(victim, "w");
      if (v)
      {
         fputs("keep\n", v);
         fclose(v);
      }
      CHECK(v && symlink(victim, part) == 0, "plant a link at path.part");
      CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
            "configure with a link at path.part");
      instr_trace_frame_begin();
      run_gpu(0xF03000, &add);
      instr_trace_frame_end();
      v = fopen(victim, "r");
      if (v)
      {
         if (!fgets(got, sizeof(got), v))
            got[0] = '\0';
         fclose(v);
      }
      CHECK(!strcmp(got, "keep\n"), "the link's target is untouched ('%s')", got);
      CHECK(instr_trace_status() == ITRACE_STATUS_COMPLETE && read_csv(path)
            && nrows == 1, "the trace is written to the path (%d rows)", nrows);
      CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode) && lstat(part, &st) != 0,
            "the path is a plain file and nothing is left at path.part");
      remove(victim);
   }

   /* ---- plain-only: a link at the path itself is refused, not followed ---
    * vjbench checks its path is a plain file, then the core opens it later:
    * a link swapped in between must not be written through.  With
    * instr_trace_set_plain_only() the core never opens the path itself
    * (only a new path.part, then renames), and refuses a path that is not
    * a plain file. */
   {
      const char *victim = "/tmp/vj_test_instr_trace_victim2.txt";
      char got[32] = "";
      struct stat st;
      instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
      FILE *v;

      remove(path);
      remove(part);
      v = fopen(victim, "w");
      if (v)
      {
         fputs("keep\n", v);
         fclose(v);
      }
      CHECK(v && symlink(victim, path) == 0, "plant a link at the path");
      instr_trace_set_plain_only(1);
      logbuf[0] = '\0';
      CHECK(!instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
            "plain-only refuses a path that is a link");
      CHECK(instr_trace_status() == ITRACE_STATUS_FAILED
            && strstr(logbuf, "not a plain file") != NULL,
            "and says why: %s", logbuf);
      instr_trace_frame_begin();
      CHECK(!instrTraceGPU, "nothing armed");
      instr_trace_frame_end();
      v = fopen(victim, "r");
      if (v)
      {
         if (!fgets(got, sizeof(got), v))
            got[0] = '\0';
         fclose(v);
      }
      CHECK(!strcmp(got, "keep\n"), "the link's target is untouched ('%s')", got);
      CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode) && lstat(part, &st) != 0,
            "the link is left as it was, and no path.part");
      remove(path);
      remove(victim);

      /* A plain path still traces, through path.part and the rename. */
      CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
            "plain-only takes a new plain path");
      instr_trace_frame_begin();
      run_gpu(0xF03000, &add);
      instr_trace_frame_end();
      CHECK(instr_trace_status() == ITRACE_STATUS_COMPLETE && read_csv(path)
            && nrows == 1 && lstat(path, &st) == 0 && S_ISREG(st.st_mode),
            "and writes it whole (%d rows)", nrows);
      instr_trace_set_plain_only(0);
   }

   /* ---- a destination that fills up mid-trace ---------------------------- */
   {
      struct rlimit old, lim;
      if (getrlimit(RLIMIT_FSIZE, &old) == 0)
      {
         signal(SIGXFSZ, SIG_IGN);   /* a write past the limit fails (EFBIG) */
         lim = old;
         lim.rlim_cur = 300;         /* header + two rows fit, ten more do not */
         CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0, "limit the file size");
         logbuf[0] = '\0';
         CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 3, 0, log_line),
               "configure a 3-frame window on a file that will fill");
         instr_trace_frame_begin();
         CHECK(instrTraceGPU, "armed");
         for (r = 0; r < 2; r++)
         {
            instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
            run_gpu(0xF03000 + 2 * (uint32_t)r, &add);
         }
         instr_trace_frame_end();
         CHECK(instr_trace_rows_written() == 2, "the first frame's 2 rows are written (%lu)",
               (unsigned long)instr_trace_rows_written());
         instr_trace_frame_begin();
         CHECK(instrTraceGPU, "still armed");
         for (r = 0; r < 10; r++)
         {
            instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 };
            run_gpu(0xF03000 + 2 * (uint32_t)r, &add);
         }
         instr_trace_frame_end();
         CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0, "restore the file size limit");
         CHECK(!instrTraceGPU, "a failed write ends the trace at the frame's end");
         CHECK(instr_trace_rows() == 12 && instr_trace_rows_written() == 2,
               "12 recorded, only the 2 of the good flush counted as written (%lu, %lu)",
               (unsigned long)instr_trace_rows(), (unsigned long)instr_trace_rows_written());
         CHECK(strstr(logbuf, "failed: the trace is incomplete (12 instructions recorded") != NULL
               && strstr(logbuf, "2 known written, to /tmp/vj_test_instr_trace.csv.part)") != NULL
               && strstr(logbuf, "[itrace] wrote ") == NULL,
               "reported as incomplete, not as written: %s", logbuf);
         CHECK(instr_trace_status() == ITRACE_STATUS_FAILED, "status: failed");
         CHECK(!exists(path) && exists(part),
               "no file at the path; the partial trace is left at path.part");
         instr_trace_frame_begin();
         CHECK(!instrTraceGPU, "the rest of the window is not recorded");
         instr_trace_frame_end();
         instr_trace_shutdown();
         CHECK(instr_trace_status() == ITRACE_STATUS_FAILED,
               "the status outlives shutdown (unloading the game)");
         remove(part);

         /* A file that cannot take the header: refused, nothing left. */
         lim.rlim_cur = 20;
         CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0, "limit the file size to 20 bytes");
         logbuf[0] = '\0';
         CHECK(!instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
               "a file that cannot take the header is refused");
         CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0, "restore the file size limit");
         CHECK(strstr(logbuf, "cannot write the instruction trace to") != NULL
               && instr_trace_status() == ITRACE_STATUS_FAILED
               && !exists(path) && !exists(part),
               "logged, failed, and no file left behind: %s", logbuf);
      }
   }
#endif

   /* ---- 64-bit cycle stamps print whole ------------------------------- */
   /* The clock column counts charged cycles since the window opened and
    * the cycles column is base + wait: both pass 2^32 on a long trace,
    * which a cast to a 32-bit unsigned long (Windows) would wrap. */
   instr_trace_shutdown();
   logbuf[0] = '\0';
   CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 1, 0, log_line),
         "configure a one-frame window for the 64-bit stamps");
   instr_trace_frame_begin();
   for (r = 0; r < 3; r++)
   {
      /* 3e9 base + 2e9 core stall = 5e9 cycles each */
      instr big = { OP(0, 1, 2), 0, 3000000000u, 0, 2000000000u,
                    0, 0, 0, 0, 0, 0, 0 };
      run_gpu(0xF03000 + 2 * (uint32_t)r, &big);
   }
   instr_trace_frame_end();
   CHECK(instr_trace_status() == ITRACE_STATUS_COMPLETE, "64-bit trace complete");
   CHECK(read_csv(path) && nrows == 3, "3 rows back (%d)", nrows);
   if (nrows == 3)
   {
      CHECK(!strcmp(cell(0, "cycles"), "5000000000"),
            "cycles past 2^32 printed whole: %s", cell(0, "cycles"));
      CHECK(!strcmp(cell(1, "clock"), "5000000000")
            && !strcmp(cell(2, "clock"), "10000000000"),
            "clock past 2^32 printed whole: %s, %s", cell(1, "clock"),
            cell(2, "clock"));
   }
   instr_trace_shutdown();

   /* ---- a trace stopped before its window ends is not a whole one ---- */
   /* Unloading the game, or turning the option off, one frame into a
    * three-frame window must not leave a short file at the path that
    * looks like the whole window. */
   {
      int how;
      for (how = 0; how < 2; how++)
      {
         instr add = { OP(0, 1, 2), 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
         instr_trace_shutdown();
         remove(path);
         remove(part);
         logbuf[0] = '\0';
         CHECK(instr_trace_configure(ITRACE_MASK_GPU, path, 0, 3, 0, log_line),
               "configure a three-frame window to cut short");
         instr_trace_frame_begin();
         run_gpu(0xF03000, &add);
         instr_trace_frame_end();
         if (how == 0)
            instr_trace_shutdown();                  /* game unloaded */
         else
            instr_trace_configure(0, "", 0, 1, 0, log_line); /* option off */
         CHECK(!instrTraceGPU, "cut short (%d): disarmed", how);
         CHECK(instr_trace_status() == ITRACE_STATUS_STOPPED,
               "cut short (%d): status stopped, not complete (%d)", how,
               instr_trace_status());
         CHECK(!exists(path) && exists(part),
               "cut short (%d): nothing at the path, the rows stay at path.part",
               how);
         CHECK(strstr(logbuf, "stopped before its window ended") != NULL
               && strstr(logbuf, "wrote 1 instructions") == NULL,
               "cut short (%d): logged as incomplete: %s", how, logbuf);
      }
      instr_trace_shutdown();
      CHECK(instr_trace_status() == ITRACE_STATUS_STOPPED,
            "status kept across a later shutdown");
      remove(part);
   }

   /* ---- shutdown restarts the frame count --------------------------------- */
   instr_trace_shutdown();
   CHECK(instr_trace_frame() == 0, "frame count reset by shutdown");
   instr_trace_frame_begin();
   CHECK(instr_trace_frame() == 1, "first frame after shutdown is 1");
   instr_trace_frame_end();
   instr_trace_shutdown();

   remove(path);
   remove(part);
   printf("=== %d passed, %d failed ===\n", passes, fails);
   return fails ? 1 : 0;
}
