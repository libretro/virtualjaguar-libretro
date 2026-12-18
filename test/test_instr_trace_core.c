/* test_instr_trace_core.c -- the instruction trace (issue #1323) through
 * the real GPU and DSP exec loops.
 *
 * Build: make test does it (needs the TEST_EXPORTS=1 core in the cwd):
 *   cc -O2 -Wall -std=c99 -o test/test_instr_trace_core \
 *      test/test_instr_trace_core.c -ldl
 *
 * test_instr_trace.c checks the module on its own.  This one checks the
 * hooks in gpu.c / dsp.c / dsp_exec_untimed.h: it runs small assembled
 * programs on the GPU and the DSP with the trace on, reads the CSV back
 * and checks that
 *   - every instruction that ran has exactly one row, in order, with the
 *     right PC, and the delay slot of a taken branch is folded into it;
 *   - with GPU/DSP Pipeline Timing on, each hazard the program is built
 *     to hit shows under its own reason (movei extra, RAW, write-back
 *     port, flags, taken-branch refill, divide score-board), and the
 *     column sums equal what the model's own stall counters moved by --
 *     the trace reuses the model's classification, it does not redo it;
 *   - with the timing models off, every row is the plain table cost and
 *     the DSP still traces (DSPExec sends the slice to its armed loop);
 *   - the program computes the same registers with the trace on and off;
 *   - an external load followed by an instruction that overwrites its
 *     destination (issue #811, the load data lands last) logs the value
 *     the register really holds afterwards, on every loop;
 *   - at a non-stock RISC clock scale the rows add up to the cycles the
 *     loop charged against its slice (the wall-time bus stall rescaled),
 *     on the GPU and on the DSP's timed loop;
 *   - with idle skip on, a traced idle loop is not fast-forwarded: its
 *     rows account for the whole slice (GPU loop, DSP armed untimed loop;
 *     the DSP's does not rest on the GDB idle gate, which
 *     VJ_GDB_STUB_DISABLE_IDLE_GATE removes);
 *   - a load that fails after the options opened the trace (a disc that
 *     will not open) closes it again, logged as cut short, not as whole;
 *   - a movei whose immediate runs past the end of local RAM (read through
 *     the general path), and whose register a late load write-back
 *     overwrote, shows the immediate it read;
 *   - the trace option with no save or system directory logs a warning
 *     instead of recording nothing in silence;
 *   - an overlong VJ_INSTR_TRACE is refused, not replaced by the option's
 *     default path;
 *   - VJ_INSTR_TRACE_PLAIN_ONLY (vjbench) refuses a link at the path.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200112L   /* setenv under -std=c99 */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>

#include "../libretro-common/include/libretro.h"

#ifdef __APPLE__
#define CORE_FILENAME "virtualjaguar_libretro.dylib"
#elif defined(_WIN32)
#define CORE_FILENAME "virtualjaguar_libretro.dll"
#else
#define CORE_FILENAME "virtualjaguar_libretro.so"
#endif

/* Leading fields of VJSettings (stable order, see test_gpu_interleave.c
 * and src/core/settings.h), up to riscIdleSkip. */
struct VJSettingsPrefix {
   bool hardwareTypeNTSC;
   bool useJaguarBIOS;
   bool useFastBlitter;
   bool blitterTiming;
   bool gpuPipelineTiming;
   bool blitterTimingGpu;
   int32_t joyport;
   bool hardwareTypeAlpine;
   uint32_t frameSkip;
   uint32_t biosType;
   uint32_t cdBiosType;
   uint32_t cdBootMode;
   uint32_t cdReadSpeed;
   bool riscIdleSkip;
};

#define GPU_CTRL_ADDR  0xF02114
#define GPU_PC_ADDR    0xF02110
#define GPU_RAM_BASE   0xF03000
#define DSP_CTRL_ADDR  0xF1A114
#define DSP_PC_ADDR    0xF1A110
#define DSP_RAM_BASE   0xF1B000
#define PROG_OFF       0x100

#define OP(opc, r1, r2) ((uint16_t)(((opc) << 10) | ((r1) << 5) | (r2)))
#define OP_ADD(rs, rd)   OP(0,  rs, rd)
#define OP_DIV(rs, rd)   OP(21, rs, rd)
#define OP_CMP(rs, rd)   OP(30, rs, rd)
#define OP_MOVEQ(n, rd)  OP(35, n,  rd)
#define OP_MOVEI(rd)     OP(38, 0,  rd)
#define OP_LOAD(ra, rd)  OP(41, ra, rd)
#define OP_STORE(ra, rv) OP(47, ra, rv)
#define OP_JR(cc, off)   OP(53, (off) & 0x1F, cc)
#define OP_NOP           OP(57, 0, 0)
#define CC_EQ 2

#define ITRACE_MASK_GPU 1u
#define ITRACE_MASK_DSP 2u

static void (*p_retro_init)(void);
static void (*p_retro_deinit)(void);
static void (*p_retro_set_environment)(retro_environment_t);
static void (*p_retro_set_video_refresh)(retro_video_refresh_t);
static void (*p_retro_set_audio_sample)(retro_audio_sample_t);
static void (*p_retro_set_audio_sample_batch)(retro_audio_sample_batch_t);
static void (*p_retro_set_input_poll)(retro_input_poll_t);
static void (*p_retro_set_input_state)(retro_input_state_t);
static bool (*p_retro_load_game)(const struct retro_game_info *);
static void (*p_retro_unload_game)(void);
static void (*p_GPUReset)(void);
static void (*p_GPUExec)(int32_t);
static void (*p_GPUWriteLong)(uint32_t, uint32_t, uint32_t);
static void (*p_GPUWriteWord)(uint32_t, uint16_t, uint32_t);
static uint32_t (*p_GPUReadLong)(uint32_t, uint32_t);
static void (*p_GPUPipeTimingReset)(void);
static void (*p_DSPReset)(void);
static void (*p_DSPExec)(int32_t);
static void (*p_DSPWriteLong)(uint32_t, uint32_t, uint32_t);
static uint32_t (*p_DSPReadLong)(uint32_t, uint32_t);
static uint8_t *(*p_DSPGetRAM)(void);
static void (*p_DSPPipeTimingReset)(void);
static int (*p_instr_trace_configure)(unsigned, const char *, uint32_t, uint32_t,
                                      uint32_t, void (*)(const char *));
static void (*p_instr_trace_frame_begin)(void);
static void (*p_instr_trace_frame_end)(void);
static uint32_t *p_gpu_reg_bank_0;
static uint32_t *p_dsp_reg_bank_0;
static struct VJSettingsPrefix *p_vjs;
static int *p_instrTraceGPU;
static int *p_instrTraceDSP;
static uint32_t *p_riscClockScalePct;
static void (*p_GPUClockScaleReset)(void);
static void (*p_DSPClockScaleReset)(void);

/* The model's counters, in the trace's column order. */
static const char *const KINDS[5] = { "score", "raw", "port", "flags", "extra" };
static uint64_t *gctr[5], *dctr[5];

static void video_refresh(const void *d, unsigned w, unsigned h, size_t p)
{ (void)d; (void)w; (void)h; (void)p; }
static void audio_sample(int16_t l, int16_t r) { (void)l; (void)r; }
static size_t audio_batch(const int16_t *d, size_t f) { (void)d; return f; }
static void input_poll(void) {}
static int16_t input_state(unsigned p, unsigned d, unsigned i, unsigned id)
{ (void)p; (void)d; (void)i; (void)id; return 0; }

/* The core's "[itrace]" lines, kept for the failed-load check. */
static char itrace_log[4096];

static void log_printf(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   char line[512];
   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   if (strstr(line, "[itrace]"))
      strncat(itrace_log, line, sizeof(itrace_log) - strlen(itrace_log) - 1);
   if (level < RETRO_LOG_WARN) return;
   fputs(line, stderr);
}
static struct retro_log_callback log_cb = { log_printf };

/* The failed-load checks at the end: the trace core option as the
 * frontend reports it (NULL: unset), and a frontend with no save or
 * system directory. */
static const char *g_trace_opt;
static int g_no_dirs;

static bool environment(unsigned cmd, void *data)
{
   switch (cmd) {
   case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
      *(struct retro_log_callback *)data = log_cb;
      return true;
   case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
   case RETRO_ENVIRONMENT_SET_VARIABLES:
   case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
   case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
   case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
   case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
   case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
   case RETRO_ENVIRONMENT_SET_GEOMETRY:
   case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
   case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
      return true;
   case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
   case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
      if (g_no_dirs) return false;
      *(const char **)data = "/tmp";
      return true;
   case RETRO_ENVIRONMENT_GET_VARIABLE: {
      struct retro_variable *var = (struct retro_variable *)data;
      if (var->key && strcmp(var->key, "virtualjaguar_bios") == 0)
         { var->value = "disabled"; return true; }
      if (var->key && g_trace_opt && strcmp(var->key, "virtualjaguar_instr_trace") == 0)
         { var->value = g_trace_opt; return true; }
      var->value = NULL;
      return false;
   }
   default: return false;
   }
}

static int passes, fails;

static int file_exists(const char *p)
{
   FILE *f = fopen(p, "r");
   if (!f) return 0;
   fclose(f);
   return 1;
}
#define CHECK(cond, ...) do { if (cond) passes++; else { fails++; \
   printf("  FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the program ----------------------------------------------------- */
static uint16_t prog[128];
static int      prog_n;
static uint32_t pc_of[128];    /* address of instruction k (by emit order) */
static int      ninstr;

static void emit(uint16_t w) { pc_of[ninstr++] = (uint32_t)prog_n; prog[prog_n++] = w; }
static void emit_movei(uint8_t rd, uint32_t imm)
{
   pc_of[ninstr++] = (uint32_t)prog_n;
   prog[prog_n++] = OP_MOVEI(rd);
   prog[prog_n++] = (uint16_t)(imm & 0xFFFF);
   prog[prog_n++] = (uint16_t)(imm >> 16);
}

/* Instruction indexes the checks look up. */
static int i_movei, i_raw, i_port, i_cmp, i_jr, i_div_use, i_ds;

/* A straight-line program that hits each hazard once, then stops its
 * own processor (writes 0 to its CTRL register). */
static void build(uint32_t ctrl_addr)
{
   prog_n = 0;
   ninstr = 0;
   i_movei = ninstr; emit_movei(14, 0x00F03800);  /* movei: +2 extra        */
   emit(OP_MOVEQ(3, 1));
   i_raw = ninstr;   emit(OP_ADD(1, 2));           /* reads r1 just written: RAW */
   emit(OP_MOVEQ(5, 3));
   i_port = ninstr;  emit(OP_ADD(4, 5));           /* two reads, neither r3: port */
   emit(OP_MOVEQ(0, 7));
   emit(OP_NOP);
   i_cmp = ninstr;   emit(OP_CMP(7, 8));           /* r8 - r7 = 0: Z set          */
   i_jr = ninstr;    emit(OP_JR(CC_EQ, 1));        /* flags interlock, taken      */
   i_ds = ninstr;    emit(OP_NOP);                 /* the delay slot              */
   emit(OP_MOVEQ(28, 10));
   emit(OP_MOVEQ(7, 9));
   emit(OP_DIV(9, 10));                             /* r10 = 28 / 7, 16 ticks     */
   i_div_use = ninstr; emit(OP_ADD(10, 11));       /* uses the quotient: score    */
   emit_movei(5, ctrl_addr);
   emit(OP_MOVEQ(0, 6));
   emit(OP_STORE(5, 6));
}

/* Issue #811: `load (r1),r2 / moveq #7,r2` -- the load's data is written
 * back after the moveq, so r2 ends up holding the loaded word, and the
 * moveq's row must say so (rn is "the register after the instruction"). */
#define LATE_WB_ADDR 0x00004000u
#define LATE_WB_DATA 0x12345678u
static int i_lw_moveq, i_lw_movei;

static void build_late_wb(uint32_t ctrl_addr)
{
   prog_n = 0;
   ninstr = 0;
   emit_movei(1, LATE_WB_ADDR);
   emit(OP_LOAD(1, 2));                            /* external load into r2 */
   i_lw_moveq = ninstr; emit(OP_MOVEQ(7, 2));      /* overwrites it at once */
   emit(OP_LOAD(1, 3));                            /* the same with a movei: */
   i_lw_movei = ninstr; emit_movei(3, 0x00ABCDEF); /* r3 ends up the load data */
   emit_movei(5, ctrl_addr);
   emit(OP_MOVEQ(0, 6));
   emit(OP_STORE(5, 6));
}

/* The late write-back program's loads, then a jr-to-itself loop that
 * never halts: the slice ends when its budget runs out. */
#define OP_JR_SELF OP_JR(0, 0x1F)                  /* jr T,-1: to itself */
static void build_loads_then_loop(void)
{
   prog_n = 0;
   ninstr = 0;
   emit_movei(1, LATE_WB_ADDR);
   emit(OP_LOAD(1, 2));
   emit(OP_ADD(2, 4));                             /* waits on the load data */
   emit(OP_LOAD(1, 3));
   emit(OP_MOVEQ(1, 5));
   emit(OP_JR_SELF);
   emit(OP_NOP);                                   /* its delay slot */
}

static void build_idle_loop(void)
{
   prog_n = 0;
   ninstr = 0;
   emit(OP_JR_SELF);
   emit(OP_NOP);
}

/* ---- CSV ----------------------------------------------------------------- */
#define NCOL 21
static const char *const COLS[NCOL] = {
   "cpu", "frame", "vc", "clock", "pc", "opcode", "disasm", "next_pc", "rn",
   "cycles", "base", "wait", "reason", "score", "raw", "port", "flags",
   "extra", "mem", "branch", "other"
};
#define MAX_ROWS 1024
static char rows[MAX_ROWS][NCOL][48];
static int  nrows;

static int col(const char *n)
{
   int i;
   for (i = 0; i < NCOL; i++) if (!strcmp(COLS[i], n)) return i;
   return 0;
}
static const char *cell(int r, const char *n) { return rows[r][col(n)]; }
static long num(int r, const char *n) { return strtol(cell(r, n), NULL, 10); }

static void read_csv(const char *path)
{
   FILE *f = fopen(path, "r");
   char line[512];
   nrows = 0;
   if (!f) { CHECK(0, "cannot read %s", path); return; }
   if (!fgets(line, sizeof(line), f)) { fclose(f); return; }   /* header */
   while (nrows < MAX_ROWS && fgets(line, sizeof(line), f))
   {
      const char *p = line;
      int c = 0, inq = 0;
      size_t n = 0;
      for (; *p && *p != '\n' && c < NCOL; p++)
      {
         if (*p == '"') { inq = !inq; continue; }
         if (*p == ',' && !inq) { rows[nrows][c][n] = '\0'; c++; n = 0; continue; }
         if (n + 1 < sizeof(rows[0][0])) rows[nrows][c][n++] = *p;
      }
      if (c < NCOL) rows[nrows][c][n] = '\0';
      nrows++;
   }
   fclose(f);
}

/* Row of instruction k, found by its PC; -1 if none. */
static int row_of(uint32_t base, int k)
{
   char want[16];
   int r;
   snprintf(want, sizeof(want), "%06X", (unsigned)(base + PROG_OFF + 2 * pc_of[k]));
   for (r = 0; r < nrows; r++)
      if (!strcmp(cell(r, "pc"), want)) return r;
   return -1;
}

/* Rows = the instructions that ran, in order: every one but the delay
 * slot, which is folded into the branch. */
static void check_rows(const char *cpu, uint32_t base, int pipe)
{
   int r, k, ok = 1;
   CHECK(nrows == ninstr - 1, "%s: %d rows for %d instructions + a delay slot",
         cpu, nrows, ninstr - 1);
   for (r = 0, k = 0; r < nrows && k < ninstr; r++, k++)
   {
      char want[16];
      if (k == i_ds) k++;
      snprintf(want, sizeof(want), "%06X", (unsigned)(base + PROG_OFF + 2 * pc_of[k]));
      if (strcmp(cell(r, "pc"), want) || strcmp(cell(r, "cpu"), cpu)) ok = 0;
   }
   CHECK(ok, "%s: one row per instruction, in program order", cpu);
   for (r = 0, ok = 1; r < nrows; r++)
   {
      long parts = num(r, "score") + num(r, "raw") + num(r, "port") + num(r, "flags")
                 + num(r, "extra") + num(r, "mem") + num(r, "branch") + num(r, "other");
      if (num(r, "cycles") != num(r, "base") + num(r, "wait") || parts != num(r, "wait"))
         ok = 0;
      if (!pipe && (num(r, "wait") != 0 || strcmp(cell(r, "reason"), "-")))
         ok = 0;
   }
   CHECK(ok, "%s: cycles = base + wait = base + parts%s", cpu,
         pipe ? "" : ", and no wait with the timing models off");
   r = row_of(base, i_jr);
   CHECK(r >= 0 && strtoul(cell(r, "next_pc"), NULL, 16)
                   == base + PROG_OFF + 2 * pc_of[i_ds + 1],
         "%s: the taken jr's next_pc is its target", cpu);
   r = row_of(base, i_movei);
   CHECK(r >= 0 && !strcmp(cell(r, "disasm"), "movei #$00F03800, r14"),
         "%s: movei disassembly '%s'", cpu, r >= 0 ? cell(r, "disasm") : "");
}

static void check_hazards(const char *cpu, uint32_t base, uint64_t *const ctr[5],
                          const uint64_t before[5])
{
   int r, k;
   r = row_of(base, i_movei);
   CHECK(r >= 0 && num(r, "extra") == 2, "%s: movei pays its 2 extra ticks", cpu);
   r = row_of(base, i_raw);
   CHECK(r >= 0 && num(r, "raw") == 1 && !strcmp(cell(r, "reason"), "raw"),
         "%s: add after its source was written: raw (%s)", cpu, r >= 0 ? cell(r, "reason") : "");
   r = row_of(base, i_port);
   CHECK(r >= 0 && num(r, "port") == 1 && !strcmp(cell(r, "reason"), "port"),
         "%s: two-source add: write-back port (%s)", cpu, r >= 0 ? cell(r, "reason") : "");
   r = row_of(base, i_jr);
   CHECK(r >= 0 && num(r, "flags") == 1 && num(r, "branch") > 0,
         "%s: jr after cmp: flags interlock and taken-branch refill (%s)",
         cpu, r >= 0 ? cell(r, "reason") : "");
   r = row_of(base, i_div_use);
   CHECK(r >= 0 && num(r, "score") >= 10,
         "%s: the quotient's consumer waits on the score-board (score=%ld)",
         cpu, r >= 0 ? num(r, "score") : -1L);
   /* The trace's columns are the model's counters, instruction by
    * instruction: over the window they add up to the same totals. */
   for (k = 0; k < 5; k++)
   {
      long sum = 0;
      for (r = 0; r < nrows; r++) sum += num(r, KINDS[k]);
      CHECK((uint64_t)sum == *ctr[k] - before[k],
            "%s: sum of %s column %ld == counter delta %lu", cpu, KINDS[k], sum,
            (unsigned long)(*ctr[k] - before[k]));
   }
}

static void check_late_wb(const char *cpu, uint32_t base, uint32_t r2_after,
                          uint32_t r3_after)
{
   int r = row_of(base, i_lw_moveq);
   CHECK(r2_after == LATE_WB_DATA,
         "%s: load/moveq to one register keeps the load data (r2=%08X)",
         cpu, (unsigned)r2_after);
   CHECK(r >= 0 && strtoul(cell(r, "rn"), NULL, 16) == r2_after,
         "%s: the moveq's rn is the register after the late write-back "
         "(rn=%s, r2=%08X)", cpu, r >= 0 ? cell(r, "rn") : "", (unsigned)r2_after);
   r = row_of(base, i_lw_movei);
   CHECK(r3_after == LATE_WB_DATA && r >= 0
         && strtoul(cell(r, "rn"), NULL, 16) == r3_after
         && !strcmp(cell(r, "disasm"), "movei #$00ABCDEF, r3"),
         "%s: a movei the load data overwrote shows the immediate it ran "
         "('%s', rn=%s)", cpu, r >= 0 ? cell(r, "disasm") : "",
         r >= 0 ? cell(r, "rn") : "");
}

/* ---- running ---------------------------------------------------------- */
/* Load the program and reset the processor (which zeroes its stall
 * counters) BEFORE the trace window opens, so the window sees only the
 * program. */
static void gpu_prep(void)
{
   int i;
   uint32_t a;
   p_GPUReset();
   for (a = 0; a < 0x1000; a += 2) p_GPUWriteWord(GPU_RAM_BASE + a, OP_NOP, 1);
   for (i = 0; i < 32; i++) p_gpu_reg_bank_0[i] = 0;
   for (i = 0; i < prog_n; i++) p_GPUWriteWord(GPU_RAM_BASE + PROG_OFF + 2 * i, prog[i], 1);
   if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
}

static void gpu_go(void)
{
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + PROG_OFF, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 1, 1);
   p_GPUExec(20000);
   CHECK(!(p_GPUReadLong(GPU_CTRL_ADDR, 1) & 1), "GPU program halted");
}

static void dsp_prep(void)
{
   int i;
   uint8_t *ram;
   p_DSPReset();
   ram = p_DSPGetRAM();
   for (i = 0; i < 0x2000; i += 2) { ram[i] = (uint8_t)(OP_NOP >> 8); ram[i + 1] = (uint8_t)OP_NOP; }
   for (i = 0; i < 32; i++) p_dsp_reg_bank_0[i] = 0;
   for (i = 0; i < prog_n; i++)
   {
      ram[PROG_OFF + 2 * i]     = (uint8_t)(prog[i] >> 8);
      ram[PROG_OFF + 2 * i + 1] = (uint8_t)prog[i];
   }
   if (p_DSPPipeTimingReset) p_DSPPipeTimingReset();
}

static void dsp_go(void)
{
   p_DSPWriteLong(DSP_PC_ADDR, DSP_RAM_BASE + PROG_OFF, 1);
   p_DSPWriteLong(DSP_CTRL_ADDR, 1, 1);
   p_DSPExec(20000);
   CHECK(!(p_DSPReadLong(DSP_CTRL_ADDR, 1) & 1), "DSP program halted");
}

/* One trace window of one frame around `fn`. */
static void traced(unsigned mask, const char *path, void (*fn)(void), int *armed)
{
   CHECK(p_instr_trace_configure(mask, path, 0, 1, 0, NULL), "configure %s", path);
   p_instr_trace_frame_begin();
   CHECK(*armed, "armed for the window");
   fn();
   p_instr_trace_frame_end();
   CHECK(!*p_instrTraceGPU && !*p_instrTraceDSP, "disarmed after the window");
   read_csv(path);
   remove(path);
}

/* A movei whose immediate runs past the end of local RAM (the opcode in
 * its last word but one): the opcode is local, so an external load just
 * before it still lands late on its register (issue #811), but the
 * immediate is read through the general path.  The program is
 * `load (r1),r3 ; movei #imm,r3` in the last 6 bytes, r1 set beforehand;
 * a one-cycle slice runs the load, then the movei (carried past the
 * budget by an armed write-back, else in a second one-cycle slice), and
 * the processor is stopped there, before it runs on past its RAM. */
#define END_LOAD_OFF(size) ((size) - 6)
static uint32_t g_end_r1;
static void gpu_end_movei(void)
{
   uint32_t a = GPU_RAM_BASE + END_LOAD_OFF(0x1000);
   p_GPUReset();
   if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
   p_gpu_reg_bank_0[1] = g_end_r1;
   p_gpu_reg_bank_0[3] = 0;
   p_GPUWriteWord(a, OP_LOAD(1, 3), 1);
   p_GPUWriteWord(a + 2, OP_MOVEI(3), 1);
   p_GPUWriteWord(a + 4, 0xBEEF, 1);
   p_GPUWriteLong(GPU_PC_ADDR, a, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 1, 1);
   p_GPUExec(1);
   if (p_GPUReadLong(GPU_PC_ADDR, 1) == a + 2)   /* no write-back carried it */
      p_GPUExec(1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
}
static void dsp_end_movei(void)
{
   uint32_t off = END_LOAD_OFF(0x2000);
   uint8_t *ram;
   p_DSPReset();
   if (p_DSPPipeTimingReset) p_DSPPipeTimingReset();
   ram = p_DSPGetRAM();
   p_dsp_reg_bank_0[1] = g_end_r1;
   p_dsp_reg_bank_0[3] = 0;
   ram[off]     = (uint8_t)(OP_LOAD(1, 3) >> 8); ram[off + 1] = (uint8_t)OP_LOAD(1, 3);
   ram[off + 2] = (uint8_t)(OP_MOVEI(3) >> 8);   ram[off + 3] = (uint8_t)OP_MOVEI(3);
   ram[off + 4] = 0xBE;                          ram[off + 5] = 0xEF;
   p_DSPWriteLong(DSP_PC_ADDR, DSP_RAM_BASE + off, 1);
   p_DSPWriteLong(DSP_CTRL_ADDR, 1, 1);
   p_DSPExec(1);
   if (p_DSPReadLong(DSP_PC_ADDR, 1) == DSP_RAM_BASE + off + 2)
      p_DSPExec(1);
   p_DSPWriteLong(DSP_CTRL_ADDR, 0, 1);
}

/* The movei row of the last read_csv, by its address. */
static int row_at(uint32_t pc)
{
   char want[16];
   int r;
   snprintf(want, sizeof(want), "%06X", (unsigned)pc);
   for (r = 0; r < nrows; r++)
      if (!strcmp(cell(r, "pc"), want)) return r;
   return -1;
}

/* Run it twice: r1 local (no late write-back: the row's rn is the
 * immediate as read), then r1 external (the load data overwrites r3):
 * the second row must still disassemble that immediate. */
static void check_end_movei(const char *cpu, uint32_t movei_pc, unsigned mask,
                            int *armed, void (*fn)(void), const char *path,
                            uint32_t local_addr)
{
   char want[48] = "", path2[128];
   int r;
   /* A second path: the same settings again would not reopen a window. */
   snprintf(path2, sizeof(path2), "%s.ext.csv", path);
   g_end_r1 = local_addr;
   traced(mask, path, fn, armed);
   r = row_at(movei_pc);
   CHECK(r >= 0, "%s: end-of-RAM movei traced (local load)", cpu);
   if (r >= 0)
      snprintf(want, sizeof(want), "movei #$%08lX, r3",
               (unsigned long)strtoul(cell(r, "rn"), NULL, 16));
   g_end_r1 = LATE_WB_ADDR;
   traced(mask, path2, fn, armed);
   r = row_at(movei_pc);
   CHECK(r >= 0 && strtoul(cell(r, "rn"), NULL, 16) == LATE_WB_DATA
         && want[0] && !strcmp(cell(r, "disasm"), want),
         "%s: an end-of-RAM movei the load data overwrote shows the immediate "
         "it read ('%s', want '%s', rn=%s)", cpu, r >= 0 ? cell(r, "disasm") : "",
         want, r >= 0 ? cell(r, "rn") : "");
}

/* The rows of a slice of `budget` cycles that ran until the budget was
 * spent: the loop stops after the instruction that takes it to zero or
 * below, so the cycles before the last row fall short of the budget and
 * the last row reaches it -- if the rows are what the loop charged. */
static void check_slice_total(const char *what, long budget)
{
   long before_last, total;
   if (nrows < 2)
   {
      CHECK(0, "%s: rows recorded (%d)", what, nrows);
      return;
   }
   before_last = num(nrows - 1, "clock");
   total = before_last + num(nrows - 1, "cycles");
   CHECK(before_last < budget && total >= budget,
         "%s: rows add up to the slice: %ld < %ld <= %ld (%d rows)",
         what, before_last, budget, total, nrows);
}

/* A slice of `budget` cycles on a program that never halts. */
static long g_budget;
static void gpu_slice(void)
{
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + PROG_OFF, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 1, 1);
   p_GPUExec((int32_t)g_budget);
}
static void dsp_slice(void)
{
   p_DSPWriteLong(DSP_PC_ADDR, DSP_RAM_BASE + PROG_OFF, 1);
   p_DSPWriteLong(DSP_CTRL_ADDR, 1, 1);
   p_DSPExec((int32_t)g_budget);
}

/* mem column of every row, from the last read_csv. */
static long g_mem[MAX_ROWS], g_score[MAX_ROWS];
static void keep_mem(void)
{
   int r;
   for (r = 0; r < nrows; r++)
   {
      g_mem[r] = num(r, "mem");
      g_score[r] = num(r, "score");
   }
}

#define LOAD(sym) do { *(void **)&p_##sym = dlsym(h, #sym); \
   if (!p_##sym) { fprintf(stderr, "Missing: %s (build with TEST_EXPORTS=1)\n", #sym); return 1; } } while (0)

int main(void)
{
   void *h;
   uint8_t *rom;
   struct retro_game_info game;
   uint64_t before[5];
   uint32_t ref_gpu[4], ref_dsp[4];
   int k;

   printf("=== instruction trace through the GPU/DSP exec loops (#1323) ===\n");
   h = dlopen("./" CORE_FILENAME, RTLD_NOW);
   if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
   LOAD(retro_init); LOAD(retro_deinit); LOAD(retro_set_environment);
   LOAD(retro_set_video_refresh); LOAD(retro_set_audio_sample);
   LOAD(retro_set_audio_sample_batch); LOAD(retro_set_input_poll);
   LOAD(retro_set_input_state); LOAD(retro_load_game); LOAD(retro_unload_game);
   LOAD(GPUReset); LOAD(GPUExec); LOAD(GPUWriteLong); LOAD(GPUWriteWord);
   LOAD(GPUReadLong); LOAD(GPUPipeTimingReset);
   LOAD(DSPReset); LOAD(DSPExec); LOAD(DSPWriteLong); LOAD(DSPReadLong);
   LOAD(DSPGetRAM); LOAD(DSPPipeTimingReset);
   LOAD(instr_trace_configure); LOAD(instr_trace_frame_begin); LOAD(instr_trace_frame_end);
   LOAD(gpu_reg_bank_0); LOAD(dsp_reg_bank_0); LOAD(vjs);
   LOAD(instrTraceGPU); LOAD(instrTraceDSP);
   LOAD(riscClockScalePct); LOAD(GPUClockScaleReset); LOAD(DSPClockScaleReset);
   for (k = 0; k < 5; k++)
   {
      char name[64];
      snprintf(name, sizeof(name), "gpu_pipe_stall_%s", KINDS[k]);
      gctr[k] = (uint64_t *)dlsym(h, name);
      snprintf(name, sizeof(name), "dsp_pipe_stall_%s", KINDS[k]);
      dctr[k] = (uint64_t *)dlsym(h, name);
      if (!gctr[k] || !dctr[k]) { fprintf(stderr, "Missing stall counters\n"); return 1; }
   }

   p_retro_set_environment(environment);
   p_retro_set_video_refresh(video_refresh);
   p_retro_set_audio_sample(audio_sample);
   p_retro_set_audio_sample_batch(audio_batch);
   p_retro_set_input_poll(input_poll);
   p_retro_set_input_state(input_state);
   p_retro_init();
   rom = calloc(1, 131072);
   rom[0x404] = 0x00; rom[0x405] = 0x80; rom[0x406] = 0x20; rom[0x407] = 0x00;
   rom[0x2000] = 0x60; rom[0x2001] = 0xFE;
   memset(&game, 0, sizeof(game));
   game.path = "dummy.jag"; game.data = rom; game.size = 131072;
   if (!p_retro_load_game(&game)) { fprintf(stderr, "retro_load_game failed\n"); return 1; }

   /* ---- reference results, trace off ---------------------------------- */
   p_vjs->gpuPipelineTiming = true;
   build(GPU_CTRL_ADDR);
   gpu_prep(); gpu_go();
   memcpy(ref_gpu, p_gpu_reg_bank_0 + 1, sizeof(ref_gpu));
   build(DSP_CTRL_ADDR);
   dsp_prep(); dsp_go();
   memcpy(ref_dsp, p_dsp_reg_bank_0 + 1, sizeof(ref_dsp));

   /* ---- GPU, pipeline model on ----------------------------------------- */
   printf("-- GPU, Pipeline Timing on\n");
   build(GPU_CTRL_ADDR);
   gpu_prep();
   for (k = 0; k < 5; k++) before[k] = *gctr[k];
   traced(ITRACE_MASK_GPU, "/tmp/vj_itrace_core_gpu.csv", gpu_go, p_instrTraceGPU);
   check_rows("gpu", GPU_RAM_BASE, 1);
   check_hazards("gpu", GPU_RAM_BASE, gctr, before);
   CHECK(!memcmp(ref_gpu, p_gpu_reg_bank_0 + 1, sizeof(ref_gpu)),
         "gpu: same results traced and untraced");

   /* ---- DSP, pipeline model on (the timed loop) -------------------------- */
   printf("-- DSP, Pipeline Timing on\n");
   build(DSP_CTRL_ADDR);
   dsp_prep();
   for (k = 0; k < 5; k++) before[k] = *dctr[k];
   traced(ITRACE_MASK_DSP, "/tmp/vj_itrace_core_dsp.csv", dsp_go, p_instrTraceDSP);
   check_rows("dsp", DSP_RAM_BASE, 1);
   check_hazards("dsp", DSP_RAM_BASE, dctr, before);
   CHECK(!memcmp(ref_dsp, p_dsp_reg_bank_0 + 1, sizeof(ref_dsp)),
         "dsp: same results traced and untraced");

   /* ---- both, timing models off (untimed loops) ------------------------- */
   printf("-- GPU and DSP, timing models off\n");
   p_vjs->gpuPipelineTiming = false;
   build(GPU_CTRL_ADDR);
   gpu_prep();
   traced(ITRACE_MASK_GPU | ITRACE_MASK_DSP, "/tmp/vj_itrace_core_gpu0.csv", gpu_go,
          p_instrTraceGPU);
   check_rows("gpu", GPU_RAM_BASE, 0);
   build(DSP_CTRL_ADDR);
   dsp_prep();
   traced(ITRACE_MASK_GPU | ITRACE_MASK_DSP, "/tmp/vj_itrace_core_dsp0.csv", dsp_go,
          p_instrTraceDSP);
   check_rows("dsp", DSP_RAM_BASE, 0);
   CHECK(!memcmp(ref_dsp, p_dsp_reg_bank_0 + 1, sizeof(ref_dsp)),
         "dsp: same results on the armed untimed loop");

   /* ---- late load write-back, every loop -------------------------------- */
   {
      int pipe;
      for (pipe = 1; pipe >= 0; pipe--)
      {
         printf("-- late load write-back, Pipeline Timing %s\n", pipe ? "on" : "off");
         p_vjs->gpuPipelineTiming = pipe ? true : false;
         build_late_wb(GPU_CTRL_ADDR);
         gpu_prep();
         p_GPUWriteLong(LATE_WB_ADDR, LATE_WB_DATA, 1);
         traced(ITRACE_MASK_GPU, "/tmp/vj_itrace_core_gpu_lw.csv", gpu_go, p_instrTraceGPU);
         check_late_wb("gpu", GPU_RAM_BASE, p_gpu_reg_bank_0[2], p_gpu_reg_bank_0[3]);
         build_late_wb(DSP_CTRL_ADDR);
         dsp_prep();
         p_DSPWriteLong(LATE_WB_ADDR, LATE_WB_DATA, 1);
         traced(ITRACE_MASK_DSP, "/tmp/vj_itrace_core_dsp_lw.csv", dsp_go, p_instrTraceDSP);
         check_late_wb("dsp", DSP_RAM_BASE, p_dsp_reg_bank_0[2], p_dsp_reg_bank_0[3]);
         /* The same with the movei's immediate past the end of local RAM. */
         p_GPUWriteLong(LATE_WB_ADDR, LATE_WB_DATA, 1);
         check_end_movei("gpu (end of RAM)", GPU_RAM_BASE + END_LOAD_OFF(0x1000) + 2,
                         ITRACE_MASK_GPU, p_instrTraceGPU, gpu_end_movei,
                         "/tmp/vj_itrace_core_gpu_end.csv", GPU_RAM_BASE);
         check_end_movei("dsp (end of RAM)", DSP_RAM_BASE + END_LOAD_OFF(0x2000) + 2,
                         ITRACE_MASK_DSP, p_instrTraceDSP, dsp_end_movei,
                         "/tmp/vj_itrace_core_dsp_end.csv", DSP_RAM_BASE);
         p_GPUReset();
         p_DSPReset();
      }
   }

   /* ---- a non-stock RISC clock scale: rows = what the loop charged ------- */
   {
      int pct, n100 = 0, ok, r, sawext;
      g_budget = 300;
      p_vjs->gpuPipelineTiming = true;
      build_loads_then_loop();
      for (k = 0; k < 2; k++)
      {
         const char *cpu = k ? "dsp" : "gpu";
         for (pct = 100; pct <= 200; pct += 100)
         {
            char what[64], path[96];
            snprintf(what, sizeof(what), "%s at %d%% clock", cpu, pct);
            /* A new path per run: the same settings again are a no-op. */
            snprintf(path, sizeof(path), "/tmp/vj_itrace_core_scale_%s_%d.csv", cpu, pct);
            printf("-- %s, Pipeline Timing on, loads then a loop\n", what);
            *p_riscClockScalePct = (uint32_t)pct;
            if (k)
            {
               dsp_prep();
               p_DSPClockScaleReset();
               p_DSPWriteLong(LATE_WB_ADDR, LATE_WB_DATA, 1);
               traced(ITRACE_MASK_DSP, path, dsp_slice, p_instrTraceDSP);
            }
            else
            {
               gpu_prep();
               p_GPUClockScaleReset();
               p_GPUWriteLong(LATE_WB_ADDR, LATE_WB_DATA, 1);
               traced(ITRACE_MASK_GPU, path, gpu_slice, p_instrTraceGPU);
            }
            check_slice_total(what, g_budget);
            for (r = 0, ok = 1; r < nrows; r++)
            {
               long parts = num(r, "score") + num(r, "raw") + num(r, "port")
                          + num(r, "flags") + num(r, "extra") + num(r, "mem")
                          + num(r, "branch") + num(r, "other");
               if (num(r, "cycles") != num(r, "base") + num(r, "wait")
                   || parts != num(r, "wait"))
                  ok = 0;
            }
            CHECK(ok, "%s: cycles = base + wait = base + parts", what);
            if (pct == 100)
            {
               keep_mem();
               n100 = nrows;
            }
            else
            {
               /* The first rows are the same instructions at both scales:
                * the wall-time part of each wait doubles, nothing else.
                * The add after the load waits only on the load's data,
                * which is wall time (charged through the bus stall). */
               for (r = 0, ok = 1, sawext = 0; r < 6 && r < nrows && r < n100; r++)
               {
                  if (num(r, "mem") != 2 * g_mem[r]) ok = 0;
                  if (num(r, "score") < g_score[r]) ok = 0;
                  if (g_score[r] > 0 && num(r, "score") == 2 * g_score[r]) sawext = 1;
               }
               CHECK(sawext, "%s: the wait on an external load's data is charged "
                     "twice the stock clock's cycles", what);
               CHECK(ok, "%s: mem doubles, no part shrinks", what);
            }
         }
      }
      *p_riscClockScalePct = 100;
      p_GPUClockScaleReset();
      p_DSPClockScaleReset();
      p_GPUReset();
      p_DSPReset();
   }

   /* ---- idle skip on: a traced idle loop is not fast-forwarded ------------ */
   {
      g_budget = 600;
      p_vjs->gpuPipelineTiming = false;
      p_vjs->riscIdleSkip = true;
      build_idle_loop();
      printf("-- idle skip on, GPU idle loop traced\n");
      gpu_prep();
      traced(ITRACE_MASK_GPU, "/tmp/vj_itrace_core_idle.csv", gpu_slice, p_instrTraceGPU);
      check_slice_total("gpu idle loop", g_budget);
      printf("-- idle skip on, DSP idle loop traced (armed untimed loop)\n");
      dsp_prep();
      traced(ITRACE_MASK_DSP, "/tmp/vj_itrace_core_idle_dsp.csv", dsp_slice, p_instrTraceDSP);
      check_slice_total("dsp idle loop", g_budget);
      p_vjs->riscIdleSkip = false;
      p_GPUReset();
      p_DSPReset();
   }

   p_retro_unload_game();

   /* ---- a load that fails after check_variables() opened the trace ------ */
   printf("-- a failed disc load closes the trace\n");
   {
      struct retro_game_info bad;
      memset(&bad, 0, sizeof(bad));
      bad.path = "/nonexistent-dir/vj_itrace_no_such_disc.cue";
      setenv("VJ_INSTR_TRACE", "/tmp/vj_itrace_core_failed_load.csv", 1);
      itrace_log[0] = '\0';
      CHECK(!p_retro_load_game(&bad), "loading a missing disc fails");
      unsetenv("VJ_INSTR_TRACE");
      CHECK(strstr(itrace_log, "recording") != NULL,
            "the options opened the trace before the disc was tried: %s", itrace_log);
      /* Closed before its window ran: an empty trace, not a whole one. */
      CHECK(strstr(itrace_log, "stopped before its window ended") != NULL
            && strstr(itrace_log, "wrote 0 instructions") == NULL,
            "and the failed load closed it as cut short: %s", itrace_log);
      remove("/tmp/vj_itrace_core_failed_load.csv");
      remove("/tmp/vj_itrace_core_failed_load.csv.part");
   }

   /* ---- the option on, but no directory to write to ----------------------- */
   printf("-- the trace option with no save or system directory warns\n");
   {
      struct retro_game_info bad;
      memset(&bad, 0, sizeof(bad));
      bad.path = "/nonexistent-dir/vj_itrace_no_such_disc.cue";
      g_trace_opt = "gpu";
      g_no_dirs = 1;
      itrace_log[0] = '\0';
      CHECK(!p_retro_load_game(&bad), "loading a missing disc fails");
      g_trace_opt = NULL;
      g_no_dirs = 0;
      CHECK(strstr(itrace_log, "no save or system directory") != NULL
            && strstr(itrace_log, "not recorded") != NULL,
            "a selected trace with nowhere to go says so: %s", itrace_log);
   }

   /* ---- VJ_INSTR_TRACE too long: refused, not the option's default ------- */
   printf("-- an overlong VJ_INSTR_TRACE is refused, not replaced by the default path\n");
   {
      struct retro_game_info bad;
      char longpath[1200];
      const char *def = "/tmp/virtualjaguar-instr-trace.csv";
      memset(&bad, 0, sizeof(bad));
      bad.path = "/nonexistent-dir/vj_itrace_no_such_disc.cue";
      memset(longpath, 'a', sizeof(longpath) - 1);
      memcpy(longpath, "/tmp/", 5);
      longpath[sizeof(longpath) - 1] = '\0';
      remove(def);
      g_trace_opt = "gpu";
      setenv("VJ_INSTR_TRACE", longpath, 1);
      itrace_log[0] = '\0';
      CHECK(!p_retro_load_game(&bad), "loading a missing disc fails");
      unsetenv("VJ_INSTR_TRACE");
      g_trace_opt = NULL;
      CHECK(strstr(itrace_log, "recording") == NULL && !file_exists(def),
            "the option's default path is not written: %s", itrace_log);
      CHECK(strstr(itrace_log, "VJ_INSTR_TRACE is too long") != NULL,
            "the too-long path is reported: %s", itrace_log);
      remove(def);
   }

   /* ---- VJ_INSTR_TRACE_PLAIN_ONLY: a link at the path is not followed ---- */
   printf("-- VJ_INSTR_TRACE_PLAIN_ONLY refuses a link at the trace path\n");
   {
      struct retro_game_info bad;
      const char *victim = "/tmp/vj_itrace_core_victim.txt";
      const char *link_path = "/tmp/vj_itrace_core_link.csv";
      char got[32] = "";
      FILE *v;
      memset(&bad, 0, sizeof(bad));
      bad.path = "/nonexistent-dir/vj_itrace_no_such_disc.cue";
      remove(link_path);
      v = fopen(victim, "w");
      if (v) { fputs("keep\n", v); fclose(v); }
      CHECK(v && symlink(victim, link_path) == 0, "plant a link at the trace path");
      setenv("VJ_INSTR_TRACE", link_path, 1);
      setenv("VJ_INSTR_TRACE_PLAIN_ONLY", "1", 1);
      itrace_log[0] = '\0';
      CHECK(!p_retro_load_game(&bad), "loading a missing disc fails");
      unsetenv("VJ_INSTR_TRACE");
      unsetenv("VJ_INSTR_TRACE_PLAIN_ONLY");
      v = fopen(victim, "r");
      if (v) { if (!fgets(got, sizeof(got), v)) got[0] = '\0'; fclose(v); }
      CHECK(!strcmp(got, "keep\n"), "the link's target is untouched ('%s')", got);
      CHECK(strstr(itrace_log, "recording") == NULL
            && strstr(itrace_log, "not a plain file") != NULL,
            "the link is refused: %s", itrace_log);
      remove(link_path);
      remove(victim);
   }

   p_retro_deinit();
   free(rom);
   printf("=== %d passed, %d failed ===\n", passes, fails);
   return fails ? 1 : 0;
}
