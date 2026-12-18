/* test_gpu_ops.c -- GPU instruction set verification.
 * Each test writes a short GPU program, executes it, and checks results
 * via register banks and GPU RAM.
 *
 * Build: cc -o test/test_gpu_ops test/test_gpu_ops.c -ldl
 * Usage: ./test/test_gpu_ops
 *
 * GPU-specific opcodes (different from DSP):
 *  32  sat8      33  sat16     42  loadp     48  storep
 *  62  sat24     63  pack/unpack
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include "../libretro-common/include/libretro.h"
#include "../src/core/hotspot.h"
/* struct regstruct only (regs.remainingCycles); the core's `regs` is
 * reached through dlsym. */
#include "../src/m68000/cpudefs.h"

#ifdef __APPLE__
#define CORE_FILENAME "virtualjaguar_libretro.dylib"
#elif defined(_WIN32)
#define CORE_FILENAME "virtualjaguar_libretro.dll"
#else
#define CORE_FILENAME "virtualjaguar_libretro.so"
#endif

#define GPU_FLAGS_ADDR   0xF02100
#define GPU_CTRL_ADDR    0xF02114
#define GPU_PC_ADDR      0xF02110
#define GPU_RAM_BASE     0xF03000
#define GPU_RAM_SIZE     0x1000

#define GPUGO    0x001

#define OP(opc, r1, r2) ((uint16_t)(((opc)<<10)|((r1)<<5)|(r2)))

#define OP_ADD(rs, rd)    OP(0, rs, rd)
#define OP_ADDC(rs, rd)   OP(1, rs, rd)
#define OP_ADDQ(n, rd)    OP(2, n, rd)
#define OP_ADDQT(n, rd)   OP(3, n, rd)
#define OP_SUB(rs, rd)    OP(4, rs, rd)
#define OP_SUBC(rs, rd)   OP(5, rs, rd)
#define OP_SUBQ(n, rd)    OP(6, n, rd)
#define OP_SUBQT(n, rd)   OP(7, n, rd)
#define OP_NEG(rd)        OP(8, 0, rd)
#define OP_AND(rs, rd)    OP(9, rs, rd)
#define OP_OR(rs, rd)     OP(10, rs, rd)
#define OP_XOR(rs, rd)    OP(11, rs, rd)
#define OP_NOT(rs, rd)    OP(12, rs, rd)
#define OP_BTST(n, rd)    OP(13, n, rd)
#define OP_BSET(n, rd)    OP(14, n, rd)
#define OP_BCLR(n, rd)    OP(15, n, rd)
#define OP_MULT(rs, rd)   OP(16, rs, rd)
#define OP_IMULT(rs, rd)  OP(17, rs, rd)
#define OP_IMULTN(rs, rd) OP(18, rs, rd)
#define OP_RESMAC(rd)     OP(19, 0, rd)
#define OP_IMACN(rs, rd)  OP(20, rs, rd)
#define OP_DIV(rs, rd)    OP(21, rs, rd)
#define OP_ABS(rd)        OP(22, 0, rd)
#define OP_SH(rs, rd)     OP(23, rs, rd)
#define OP_SHLQ(n, rd)    OP(24, 32-(n), rd)
#define OP_SHRQ(n, rd)    OP(25, (n), rd)
#define OP_SHA(rs, rd)    OP(26, rs, rd)
#define OP_SHARQ(n, rd)   OP(27, (n), rd)
#define OP_ROR(rs, rd)    OP(28, rs, rd)
#define OP_RORQ(n, rd)    OP(29, (n), rd)
#define OP_CMP(rs, rd)    OP(30, rs, rd)
#define OP_CMPQ(n, rd)    OP(31, n, rd)
#define OP_SAT8(rs, rd)   OP(32, rs, rd)
#define OP_SAT16(rs, rd)  OP(33, rs, rd)
#define OP_MOVE(rs, rd)   OP(34, rs, rd)
#define OP_MOVEQ(n, rd)   OP(35, n, rd)
#define OP_MOVETA(rs, rd) OP(36, rs, rd)
#define OP_MOVEFA(rs, rd) OP(37, rs, rd)
#define OP_LOAD(rs, rd)   OP(41, rs, rd)
#define OP_LOADP(rs, rd)  OP(42, rs, rd)
#define OP_STORE(ra, rv)  OP(47, ra, rv)
#define OP_STOREP(ra, rv) OP(48, ra, rv)
#define OP_MOVE_PC(rd)    OP(51, 0, rd)
#define OP_JUMP(cc, ra)   OP(52, ra, cc)
#define OP_JR(cc, off)    OP(53, (off)&0x1F, cc)
#define OP_NOP             OP(57, 0, 0)
#define OP_SAT24(rs, rd)  OP(62, rs, rd)
#define OP_PACK(n, rd)    OP(63, n, rd)

/* libretro function pointers */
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

static void *core_handle;
static uint32_t *p_gpu_pc;
static uint32_t *p_gpu_reg_bank_0;
static uint32_t *p_gpu_reg_bank_1;
static void (*p_GPUReset)(void);
static void (*p_GPUExec)(int32_t);
static void (*p_GPUWriteLong)(uint32_t, uint32_t, uint32_t);
static void (*p_GPUWriteWord)(uint32_t, uint16_t, uint32_t);
static uint32_t (*p_GPUReadLong)(uint32_t, uint32_t);
/* Optional (G_FLAGS retire window, #865): the tests that need them SKIP
 * when a core does not export them. */
static size_t (*p_GPUStateSave)(uint8_t *);
static size_t (*p_GPUStateLoad)(const uint8_t *);
static void (*p_GPUSetFlags)(uint32_t);
static void (*p_GPUUpdateRegisterBanks)(void);
static void (*p_GPUSetIRQLine)(int, int);

/* Stubs */
static void video_refresh(const void *d, unsigned w, unsigned h, size_t p)
{ (void)d;(void)w;(void)h;(void)p; }
static void audio_sample(int16_t l, int16_t r) { (void)l;(void)r; }
static size_t audio_batch(const int16_t *d, size_t f) { (void)d; return f; }
static void input_poll(void) {}
static int16_t input_state(unsigned p, unsigned d, unsigned i, unsigned id)
{ (void)p;(void)d;(void)i;(void)id; return 0; }

/* The first two "[hazard]" lines logged since hazard_lines_n was zeroed
 * (the #1309 log-stamp test). */
static char hazard_lines[2][512];
static unsigned hazard_lines_n;

static void log_printf(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   char line[512];
   if (level < RETRO_LOG_WARN) return;
   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   if (strncmp(line, "[hazard]", 8) == 0 && hazard_lines_n < 2)
      memcpy(hazard_lines[hazard_lines_n++], line, sizeof(line));
   fputs(line, stderr);
}
static struct retro_log_callback log_cb = { log_printf };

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
      *(const char **)data = "/tmp";
      return true;
   case RETRO_ENVIRONMENT_GET_VARIABLE: {
      struct retro_variable *var = (struct retro_variable *)data;
      if (var->key && strcmp(var->key, "virtualjaguar_bios") == 0)
         { var->value = "disabled"; return true; }
      if (var->key && strcmp(var->key, "virtualjaguar_usefastblitter") == 0)
         { var->value = "enabled"; return true; }
      var->value = NULL;
      return false;
   }
   default: return false;
   }
}

static int passes = 0, fails = 0;
#define PASS(msg, ...) do { printf("  PASS: " msg "\n", ##__VA_ARGS__); passes++; } while(0)
#define FAIL(msg, ...) do { printf("  FAIL: " msg "\n", ##__VA_ARGS__); fails++; } while(0)

/* --- GPU RAM helpers (via memory-mapped writes) --- */
static void gw16(uint16_t off, uint16_t v) {
   p_GPUWriteWord(GPU_RAM_BASE + off, v, 1);
}
static void gw32(uint16_t off, uint32_t v) {
   p_GPUWriteLong(GPU_RAM_BASE + off, v, 1);
}
static uint32_t gr32(uint16_t off) {
   return p_GPUReadLong(GPU_RAM_BASE + off, 1);
}
static void gwmovei(uint16_t off, uint32_t imm, uint8_t rd) {
   gw16(off, OP(38, 0, rd));
   gw16(off+2, imm & 0xFFFF);
   gw16(off+4, (imm>>16) & 0xFFFF);
}

static void prep(void) {
   uint32_t i;
   p_GPUReset();
   for (i = 0; i < GPU_RAM_SIZE; i += 2)
      gw16(i, OP_NOP);
   for (i = 0; i < 32; i++)
      p_gpu_reg_bank_0[i] = p_gpu_reg_bank_1[i] = 0;
}

static void run(int32_t cycles) {
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0x100, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
   p_GPUExec(cycles);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
}

#define REG(n) p_gpu_reg_bank_0[(n)]

/* ============================================================ */
/* Arithmetic (shared with DSP, verify GPU implementation)      */
/* ============================================================ */

static void test_add(void)
{
   printf("\n--- ADD ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(10, 0));
   gw16(0x102, OP_MOVEQ(20, 1));
   gw16(0x104, OP_ADD(0, 1));
   run(20);
   if (REG(1) == 30) PASS("10+20=30");
   else FAIL("10+20=%u (expected 30)", REG(1));
}

static void test_addc(void)
{
   printf("\n--- ADDC ---\n");
   prep();
   gwmovei(0x100, 0xFFFFFFFF, 0);
   gw16(0x106, OP_MOVEQ(1, 1));
   gw16(0x108, OP_ADD(1, 0));
   gw16(0x10A, OP_MOVEQ(5, 2));
   gw16(0x10C, OP_MOVEQ(10, 3));
   gw16(0x10E, OP_ADDC(2, 3));
   run(40);
   if (REG(3) == 16) PASS("5+10+carry=16");
   else FAIL("5+10+carry=%u (expected 16)", REG(3));
}

static void test_addq(void)
{
   printf("\n--- ADDQ ---\n");
   prep();
   gw16(0x100, OP_ADDQ(5, 0));
   run(10);
   if (REG(0) == 5) PASS("addq #5 -> 5");
   else FAIL("addq -> %u (expected 5)", REG(0));

   prep();
   gw16(0x100, OP_MOVEQ(10, 0));
   gw16(0x102, OP_ADDQ(0, 0));
   run(10);
   if (REG(0) == 42) PASS("addq #0(=32) -> 42");
   else FAIL("addq #0(=32) -> %u (expected 42)", REG(0));
}

static void test_sub(void)
{
   printf("\n--- SUB ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(5, 0));
   gw16(0x102, OP_MOVEQ(20, 1));
   gw16(0x104, OP_SUB(0, 1));
   run(20);
   if (REG(1) == 15) PASS("20-5=15");
   else FAIL("20-5=%u (expected 15)", REG(1));
}

static void test_neg(void)
{
   printf("\n--- NEG ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(5, 0));
   gw16(0x102, OP_NEG(0));
   run(10);
   if (REG(0) == (uint32_t)-5) PASS("neg 5 = -5");
   else FAIL("neg 5 = %08X (expected FFFFFFFB)", REG(0));
}

/* Logic */

static void test_and(void)
{
   printf("\n--- AND ---\n");
   prep();
   gwmovei(0x100, 0xFF00FF00, 0);
   gwmovei(0x106, 0x0F0F0F0F, 1);
   gw16(0x10C, OP_AND(0, 1));
   run(30);
   if (REG(1) == 0x0F000F00) PASS("AND = 0x0F000F00");
   else FAIL("AND = %08X (expected 0F000F00)", REG(1));
}

static void test_or(void)
{
   printf("\n--- OR ---\n");
   prep();
   gwmovei(0x100, 0xF0F00000, 0);
   gwmovei(0x106, 0x0F0F0000, 1);
   gw16(0x10C, OP_OR(0, 1));
   run(30);
   if (REG(1) == 0xFFFF0000) PASS("OR = 0xFFFF0000");
   else FAIL("OR = %08X (expected FFFF0000)", REG(1));
}

static void test_xor(void)
{
   printf("\n--- XOR ---\n");
   prep();
   gwmovei(0x100, 0xFFFF0000, 0);
   gwmovei(0x106, 0xFF00FF00, 1);
   gw16(0x10C, OP_XOR(0, 1));
   run(30);
   if (REG(1) == 0x00FFFF00) PASS("XOR = 0x00FFFF00");
   else FAIL("XOR = %08X (expected 00FFFF00)", REG(1));
}

static void test_not(void)
{
   printf("\n--- NOT ---\n");
   prep();
   gwmovei(0x100, 0xAAAA5555, 0);
   gw16(0x106, OP_NOT(0, 0));
   run(20);
   if (REG(0) == 0x5555AAAA) PASS("NOT 0xAAAA5555 = 0x5555AAAA");
   else FAIL("NOT = %08X (expected 5555AAAA)", REG(0));
}

/* Bit ops */

static void test_bset(void)
{
   printf("\n--- BSET ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(0, 0));
   gw16(0x102, OP_BSET(5, 0));
   run(10);
   if (REG(0) == 32) PASS("bset #5 -> 32");
   else FAIL("bset -> %u (expected 32)", REG(0));
}

static void test_bclr(void)
{
   printf("\n--- BCLR ---\n");
   prep();
   gwmovei(0x100, 0xFF, 0);
   gw16(0x106, OP_BCLR(3, 0));
   run(20);
   if (REG(0) == 0xF7) PASS("bclr #3, 0xFF -> 0xF7");
   else FAIL("bclr -> %02X (expected F7)", REG(0));
}

/* Multiply / Divide */

static void test_mult(void)
{
   printf("\n--- MULT ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(7, 0));
   gw16(0x102, OP_MOVEQ(6, 1));
   gw16(0x104, OP_MULT(0, 1));
   run(20);
   if (REG(1) == 42) PASS("7*6=42");
   else FAIL("7*6=%u (expected 42)", REG(1));
}

static void test_imult(void)
{
   printf("\n--- IMULT ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(7, 0));
   gw16(0x102, OP_MOVEQ(6, 1));
   gw16(0x104, OP_IMULT(0, 1));
   run(20);
   if (REG(1) == 42) PASS("imult 7*6=42");
   else FAIL("imult 7*6=%d (expected 42)", (int32_t)REG(1));
}

static void test_div(void)
{
   printf("\n--- DIV ---\n");
   prep();
   gwmovei(0x100, 100, 1);
   gw16(0x106, OP_MOVEQ(7, 0));
   gw16(0x108, OP_DIV(0, 1));
   run(40);
   if (REG(1) == 14) PASS("100/7=14");
   else FAIL("100/7=%u (expected 14)", REG(1));

   /* Divisor above $80000000: the 33-bit working value of DIVIDE.NET
    * (#895).  The old 32-bit loop gave $F9A9342A here. */
   prep();
   gwmovei(0x100, 0xFCC00000u, 1);
   gwmovei(0x106, 0xFCC00000u, 0);
   gw16(0x10C, OP_DIV(0, 1));
   run(40);
   if (REG(1) == 1) PASS("$FCC00000/$FCC00000=1");
   else FAIL("$FCC00000/$FCC00000=%08X (expected 1)", REG(1));
}

static void test_abs(void)
{
   printf("\n--- ABS ---\n");
   prep();
   gwmovei(0x100, (uint32_t)-42, 0);
   gw16(0x106, OP_ABS(0));
   run(20);
   if (REG(0) == 42) PASS("abs(-42)=42");
   else FAIL("abs(-42)=%d (expected 42)", (int32_t)REG(0));
}

/* Shifts */

static void test_sh(void)
{
   printf("\n--- SH ---\n");
   prep();
   gwmovei(0x100, (uint32_t)-2, 0);
   gw16(0x106, OP_MOVEQ(5, 1));
   gw16(0x108, OP_SH(0, 1));
   run(30);
   if (REG(1) == 20) PASS("sh left 5<<2=20");
   else FAIL("sh left 5<<2=%u (expected 20)", REG(1));
}

static void test_shlq(void)
{
   printf("\n--- SHLQ ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(1, 0));
   gw16(0x102, OP_SHLQ(4, 0));
   run(10);
   if (REG(0) == 16) PASS("shlq #4, 1 -> 16");
   else FAIL("shlq -> %u (expected 16)", REG(0));
}

static void test_shrq(void)
{
   printf("\n--- SHRQ ---\n");
   prep();
   gwmovei(0x100, 0x80, 0);
   gw16(0x106, OP_SHRQ(3, 0));
   run(20);
   if (REG(0) == 0x10) PASS("shrq #3, 0x80 -> 0x10");
   else FAIL("shrq -> %08X (expected 10)", REG(0));
}

static void test_sha(void)
{
   printf("\n--- SHA ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(2, 0));
   gwmovei(0x102, (uint32_t)-16, 1);
   gw16(0x108, OP_SHA(0, 1));
   run(30);
   if (REG(1) == (uint32_t)-4) PASS("sha right -16>>2=-4");
   else FAIL("sha -> %08X (expected FFFFFFFC)", REG(1));
}

static void test_sharq(void)
{
   printf("\n--- SHARQ ---\n");
   prep();
   gwmovei(0x100, (uint32_t)-16, 0);
   gw16(0x106, OP_SHARQ(2, 0));
   run(20);
   if (REG(0) == (uint32_t)-4) PASS("sharq #2, -16 -> -4");
   else FAIL("sharq -> %08X (expected FFFFFFFC)", REG(0));
}

static void test_ror(void)
{
   printf("\n--- ROR ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(4, 0));
   gwmovei(0x102, 0x12345678, 1);
   gw16(0x108, OP_ROR(0, 1));
   run(30);
   if (REG(1) == 0x81234567) PASS("ror 4, 0x12345678 -> 0x81234567");
   else FAIL("ror -> %08X (expected 81234567)", REG(1));
}

static void test_rorq(void)
{
   printf("\n--- RORQ ---\n");
   prep();
   gwmovei(0x100, 0x12345678, 0);
   gw16(0x106, OP_RORQ(8, 0));
   run(20);
   if (REG(0) == 0x78123456) PASS("rorq #8 -> 0x78123456");
   else FAIL("rorq -> %08X (expected 78123456)", REG(0));
}

/* Compare */

static void test_cmp(void)
{
   printf("\n--- CMP ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(10, 0));
   gw16(0x102, OP_MOVEQ(10, 1));
   gw16(0x104, OP_CMP(0, 1));
   run(20);
   if (REG(0) == 10 && REG(1) == 10) PASS("CMP leaves operands unchanged");
   else FAIL("CMP modified operands: R0=%u R1=%u", REG(0), REG(1));
}

/* Data movement */

static void test_move(void)
{
   printf("\n--- MOVE ---\n");
   prep();
   gwmovei(0x100, 42, 0);
   gw16(0x106, OP_MOVE(0, 1));
   run(20);
   if (REG(1) == 42) PASS("move R0(42) -> R1=42");
   else FAIL("move -> R1=%u (expected 42)", REG(1));
}

static void test_moveq(void)
{
   printf("\n--- MOVEQ ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(31, 0));
   run(10);
   if (REG(0) == 31) PASS("moveq #31 -> 31");
   else FAIL("moveq -> %u (expected 31)", REG(0));
}

static void test_movei(void)
{
   printf("\n--- MOVEI ---\n");
   prep();
   gwmovei(0x100, 0xDEADBEEF, 0);
   run(20);
   if (REG(0) == 0xDEADBEEF) PASS("movei #$DEADBEEF");
   else FAIL("movei -> %08X (expected DEADBEEF)", REG(0));
}

/* movei's immediate is read straight from gpu_ram_8 when both words lie in
 * local RAM (#1137); #1139 rewrote the upper bound so a pc near 0xFFFFFFFF
 * cannot wrap into that path.  Two placements at the end of the 4 KB pin
 * the bound from both sides.  The exec loop does one instruction per call
 * here (every GPU opcode costs 1 cycle in gpu_opcode_cycles), so the word
 * after local RAM is never fetched as an opcode.
 *   A: opcode at $FFA, immediate at $FFC/$FFE -- the last position the fast
 *      path may take (pc == GPU_WORK_RAM_BASE + 0xFFC after the opcode).
 *   B: opcode at $FFE, immediate at $1000/$1002 -- one word past the end,
 *      so it must take the general path.  A bound off by one in the other
 *      direction reads gpu_ram_8[0x1000..0x1003]; the sanitizer CI job
 *      (ASan on this suite) is what turns that into a failure.
 * A pc of 0xFFFFFFFC itself cannot be exercised: the opcode fetched there
 * goes through JaguarReadWord, which masks to 24 bits and lands in unmapped
 * space, so no movei can be made to execute at that address. */
static void test_movei_ram_end(void)
{
   printf("\n--- MOVEI at the end of local RAM ---\n");
   prep();
   gwmovei(0xFFA, 0xC0FFEE42, 3);
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0xFFA, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
   p_GPUExec(1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   if (REG(3) == 0xC0FFEE42 && *p_gpu_pc == GPU_RAM_BASE + 0x1000)
      PASS("immediate in the last two words: R3=$%08X pc=$%08X", REG(3), *p_gpu_pc);
   else
      FAIL("immediate in the last two words: R3=$%08X (expected C0FFEE42) pc=$%08X (expected %08X)",
           REG(3), *p_gpu_pc, GPU_RAM_BASE + 0x1000);

   prep();
   gw16(0xFFE, OP(38, 0, 4));
   REG(4) = 0x12345678;
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0xFFE, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
   p_GPUExec(1);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   if (*p_gpu_pc == GPU_RAM_BASE + 0x1004)
      PASS("immediate past the end takes the general path: R4=$%08X pc=$%08X", REG(4), *p_gpu_pc);
   else
      FAIL("immediate past the end: pc=$%08X (expected %08X)", *p_gpu_pc, GPU_RAM_BASE + 0x1004);
}

static void test_moveta_movefa(void)
{
   printf("\n--- MOVETA/MOVEFA ---\n");
   prep();
   gwmovei(0x100, 77, 0);
   gw16(0x106, OP_MOVETA(0, 0));
   p_gpu_reg_bank_1[1] = 88;
   gw16(0x108, OP_MOVEFA(1, 2));
   run(30);
   if (p_gpu_reg_bank_1[0] == 77) PASS("moveta: alt_R0 = 77");
   else FAIL("moveta: alt_R0 = %u (expected 77)", p_gpu_reg_bank_1[0]);
   if (REG(2) == 88) PASS("movefa: R2 = 88");
   else FAIL("movefa: R2 = %u (expected 88)", REG(2));
}

/* Memory */

static void test_load_store(void)
{
   printf("\n--- LOAD/STORE ---\n");
   prep();
   gwmovei(0x100, GPU_RAM_BASE + 0x900, 10);
   gwmovei(0x106, 0xCAFEBABE, 0);
   gw16(0x10C, OP_STORE(10, 0));
   gw16(0x10E, OP_MOVEQ(0, 0));
   gw16(0x110, OP_LOAD(10, 0));
   run(40);
   if (REG(0) == 0xCAFEBABE) PASS("store+load: 0xCAFEBABE");
   else FAIL("store+load: %08X (expected CAFEBABE)", REG(0));
}

/* Every long-store addressing form must force long alignment in GPU local
 * RAM (issue #866).  MiSTer's GPU gateware drives the local RAM row from
 * dataddr[11:2] only (rtl/jaguar_common/gpu_mem.v: ram_addr[11:2]), so
 * A1:A0 are dropped whatever the opcode.  Ruiner Pinball patches movei
 * immediates with a store (r15+rn) at a word-aligned address. */
#define OP_STORE_R14_IMM(n, rd) OP(49, n, rd)
#define OP_STORE_R15_IMM(n, rd) OP(50, n, rd)
#define OP_STORE_R14_REG(rm, rd) OP(60, rm, rd)
#define OP_STORE_R15_REG(rm, rd) OP(61, rm, rd)

static void store_align_case(const char *name, int form)
{
   const uint32_t X = GPU_RAM_BASE + 0x900;
   uint32_t r10 = X + 2, r14 = 0, r15 = 0, expect_off = 0;
   uint16_t insn = 0;

   switch (form) {
   case 0: insn = OP_STORE(10, 0);          expect_off = 0; break;
   case 1: r14 = X + 2; insn = OP_STORE_R14_IMM(1, 0);  expect_off = 4; break;
   case 2: r15 = X + 2; insn = OP_STORE_R15_IMM(1, 0);  expect_off = 4; break;
   case 3: r14 = X;     insn = OP_STORE_R14_REG(11, 0); expect_off = 0; break;
   default: r15 = X;    insn = OP_STORE_R15_REG(11, 0); expect_off = 0; break;
   }

   prep();
   gw32(0x900, 0x11111111);
   gw32(0x904, 0x22222222);
   gw32(0x908, 0x33333333);
   gwmovei(0x100, 0xCAFEBABE, 0);
   gwmovei(0x106, r10, 10);
   gwmovei(0x10C, 2, 11);
   gwmovei(0x112, r14, 14);
   gwmovei(0x118, r15, 15);
   gw16(0x11E, insn);
   run(100);
   if (gr32(0x900 + expect_off) == 0xCAFEBABE
       && gr32(0x900 + (expect_off ? 0 : 4)) == (expect_off ? 0x11111111u : 0x22222222u)
       && gr32(0x908) == 0x33333333u)
      PASS("%s to word-aligned address lands long-aligned", name);
   else
      FAIL("%s: [900]=%08X [904]=%08X [908]=%08X (CAFEBABE at +%u expected)",
           name, gr32(0x900), gr32(0x904), gr32(0x908), expect_off);
}

static void test_store_alignment(void)
{
   printf("\n--- STORE alignment in GPU local RAM (#866) ---\n");
   store_align_case("store (rn)", 0);
   store_align_case("store (r14+n)", 1);
   store_align_case("store (r15+n)", 2);
   store_align_case("store (r14+rn)", 3);
   store_align_case("store (r15+rn)", 4);
}

static void test_move_pc(void)
{
   printf("\n--- MOVE_PC ---\n");
   prep();
   gw16(0x100, OP_MOVE_PC(0));
   run(10);
   if (REG(0) == GPU_RAM_BASE + 0x100) PASS("move_pc -> $%06X", GPU_RAM_BASE + 0x100);
   else FAIL("move_pc -> %08X (expected %08X)", REG(0), GPU_RAM_BASE + 0x100);
}

/* Control flow */

static void test_jr(void)
{
   printf("\n--- JR ---\n");
   prep();
   gw16(0x100, OP_JR(0, 2));
   gw16(0x102, OP_NOP);
   gw16(0x104, OP_MOVEQ(7, 0));
   gw16(0x106, OP_MOVEQ(25, 0));
   run(20);
   if (REG(0) == 25) PASS("jr skipped to moveq #25");
   else FAIL("jr: R0=%u (expected 25)", REG(0));
}

static void test_jump(void)
{
   printf("\n--- JUMP ---\n");
   prep();
   gwmovei(0x100, GPU_RAM_BASE + 0x200, 10);
   gw16(0x106, OP_JUMP(0, 10));
   gw16(0x108, OP_NOP);
   gw16(0x10A, OP_MOVEQ(3, 0));
   gw16(0x200, OP_MOVEQ(19, 0));
   run(30);
   if (REG(0) == 19) PASS("jump to $%06X: R0=19", GPU_RAM_BASE + 0x200);
   else FAIL("jump: R0=%u (expected 19)", REG(0));
}

/* Hot-spot profiler (#1314): a taken jr/jump runs its delay slot inline,
 * inside the branch handler, where the exec loop's hook never sees it --
 * so the slot must be counted by the handler, at its own PC.  Optional:
 * SKIPs on a core that does not export the profiler. */
struct VJSettingsPrefix {          /* see test/test_gpu_interleave.c */
   bool hardwareTypeNTSC;
   bool useJaguarBIOS;
   bool useFastBlitter;
   bool blitterTiming;
   bool gpuPipelineTiming;
};
static struct VJSettingsPrefix *p_vjs;
static void (*p_GPUPipeTimingReset)(void);
static int (*p_hotspot_configure)(const struct HotspotConfig *, hotspot_log_t);
static void (*p_hotspot_shutdown)(void);
static uint64_t (*p_hotspot_count)(int, uint32_t, uint64_t *);

static int hotspot_on(void)
{
   struct HotspotConfig hc;

   if (!p_hotspot_configure || !p_hotspot_shutdown || !p_hotspot_count)
      return 0;
   memset(&hc, 0, sizeof(hc));
   hc.out_mask = HOTSPOT_OUT_LOG;           /* no log callback: no output */
   return p_hotspot_configure(&hc, NULL);
}

static void test_hotspot_delay_slots(void)
{
   uint64_t body, br, slot;

   printf("\n--- hot-spot profiler: delay slots ---\n");
   if (!hotspot_on())
   {
      printf("  SKIP: core does not export the hot-spot profiler\n");
      return;
   }

   /* jr loop: addq r2 / jr -> body / addq r1 in the slot. */
   prep();
   gw16(0x100, OP_ADDQ(1, 2));
   gw16(0x102, OP_JR(0, -2));
   gw16(0x104, OP_ADDQ(1, 1));
   run(200);
   body = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x100, NULL);
   br   = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x102, NULL);
   slot = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x104, NULL);
   if (REG(1) > 0 && slot == REG(1) && br == REG(1) && body == REG(2))
      PASS("jr: slot counted %llu times = its addq ran %u times",
           (unsigned long long)slot, REG(1));
   else
      FAIL("jr: body %llu br %llu slot %llu, r1=%u r2=%u", (unsigned long long)body,
           (unsigned long long)br, (unsigned long long)slot, REG(1), REG(2));
   p_hotspot_shutdown();

   /* jump loop through a register, the slot again an addq. */
   hotspot_on();
   prep();
   gwmovei(0x100, GPU_RAM_BASE + 0x106, 10);
   gw16(0x106, OP_ADDQ(1, 2));
   gw16(0x108, OP_JUMP(0, 10));
   gw16(0x10A, OP_ADDQ(1, 1));
   run(200);
   br   = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x108, NULL);
   slot = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x10A, NULL);
   if (REG(1) > 0 && slot == REG(1) && br == REG(1))
      PASS("jump: slot counted %llu times = its addq ran %u times",
           (unsigned long long)slot, REG(1));
   else
      FAIL("jump: br %llu slot %llu, r1=%u", (unsigned long long)br,
           (unsigned long long)slot, REG(1));
   p_hotspot_shutdown();

   /* Under the pipeline model a taken jr costs 3 dead refill ticks (R13):
    * the slot's own issue ticks and stalls are not the branch's. */
   if (!p_vjs)
   {
      printf("  SKIP: pipeline-timed case (core does not export vjs)\n");
      return;
   }
   p_vjs->gpuPipelineTiming = true;
   if (p_GPUPipeTimingReset)
      p_GPUPipeTimingReset();
   hotspot_on();
   prep();
   gw16(0x100, OP_ADDQ(1, 2));
   gw16(0x102, OP_JR(0, -2));
   gw16(0x104, OP_ADDQ(1, 1));
   run(200);
   {
      uint64_t br_stall, slot_stall;

      br   = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x102, &br_stall);
      slot = p_hotspot_count(HOTSPOT_GPU, GPU_RAM_BASE + 0x104, &slot_stall);
      if (REG(1) > 0 && slot == REG(1) && br == REG(1) && br_stall == 3u * br)
         PASS("timed jr: slot counted %llu times, branch charged only its "
              "refill (%llu ticks)", (unsigned long long)slot,
              (unsigned long long)br_stall);
      else
         FAIL("timed jr: br %llu (stall %llu, expected 3 each) slot %llu "
              "(stall %llu), r1=%u", (unsigned long long)br,
              (unsigned long long)br_stall, (unsigned long long)slot,
              (unsigned long long)slot_stall, REG(1));
   }
   p_hotspot_shutdown();
   p_vjs->gpuPipelineTiming = false;
   if (p_GPUPipeTimingReset)
      p_GPUPipeTimingReset();
}

static void test_nop(void)
{
   printf("\n--- NOP ---\n");
   prep();
   gw16(0x100, OP_MOVEQ(5, 0));
   gw16(0x102, OP_NOP);
   gw16(0x104, OP_NOP);
   run(20);
   if (REG(0) == 5) PASS("NOPs don't modify registers");
   else FAIL("NOP corrupted R0=%u", REG(0));
}

/* ============================================================ */
/* GPU-specific opcodes                                         */
/* ============================================================ */

static void test_sat8(void)
{
   printf("\n--- SAT8 (GPU-specific) ---\n");
   prep();
   /* sat8: clamp to [0, 255]. Operates on RN. */
   gwmovei(0x100, 500, 0);
   gw16(0x106, OP_SAT8(0, 0));
   run(20);
   if (REG(0) == 255) PASS("sat8(500)=255");
   else FAIL("sat8(500)=%u (expected 255)", REG(0));

   prep();
   gwmovei(0x100, (uint32_t)-5, 0);
   gw16(0x106, OP_SAT8(0, 0));
   run(20);
   if (REG(0) == 0) PASS("sat8(-5)=0");
   else FAIL("sat8(-5)=%u (expected 0)", REG(0));

   prep();
   gw16(0x100, OP_MOVEQ(17, 0));
   gw16(0x102, OP_SAT8(0, 0));
   run(10);
   if (REG(0) == 17) PASS("sat8(17)=17 (passthrough)");
   else FAIL("sat8(17)=%u (expected 17)", REG(0));
}

static void test_sat16(void)
{
   printf("\n--- SAT16 (GPU-specific) ---\n");
   prep();
   /* sat16: clamp to [0, 65535]. Operates on RN. */
   gwmovei(0x100, 100000, 0);
   gw16(0x106, OP_SAT16(0, 0));
   run(20);
   if (REG(0) == 65535) PASS("sat16(100000)=65535");
   else FAIL("sat16(100000)=%u (expected 65535)", REG(0));

   prep();
   gwmovei(0x100, (uint32_t)-1, 0);
   gw16(0x106, OP_SAT16(0, 0));
   run(20);
   if (REG(0) == 0) PASS("sat16(-1)=0");
   else FAIL("sat16(-1)=%u (expected 0)", REG(0));

   prep();
   gwmovei(0x100, 1000, 0);
   gw16(0x106, OP_SAT16(0, 0));
   run(20);
   if (REG(0) == 1000) PASS("sat16(1000)=1000 (passthrough)");
   else FAIL("sat16(1000)=%u (expected 1000)", REG(0));
}

static void test_sat24(void)
{
   printf("\n--- SAT24 (GPU-specific) ---\n");
   prep();
   /* sat24: clamp to [0, 0xFFFFFF]. Operates on RN. */
   gwmovei(0x100, 0x01000001, 0);
   gw16(0x106, OP_SAT24(0, 0));
   run(20);
   if (REG(0) == 0xFFFFFF) PASS("sat24(0x01000001)=0xFFFFFF");
   else FAIL("sat24(0x01000001)=%08X (expected FFFFFF)", REG(0));

   prep();
   gwmovei(0x100, (uint32_t)-1, 0);
   gw16(0x106, OP_SAT24(0, 0));
   run(20);
   if (REG(0) == 0) PASS("sat24(-1)=0");
   else FAIL("sat24(-1)=%08X (expected 0)", REG(0));

   prep();
   gwmovei(0x100, 0x123456, 0);
   gw16(0x106, OP_SAT24(0, 0));
   run(20);
   if (REG(0) == 0x123456) PASS("sat24(0x123456) passthrough");
   else FAIL("sat24=%08X (expected 123456)", REG(0));
}

static void test_pack(void)
{
   printf("\n--- PACK/UNPACK (GPU-specific) ---\n");
   prep();
   /* pack (RM=0): extracts bits from 32-bit value.
    * Result = ((val >> 10) & 0xF000) | ((val >> 5) & 0x0F00) | (val & 0xFF)
    * For 0x7C00_3E00_1F = val with R=31,G=31,B=31 in 15-bit positions:
    * Actually, test with a known value. */
   gwmovei(0x100, 0x001F03E0, 0);
   gw16(0x106, OP_PACK(0, 0));
   run(20);
   /* pack: ((val >> 10) & 0xF000) | ((val >> 5) & 0x0F00) | (val & 0xFF)
    *     val = 0x001F03E0
    *     (val >> 10) = 0x000007C0, & 0xF000 = 0x0000
    *     (val >> 5)  = 0x0000F81F, & 0x0F00 = 0x0800
    *     val & 0xFF  = 0xE0
    *     result = 0x0000 | 0x0800 | 0x00E0 = 0x08E0
    */
   if (REG(0) == 0x000008E0) PASS("pack(0x001F03E0)=0x000008E0");
   else FAIL("pack(0x001F03E0)=%08X (expected 000008E0)", REG(0));

   /* unpack (RM=1): reverse of pack */
   prep();
   gwmovei(0x100, 0x00001234, 0);
   gw16(0x106, OP_PACK(1, 0));
   run(20);
   /* unpack: ((val & 0xF000) << 10) | ((val & 0x0F00) << 5) | (val & 0xFF)
    *     val = 0x1234
    *     (val & 0xF000) = 0x1000, << 10 = 0x00400000
    *     (val & 0x0F00) = 0x0200, << 5 = 0x00004000
    *     val & 0xFF = 0x34
    *     result = 0x00400000 | 0x00004000 | 0x34 = 0x00404034
    */
   if (REG(0) == 0x00404034) PASS("unpack(0x1234)=0x00404034");
   else FAIL("unpack(0x1234)=%08X (expected 00404034)", REG(0));
}

/* NORMI = (index of the top set bit) - 23: the right shift that normalises
 * the value as an IEEE single (JTRM v8 p.52), as TOM's ARITH.NET encodes
 * it; a zero source gives -32.  The old expectation (9 for $80000000)
 * normalised to bit 22 and was one too high; Club Drive's clip-corner
 * table lookup depends on the exact value (#611). */
static void normi_case(uint32_t in, int32_t want)
{
   prep();
   gwmovei(0x100, in, 0);
   gw16(0x106, OP(56, 0, 1));  /* normi R0, R1 */
   run(20);
   if ((int32_t)REG(1) == want) PASS("normi(0x%08X)=%d", in, want);
   else FAIL("normi(0x%08X)=%d (expected %d)", in, (int32_t)REG(1), want);
}

static void test_normi(void)
{
   printf("\n--- NORMI ---\n");
   normi_case(0x80000000u,   8);
   normi_case(0x01000000u,   1);
   normi_case(0x00800000u,   0);
   normi_case(0x00FFFFFFu,   0);
   normi_case(0x00400000u,  -1);
   normi_case(0x00000080u, -16);
   normi_case(0x00000002u, -22);
   normi_case(0x00000001u, -23);
   normi_case(0x00000000u, -32);
}

/* ============================================================ */
/* G_FLAGS store retire window (#865)                           */
/* ============================================================ */

/* A GPU-issued store to G_FLAGS does not retire until the instruction
 * behind it is already past Read Operands (JTRM v8 p.59: "writing a value
 * to the flag bits and making use of those flag bits in the following
 * instruction will not work properly due to pipe-lining effects").  When
 * the store flips REGPAGE, the ONE instruction behind it still reads AND
 * writes the old bank, and the one after that uses the new bank.  The GPU
 * port of test_dsp_unit Tests 17-21 (#853). */

#define G_IMASK    0x0008u
#define G_INT_ENA0 0x0010u
#define G_REGPAGE  0x4000u
#define REG1(n)    p_gpu_reg_bank_1[(n)]

/* NOP-filled RAM, all registers zero, bank 0 live (host write), bank-0
 * r1 = G_FLAGS and bank-0 r0 = REGPAGE. */
static void flags_bank_setup(void)
{
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   REG(0) = G_REGPAGE;
   REG(1) = GPU_FLAGS_ADDR;
}

static void gw_idle(uint16_t off)
{
   gw16(off, OP_JR(0, -1));       /* jr T,self */
   gw16(off + 2, OP_NOP);
}

static void go_from_100(void)
{
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0x100, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
}

static void test_flags_store_bank_movei(void)
{
   printf("\n--- G_FLAGS store retire window: movei behind the store ---\n");
   flags_bank_setup();
   /* $F03100 store r0,(r1)       ; G_FLAGS = REGPAGE (bank 0 -> 1)
    * $F03102 movei #$11111111,r5  ; in flight: OLD bank (0)
    * $F03108 movei #$22222222,r6  ; past the window: NEW bank (1) */
   gw16(0x100, OP_STORE(1, 0));
   gwmovei(0x102, 0x11111111, 5);
   gwmovei(0x108, 0x22222222, 6);
   gw_idle(0x10E);
   run(12);

   if (REG(5) == 0x11111111 && REG1(5) == 0)
      PASS("movei behind the G_FLAGS store wrote the pre-store bank (bank-0 r5)");
   else
      FAIL("movei behind the store: bank0 r5=$%08X bank1 r5=$%08X (expected bank 0)",
           REG(5), REG1(5));
   if (REG1(6) == 0x22222222 && REG(6) == 0)
      PASS("next instruction, past the window, wrote the new bank (bank-1 r6)");
   else
      FAIL("instruction after the window: bank0 r6=$%08X bank1 r6=$%08X (expected bank 1)",
           REG(6), REG1(6));
}

static void test_flags_store_bank_move(void)
{
   printf("\n--- G_FLAGS store retire window: source operand ---\n");
   flags_bank_setup();
   REG(2)  = 0xAAAA0000;
   REG1(2) = 0xBBBB0000;
   /* store r0,(r1); move r2,r7 (old bank in and out); move r2,r8 (new) */
   gw16(0x100, OP_STORE(1, 0));
   gw16(0x102, OP_MOVE(2, 7));
   gw16(0x104, OP_MOVE(2, 8));
   gw_idle(0x106);
   run(12);

   if (REG(7) == 0xAAAA0000 && REG1(7) == 0)
      PASS("move behind the store read and wrote the pre-store bank");
   else
      FAIL("move behind the store: bank0 r7=$%08X bank1 r7=$%08X (expected bank0 = $AAAA0000)",
           REG(7), REG1(7));
   if (REG1(8) == 0xBBBB0000 && REG(8) == 0)
      PASS("move after the window read and wrote the new bank");
   else
      FAIL("move after the window: bank0 r8=$%08X bank1 r8=$%08X (expected bank1 = $BBBB0000)",
           REG(8), REG1(8));
}

static void test_flags_store_then_jump(void)
{
   printf("\n--- G_FLAGS store retire window: store; jump ---\n");
   flags_bank_setup();
   REG(3)  = GPU_RAM_BASE + 0x200;   /* the real target */
   REG1(3) = GPU_RAM_BASE + 0x300;   /* the wrong one */
   /* store r0,(r1); jump T,(r3); moveq #9,r4 (delay slot) */
   gw16(0x100, OP_STORE(1, 0));
   gw16(0x102, OP_JUMP(0, 3));
   gw16(0x104, OP_MOVEQ(9, 4));
   gw16(0x200, OP_MOVEQ(7, 5));
   gw_idle(0x202);
   gw16(0x300, OP_MOVEQ(13, 5));
   gw_idle(0x302);
   run(12);

   if (REG1(5) == 7)
      PASS("jump behind the store took its target from the pre-store bank");
   else
      FAIL("jump target: bank0 r5=%u bank1 r5=%u (expected bank1 r5 = 7 from $F03200)",
           REG(5), REG1(5));
   if (REG1(4) == 9 && REG(4) == 0)
      PASS("jump delay slot (second instruction behind the store) wrote the new bank");
   else
      FAIL("jump delay slot: bank0 r4=%u bank1 r4=%u (expected bank 1)",
           REG(4), REG1(4));
}

static void test_jump_with_flags_store_in_slot(void)
{
   printf("\n--- G_FLAGS store retire window: jump; store in the delay slot ---\n");
   flags_bank_setup();
   REG(15) = GPU_RAM_BASE + 0x200;
   /* jump T,(r15); store r0,(r1) (delay slot); target: movei #$33333333,r6 */
   gw16(0x100, OP_JUMP(0, 15));
   gw16(0x102, OP_STORE(1, 0));
   gwmovei(0x200, 0x33333333, 6);
   gw_idle(0x206);
   run(12);

   if (REG1(6) == 0x33333333 && REG(6) == 0)
      PASS("branch target after a delay-slot G_FLAGS store wrote the new bank");
   else
      FAIL("branch target: bank0 r6=$%08X bank1 r6=$%08X (expected bank 1)",
           REG(6), REG1(6));
}

/* virtualjaguar_hw_hazards (src/core/settings.h): 0 off, 1 warn, 2 strict */
static uint32_t *p_hwHazards;

/* The Doom-shaped return under the hazard checks (JTRM v8 p.140): off and
 * warn keep the target in the new bank; strict runs it once in the old
 * bank, the instruction after it in the new.  Returns the target's bank,
 * or -1. */
static int flags_slot_run(uint32_t mode)
{
   *p_hwHazards = mode;
   flags_bank_setup();
   REG(15) = GPU_RAM_BASE + 0x200;
   gw16(0x100, OP_JUMP(0, 15));
   gw16(0x102, OP_STORE(1, 0));
   gwmovei(0x200, 0x33333333, 6);
   gwmovei(0x206, 0x44444444, 7);
   gw_idle(0x20C);
   run(16);
   *p_hwHazards = 0;
   if (REG1(7) != 0x44444444 || REG(7) != 0)
      return -1;
   if (REG(6) == 0x33333333 && REG1(6) == 0)
      return 0;
   if (REG1(6) == 0x33333333 && REG(6) == 0)
      return 1;
   return -1;
}

static void test_jump_flags_slot_hazards(void)
{
   int r;

   printf("\n--- G_FLAGS store in the delay slot under the hazard checks (JTRM v8 p.140) ---\n");
   if (!p_hwHazards) {
      printf("  SKIP: hwHazards not exported\n");
      return;
   }
   r = flags_slot_run(1);
   if (r == 1)
      PASS("warn: the branch target still lands in the new bank");
   else
      FAIL("warn: target bank %d (expected 1, the new bank)", r);
   r = flags_slot_run(2);
   if (r == 0)
      PASS("strict: the branch target runs once in the old bank, the next in the new");
   else
      FAIL("strict: target bank %d (expected 0, the old bank)", r);
   r = flags_slot_run(0);
   if (r == 1)
      PASS("off: unchanged (new bank)");
   else
      FAIL("off: target bank %d (expected 1)", r);
}

/* Per-instruction hazard checks (#1309).  gpu_hazard_places[kind] counts
 * the places logged since GPUReset: 2 move/moveq over a pending result
 * (bug 13), 3 register write between two mmults, 4 mmult with an external
 * load pending, 5 GO with the G_FLAGS enables never written. */
static uint32_t *p_gpu_hazard_places;
#define OP_DIV_(rs, rd)  OP(21, rs, rd)
#define OP_MMULT(rs, rd) OP(54, rs, rd)

/* movei #100,r0 / moveq #7,r1 / div r1,r0 / moveq #3,r0, under `mode`.
 * Returns r0. */
static uint32_t div_moveq_run(uint32_t mode)
{
   *p_hwHazards = mode;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 100, 0);
   gw16(0x106, OP_MOVEQ(7, 1));
   gw16(0x108, OP_DIV_(1, 0));
   gw16(0x10A, OP_MOVEQ(3, 0));
   gw_idle(0x10C);
   run(40);
   *p_hwHazards = 0;
   return REG(0);
}

static void test_risc_hazards_1309(void)
{
   uint32_t r;

   printf("\n--- hazard checks: bug 13, mmult, stale enables (#1309) ---\n");
   if (!p_hwHazards || !p_gpu_hazard_places) {
      printf("  SKIP: hwHazards / gpu_hazard_places not exported\n");
      return;
   }

   /* bug 13 after a divide: off and warn leave the moveq's value, strict
    * lets the quotient land last. */
   r = div_moveq_run(0);
   if (r == 3 && p_gpu_hazard_places[2] == 0)
      PASS("off: div then moveq to its register -> 3, nothing logged");
   else
      FAIL("off: r0=%u logged=%u (expected 3, 0)", r, p_gpu_hazard_places[2]);
   r = div_moveq_run(1);
   if (r == 3 && p_gpu_hazard_places[2] == 1)
      PASS("warn: div then moveq logged once, result unchanged (3)");
   else
      FAIL("warn: r0=%u logged=%u (expected 3, 1)", r, p_gpu_hazard_places[2]);
   r = div_moveq_run(2);
   if (r == 14 && p_gpu_hazard_places[2] == 1)
      PASS("strict: the quotient (14) is written back after the moveq");
   else
      FAIL("strict: r0=%u logged=%u (expected 14, 1)", r, p_gpu_hazard_places[2]);

   /* bug 13 after a local load; and move rN,rN (reads it) is not one */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw32(0x800, 0x12345678);
   gwmovei(0x100, GPU_RAM_BASE + 0x800, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MOVEQ(1, 3));
   gw16(0x10A, OP_LOAD(2, 4));
   gw16(0x10C, OP_MOVE(4, 4));
   gw_idle(0x10E);
   run(40);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[2] == 1 && REG(3) == 1 && REG(4) == 0x12345678)
      PASS("warn: load then moveq logged; load then move rN,rN not");
   else
      FAIL("load/moveq: logged=%u r3=$%08X r4=$%08X (expected 1, 1, $12345678)",
           p_gpu_hazard_places[2], REG(3), REG(4));

   /* register write between two mmults: straight line logs, a jr between
    * does not, and a store (no register written) does not */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw16(0x100, OP_MMULT(0, 4));
   gw16(0x102, OP_STORE(2, 5));      /* r2 = 0: writes no register */
   gw16(0x104, OP_MMULT(0, 6));
   gw16(0x106, OP_ADDQ(1, 5));
   gw16(0x108, OP_MMULT(0, 7));      /* <- logged */
   gw16(0x10A, OP_ADDQ(1, 5));
   gw16(0x10C, OP_JR(0, 1));         /* jr T,+1 (over the nop) */
   gw16(0x10E, OP_NOP);
   gw16(0x110, OP_NOP);
   gw16(0x112, OP_MMULT(0, 8));      /* jump between: not logged */
   gw_idle(0x114);
   REG(2) = GPU_RAM_BASE + 0xC00;
   run(60);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[3] == 1)
      PASS("warn: one register write between two mmults logged");
   else
      FAIL("mmult write: logged=%u (expected 1)", p_gpu_hazard_places[3]);

   /* mmult right after an external load */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 0x1000, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MMULT(0, 4));
   gw_idle(0x10A);
   run(40);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[4] == 1)
      PASS("warn: mmult behind an external load logged");
   else
      FAIL("mmult ext load: logged=%u (expected 1)", p_gpu_hazard_places[4]);

   /* GO with G_FLAGS never written since reset, then after a write */
   *p_hwHazards = 1;
   prep();
   gw_idle(0x100);
   run(8);
   r = p_gpu_hazard_places[5];
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw_idle(0x100);
   run(8);
   *p_hwHazards = 0;
   if (r == 1 && p_gpu_hazard_places[5] == 0)
      PASS("warn: GO with G_FLAGS never written logged; after a write not");
   else
      FAIL("stale enables: logged %u then %u (expected 1, 0)", r,
           p_gpu_hazard_places[5]);
}

/* ---- #1317 review fixes ---- */

/* p_vjs (struct VJSettingsPrefix) and p_GPUPipeTimingReset are declared
 * with the hot-spot tests above; only gpuPipelineTiming is touched. */
static void (*p_GPUBeginSlice)(uint32_t);
static int32_t (*p_GPUSliceRemaining)(void);
static void (*p_GPUSyncToM68K)(void);
static int (*p_m68k_cycles_run)(void);
static struct regstruct *p_regs;

/* The first [hazard] line's cycle stamp after running the review test's
 * load / moveq program from $100 for 9 cycles (-1 if none was logged). */
static double load_moveq_stamp(void)
{
   double c = -1.0;
   hazard_lines[0][0] = 0;
   hazard_lines_n = 0;
   run(9);
   sscanf(hazard_lines[0], "[hazard] GPU $%*x (cycle %lf", &c);
   return c;
}

static void load_moveq_prog(void)
{
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw32(0x800, 0x12345678);
   gwmovei(0x100, GPU_RAM_BASE + 0x800, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MOVEQ(1, 3));          /* the hazard */
   gw_idle(0x10A);
   gw_idle(0x200);
}

/* movei #100,r0 / moveq #7,r1 / div r1,r0 / moveq #3,r0 / idle at $100,
 * started (GO) but not run. */
static void div_moveq_prog(void)
{
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 100, 0);
   gw16(0x106, OP_MOVEQ(7, 1));
   gw16(0x108, OP_DIV_(1, 0));
   gw16(0x10A, OP_MOVEQ(3, 0));
   gw_idle(0x10C);
   go_from_100();
}

static void test_risc_hazards_review(void)
{
   static uint8_t stA[65536], stB1[65536], stB2[65536];
   size_t nA, nB1, nB2;
   uint32_t ref, r, pcAfter;
   double c1, c2;
   unsigned i1, i2;

   printf("\n--- hazard checks: review fixes (#1317) ---\n");
   if (!p_hwHazards || !p_gpu_hazard_places || !p_GPUStateSave
       || !p_GPUStateLoad || !p_GPUSetFlags || !p_GPUSetIRQLine
       || !p_GPUUpdateRegisterBanks) {
      printf("  SKIP: hazard / savestate / flags symbols not exported\n");
      return;
   }

   /* 1. Savestate (Codex P2): a slice whose budget ends on the divide.
    * The pair must not straddle the slice, and a state taken after it
    * must replay exactly like the uninterrupted run. */
   *p_hwHazards = 2;
   div_moveq_prog();
   p_GPUExec(3);                         /* movei, moveq, div */
   pcAfter = *p_gpu_pc;
   p_GPUExec(40);
   ref = REG(0);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   if (ref == 14 && pcAfter == GPU_RAM_BASE + 0x10C)
      PASS("strict: a slice ending on the divide runs the move too ($%06X), r0 = 14",
           pcAfter);
   else
      FAIL("strict slice end: pc=$%06X r0=%u (expected $F0310C, 14)", pcAfter, ref);

   div_moveq_prog();
   p_GPUExec(3);
   nA = p_GPUStateSave(stA);
   p_GPUExec(40);
   nB1 = p_GPUStateSave(stB1);
   REG(0) = 0xDEADBEEF;                  /* scribble, then rewind */
   p_GPUStateLoad(stA);
   p_GPUExec(40);
   nB2 = p_GPUStateSave(stB2);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   if (nB1 == nB2 && memcmp(stB1, stB2, nB1) == 0 && REG(0) == 14 && nA > 0)
      PASS("strict: save after the divide's slice, load, run -> same GPU state as uninterrupted");
   else
      FAIL("strict save/load diverged: r0=%u sizes %u/%u same=%d",
           REG(0), (unsigned)nB1, (unsigned)nB2,
           nB1 == nB2 && memcmp(stB1, stB2, nB1) == 0);

   /* ...and warn keeps the slice to its budget (emulation untouched). */
   *p_hwHazards = 1;
   div_moveq_prog();
   p_GPUExec(3);
   pcAfter = *p_gpu_pc;
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   if (pcAfter == GPU_RAM_BASE + 0x10A)
      PASS("warn: the slice still ends at its budget ($%06X)", pcAfter);
   else
      FAIL("warn slice end: pc=$%06X (expected $F0310A)", pcAfter);

   /* ...and so does strict when the next instruction is not a move into
    * the quotient's register (Qodo): moveq #3,r5 is not run early. */
   *p_hwHazards = 2;
   div_moveq_prog();
   gw16(0x10A, OP_MOVEQ(3, 5));
   REG(5) = 0;
   p_GPUExec(3);
   pcAfter = *p_gpu_pc;
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   if (pcAfter == GPU_RAM_BASE + 0x10A && REG(5) == 0)
      PASS("strict: divide then moveq r5 -- the slice ends at its budget ($%06X)", pcAfter);
   else
      FAIL("strict, unrelated next op: pc=$%06X r5=%u (expected $F0310A, 0)",
           pcAfter, REG(5));

   /* 2. History across a mode change (Qodo): a divide that ended a warn
    * slice is not the previous instruction for strict's fix-up. */
   *p_hwHazards = 1;
   div_moveq_prog();
   p_GPUExec(3);
   *p_hwHazards = 2;
   p_GPUExec(40);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   if (REG(0) == 3)
      PASS("warn -> strict between slices: the moveq stands (3)");
   else
      FAIL("warn -> strict: r0=%u (expected 3)", REG(0));

   /* ...nor across an off period that ran instructions. */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 100, 0);
   gw16(0x106, OP_MOVEQ(7, 1));
   gw16(0x108, OP_DIV_(1, 0));
   gw16(0x10A, OP_NOP);
   gw16(0x10C, OP_MOVEQ(3, 0));
   gw_idle(0x10E);
   go_from_100();
   p_GPUExec(3);                         /* ... div (warn) */
   *p_hwHazards = 0;
   p_GPUExec(1);                         /* nop, checks off */
   *p_hwHazards = 1;
   p_GPUExec(1);                         /* moveq #3,r0 */
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[2] == 0)
      PASS("warn, off, warn: a divide before the off period is not reported");
   else
      FAIL("off period: logged=%u (expected 0)", p_gpu_hazard_places[2]);

   /* ...nor across an interrupt: an IMASK-clearing store, the divide in
    * its hold-off slot, then interrupt 0 vectors; the handler's first
    * instruction overwrites the divide's register (same bank 0). */
   *p_hwHazards = 2;
   prep();
   gw16(0x000, OP_MOVEQ(3, 4));          /* handler: moveq #3,r4 */
   gw_idle(0x002);
   p_GPUSetFlags(G_IMASK | G_INT_ENA0);
   p_GPUUpdateRegisterBanks();
   REG(31) = GPU_RAM_BASE + 0xF00;
   REG(2)  = G_INT_ENA0;                 /* clears IMASK */
   REG(3)  = GPU_FLAGS_ADDR;
   REG(4)  = 100;
   REG(5)  = 7;
   gw16(0x100, OP_STORE(3, 2));
   gw16(0x102, OP_DIV_(5, 4));           /* masked: runs, then the vector */
   gw_idle(0x104);
   go_from_100();
   p_GPUSetIRQLine(0, 1);
   p_GPUExec(12);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   if (REG(4) == 3 && *p_gpu_pc < GPU_RAM_BASE + 0x10)
      PASS("strict: the handler's moveq after an interrupt is not undone (r4 = 3)");
   else
      FAIL("interrupt: r4=%u pc=$%06X (expected 3, in the vector)", REG(4), *p_gpu_pc);

   /* 3. Delay slots (Qodo): a divide in a taken jr's slot is the
    * instruction right before the target. */
   for (r = 1; r <= 2; r++)
   {
      *p_hwHazards = r;
      prep();
      p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
      gwmovei(0x100, 100, 0);
      gw16(0x106, OP_MOVEQ(7, 1));
      gw16(0x108, OP_JR(0, 1));          /* jr T,$10C (past the slot) */
      gw16(0x10A, OP_DIV_(1, 0));        /* slot */
      gw16(0x10C, OP_MOVEQ(3, 0));       /* target */
      gw_idle(0x10E);
      run(40);
      *p_hwHazards = 0;
      if (p_gpu_hazard_places[2] == 1 && REG(0) == (r == 2 ? 14u : 3u))
         PASS("%s: divide in a jr's delay slot, moveq at the target: logged, r0 = %u",
              r == 2 ? "strict" : "warn", REG(0));
      else
         FAIL("%s slot divide: logged=%u r0=%u (expected 1, %u)",
              r == 2 ? "strict" : "warn", p_gpu_hazard_places[2], REG(0),
              r == 2 ? 14u : 3u);
   }

   /* ...a move in the slot two instructions after a divide is not one
    * (the jr is between), and a slot load before a target mmult is. */
   *p_hwHazards = 2;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 100, 0);
   gw16(0x106, OP_MOVEQ(7, 1));
   gw16(0x108, OP_DIV_(1, 0));
   gw16(0x10A, OP_JR(0, 1));             /* jr T,$10E */
   gw16(0x10C, OP_MOVEQ(3, 0));          /* slot */
   gw_idle(0x10E);
   run(40);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[2] == 0 && REG(0) == 3)
      PASS("strict: divide; jr; moveq in the slot -> not reported, r0 = 3");
   else
      FAIL("divide; jr; slot moveq: logged=%u r0=%u (expected 0, 3)",
           p_gpu_hazard_places[2], REG(0));

   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gwmovei(0x100, 0x1000, 2);
   gw16(0x106, OP_JR(0, 1));             /* jr T,$10A */
   gw16(0x108, OP_LOAD(2, 3));           /* slot: external load */
   gw16(0x10A, OP_MMULT(0, 4));          /* target */
   gw_idle(0x10C);
   run(40);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[4] == 1)
      PASS("warn: external load in a jr's slot, mmult at the target logged");
   else
      FAIL("slot load / target mmult: logged=%u (expected 1)", p_gpu_hazard_places[4]);

   /* 4. Bank switch under the pipeline model (Qodo): a divide pending
    * in bank 0, a G_FLAGS store switching to bank 1, then a moveq to the
    * same register number in bank 1 -- not a write over that result. */
   if (p_vjs)
   {
      for (r = 0; r <= 1; r++)
      {
         *p_hwHazards = 1;
         p_vjs->gpuPipelineTiming = true;
         prep();
         if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
         p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
         REG(0) = 100;
         REG(1) = 7;
         REG(2) = r ? G_REGPAGE : 0;     /* r = 1: switch to bank 1 */
         REG(3) = GPU_FLAGS_ADDR;
         gw16(0x100, OP_DIV_(1, 0));
         gw16(0x102, OP_STORE(3, 2));
         gw16(0x104, OP_NOP);            /* store's hold-off slot */
         gw16(0x106, OP_MOVEQ(5, 0));
         gw_idle(0x108);
         run(40);
         p_vjs->gpuPipelineTiming = false;
         *p_hwHazards = 0;
         if (p_gpu_hazard_places[2] == (r ? 0u : 1u))
            PASS("warn, timed: divide pending, %s, moveq r0 -> %s",
                 r ? "bank switch" : "same bank", r ? "not logged" : "logged");
         else
            FAIL("timed %s: logged=%u (expected %u)", r ? "bank switch" : "same bank",
                 p_gpu_hazard_places[2], r ? 0u : 1u);
      }
   }
   else
      printf("  SKIP: vjs not exported (bank-switch check)\n");

   /* 5. A debugger write of G_FLAGS counts as written (Qodo). */
   *p_hwHazards = 1;
   prep();
   p_GPUSetFlags(G_INT_ENA0);
   gw_idle(0x100);
   run(8);
   *p_hwHazards = 0;
   if (p_gpu_hazard_places[5] == 0)
      PASS("warn: G_FLAGS set through GPUSetFlags, GO not reported");
   else
      FAIL("debugger flags: logged=%u (expected 0)", p_gpu_hazard_places[5]);

   /* 6. Log lines carry a cycle stamp (Qodo): two hazards in one slice,
    * the later one at a later cycle. */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw32(0x800, 0x12345678);
   gwmovei(0x100, GPU_RAM_BASE + 0x800, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MOVEQ(1, 3));          /* first hazard */
   gw16(0x10A, OP_NOP);
   gw16(0x10C, OP_NOP);
   gw16(0x10E, OP_LOAD(2, 4));
   gw16(0x110, OP_MOVEQ(1, 4));          /* second hazard */
   gw_idle(0x112);
   hazard_lines[0][0] = hazard_lines[1][0] = 0;
   hazard_lines_n = 0;
   run(9);
   *p_hwHazards = 0;
   c1 = c2 = -1.0;
   i1 = i2 = 0;
   sscanf(hazard_lines[0], "[hazard] GPU $%*x (cycle %lf, instruction %u)", &c1, &i1);
   sscanf(hazard_lines[1], "[hazard] GPU $%*x (cycle %lf, instruction %u)", &c2, &i2);
   if (hazard_lines_n == 2 && c1 >= 0.0 && c2 > c1 && i2 > i1)
      PASS("hazard lines carry a cycle: %.0f then %.0f", c1, c2);
   else
      FAIL("cycle stamp: '%s' / '%s' -> %.0f / %.0f (instr %u / %u)",
           hazard_lines[0], hazard_lines[1], c1, c2, i1, i2);

   /* 7. A GPU run outside any slice -- the Object Processor's inline run
    * from a halfline event, which is how these tests call GPUExec -- is
    * stamped at its own progress, not plus what a finished slice's 68K
    * syncs had spent (gpuSliceSpent, still set until the next slice). */
   if (p_GPUBeginSlice && p_GPUSliceRemaining && p_GPUSyncToM68K
       && p_m68k_cycles_run && p_regs)
   {
      int32_t initial, saved, left;
      *p_hwHazards = 1;
      load_moveq_prog();
      c1 = load_moveq_stamp();           /* no sync: the reference */
      load_moveq_prog();
      p_GPUBeginSlice(400);
      p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0x200, 1);
      p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
      saved   = p_regs->remainingCycles;
      initial = p_m68k_cycles_run() + saved;
      p_regs->remainingCycles = initial - 100;  /* the 68K is 100 cycles in */
      p_GPUSyncToM68K();                 /* -> the GPU runs 200 of the slice */
      p_regs->remainingCycles = saved;
      left = p_GPUSliceRemaining();
      p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
      c2 = load_moveq_stamp();           /* then an out-of-slice run */
      *p_hwHazards = 0;
      if (left == 200 && c1 >= 0.0 && c2 == c1)
         PASS("out-of-slice run after a slice's 68K sync: stamp %.0f, as without it",
              c2);
      else
         FAIL("out-of-slice stamp: synced %d of 400, %.0f vs %.0f without the sync",
              400 - left, c2, c1);
   }
   else
      printf("  SKIP: slice / m68k symbols not exported (out-of-slice stamp)\n");

   /* 7b. Qodo: the Object Processor runs the GPU inline in short steps
    * (GPUExec(16) in a loop) from one halfline event.  A hazard in a later
    * step is stamped after one in an earlier step, not from the same base. */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw32(0x800, 0x12345678);
   gwmovei(0x100, GPU_RAM_BASE + 0x800, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MOVEQ(1, 3));          /* first hazard */
   for (r = 0; r < 8; r++)
      gw16((uint16_t)(0x10A + 2 * r), OP_NOP);
   gw16(0x11A, OP_LOAD(2, 4));
   gw16(0x11C, OP_MOVEQ(1, 4));          /* second hazard, in a later step */
   gw_idle(0x11E);
   hazard_lines[0][0] = hazard_lines[1][0] = 0;
   hazard_lines_n = 0;
   p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0x100, 1);
   p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
   for (r = 0; r < 40 && hazard_lines_n < 2; r++)
      p_GPUExec(2);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   c1 = c2 = -1.0;
   sscanf(hazard_lines[0], "[hazard] GPU $%*x (cycle %lf", &c1);
   sscanf(hazard_lines[1], "[hazard] GPU $%*x (cycle %lf", &c2);
   if (hazard_lines_n == 2 && c1 >= 0.0 && c2 > c1)
      PASS("inline GPU steps from one event: stamps %.0f then %.0f", c1, c2);
   else
      FAIL("inline GPU steps: '%s' / '%s' -> %.0f / %.0f",
           hazard_lines[0], hazard_lines[1], c1, c2);

   /* 8. Bank attribution kept while the checks are off (Qodo): a divide
    * and a bank switch run with the option off, then it is turned on for
    * a moveq to the same register number in the other bank -- not a write
    * over that result.  Without a switch the same moveq is one.  r = 2:
    * the switch first, then a divide in the new bank, still pending when
    * the checks are turned on: the live bank's, so the moveq is one. */
   if (p_vjs && p_gpu_pc)
   {
      for (r = 0; r <= 2; r++)
      {
         int n;
         *p_hwHazards = 0;
         p_vjs->gpuPipelineTiming = true;
         prep();
         if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
         p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
         REG(0) = 100;
         REG(1) = 7;
         REG(2) = r ? G_REGPAGE : 0;
         REG(3) = GPU_FLAGS_ADDR;
         if (r == 2)
         {
            gw16(0x100, OP_STORE(3, 2)); /* to bank 1 */
            gw16(0x102, OP_NOP);
            gw16(0x104, OP_NOP);
            gw16(0x106, OP_DIV_(1, 0));  /* bank 1's r0 */
            gw16(0x108, OP_NOP);
            gw16(0x10A, OP_MOVEQ(5, 0));
            gw_idle(0x10C);
         }
         else
         {
            gw16(0x100, OP_DIV_(1, 0));
            gw16(0x102, OP_STORE(3, 2));
            gw16(0x104, OP_NOP);
            gw16(0x106, OP_MOVEQ(5, 0));
            gw_idle(0x108);
         }
         go_from_100();
         for (n = 0; n < 8 && *p_gpu_pc
                                 != GPU_RAM_BASE + (r == 2 ? 0x10A : 0x106);
              n++)
            p_GPUExec(1);                /* checks off: up to the moveq */
         *p_hwHazards = 1;
         p_GPUExec(1);                   /* checks on: the moveq */
         p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
         p_vjs->gpuPipelineTiming = false;
         *p_hwHazards = 0;
         if (p_gpu_hazard_places[2] == (r == 1 ? 0u : 1u))
            PASS("off, then warn: divide pending, %s, moveq r0 -> %s",
                 r == 2 ? "issued after a bank switch"
                 : r ? "bank switch" : "same bank",
                 r == 1 ? "not logged" : "logged");
         else
            FAIL("off then warn, %s: logged=%u (expected %u)",
                 r == 2 ? "divide after the switch"
                 : r ? "bank switch" : "same bank", p_gpu_hazard_places[2],
                 r == 1 ? 0u : 1u);
      }
   }
   else
      printf("  SKIP: vjs not exported (bank attribution while off)\n");

   /* 9. Savestate load and bank tags (Qodo): a divide is issued in bank 0
    * and still pending when a flags store switches to bank 1, which tags
    * it with bank 0.  Loading a state whose live bank is 0 must not read
    * that tag against the loaded program: its moveq r0 is not a write
    * over the earlier run's divide.  A divide the loaded program issues
    * itself is still reported. */
   if (p_vjs && p_gpu_pc)
   {
      static uint8_t st0[65536];
      unsigned before;
      int n;
      *p_hwHazards = 0;
      p_vjs->gpuPipelineTiming = true;
      prep();
      if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
      p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
      REG(0) = 100;
      REG(1) = 7;
      REG(2) = 0;                        /* the loaded program stays in bank 0 */
      REG(3) = GPU_FLAGS_ADDR;
      gw16(0x100, OP_DIV_(1, 0));
      gw16(0x102, OP_STORE(3, 2));
      gw16(0x104, OP_NOP);
      gw16(0x106, OP_MOVEQ(5, 0));
      gw_idle(0x108);
      p_GPUStateSave(st0);               /* bank 0, nothing pending */
      REG(2) = G_REGPAGE;                /* the run before the load switches */
      go_from_100();
      for (n = 0; n < 8 && *p_gpu_pc != GPU_RAM_BASE + 0x106; n++)
         p_GPUExec(1);                   /* div (bank 0), store -> bank 1, nop */
      p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
      p_GPUStateLoad(st0);               /* bank 0 live again, divide still pending */
      *p_hwHazards = 1;
      before = p_gpu_hazard_places[2];
      p_GPUWriteLong(GPU_PC_ADDR, GPU_RAM_BASE + 0x106, 1);
      p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
      p_GPUExec(1);                      /* the loaded program's moveq r0 */
      p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
      if (p_gpu_hazard_places[2] == before)
         PASS("savestate load: a divide from before the load, moveq r0 -> not logged");
      else
         FAIL("savestate load: the earlier run's divide was reported (%u -> %u)",
              before, p_gpu_hazard_places[2]);
      /* the loaded program's own divide, nop, moveq: reported */
      before = p_gpu_hazard_places[2];
      go_from_100();
      for (n = 0; n < 8 && *p_gpu_pc != GPU_RAM_BASE + 0x108; n++)
         p_GPUExec(1);
      p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
      p_vjs->gpuPipelineTiming = false;
      *p_hwHazards = 0;
      if (p_gpu_hazard_places[2] == before + 1)
         PASS("savestate load: the loaded program's own divide, moveq r0 -> logged");
      else
         FAIL("savestate load: own divide not reported (%u -> %u)",
              before, p_gpu_hazard_places[2]);
   }
   else
      printf("  SKIP: vjs not exported (savestate bank tags)\n");

   /* 10. Instruction count across a delay slot (Qodo): the liveness
    * counter leaves out a taken jr's inline slot, the log must not.
    * moveq at $108 is instruction 3 of the run, the moveq at the jr's
    * target $10E is instruction 6 (movei, load, moveq, jr, slot load). */
   *p_hwHazards = 1;
   prep();
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   gw32(0x800, 0x12345678);
   gwmovei(0x100, GPU_RAM_BASE + 0x800, 2);
   gw16(0x106, OP_LOAD(2, 3));
   gw16(0x108, OP_MOVEQ(1, 3));          /* first hazard */
   gw16(0x10A, OP_JR(0, 1));             /* jr T,$10E */
   gw16(0x10C, OP_LOAD(2, 4));           /* slot: local load into r4 */
   gw16(0x10E, OP_MOVEQ(1, 4));          /* target: second hazard */
   gw_idle(0x110);
   hazard_lines[0][0] = hazard_lines[1][0] = 0;
   hazard_lines_n = 0;
   run(12);
   *p_hwHazards = 0;
   i1 = i2 = 0;
   sscanf(hazard_lines[0], "[hazard] GPU $%*x (cycle %*f, instruction %u)", &i1);
   sscanf(hazard_lines[1], "[hazard] GPU $%*x (cycle %*f, instruction %u)", &i2);
   if (hazard_lines_n == 2 && i1 != 0 && i2 - i1 == 3)
      PASS("hazard lines count the delay slot: instruction %u then %u", i1, i2);
   else
      FAIL("delay-slot count: '%s' / '%s' -> instr %u / %u (expected +3)",
           hazard_lines[0], hazard_lines[1], i1, i2);

   /* 11. Strict, code in main RAM (Qodo): a slice ending on a divide runs
    * on past its budget only when the next instruction is a move into
    * the quotient's register, outside local RAM too.  div r1,r0 at
    * $4000, then moveq #3,r5 (unrelated) or moveq #3,r0 (owed). */
   for (r = 0; r <= 1; r++)
   {
      *p_hwHazards = 2;
      prep();
      p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
      REG(0) = 100;
      REG(1) = 7;
      REG(5) = 0;
      p_GPUWriteLong(0x4000, ((uint32_t)OP_DIV_(1, 0) << 16)
                     | (r ? OP_MOVEQ(3, 0) : OP_MOVEQ(3, 5)), 1);
      p_GPUWriteLong(0x4004, ((uint32_t)OP_JR(0, -1) << 16) | OP_NOP, 1);
      p_GPUWriteLong(GPU_PC_ADDR, 0x4000, 1);
      p_GPUWriteLong(GPU_CTRL_ADDR, GPUGO, 1);
      p_GPUExec(1);                      /* the divide's slice */
      pcAfter = *p_gpu_pc;
      p_GPUExec(40);
      p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
      *p_hwHazards = 0;
      if (r ? (pcAfter == 0x4004 && REG(0) == 14)
            : (pcAfter == 0x4002 && REG(5) == 3 && REG(0) == 14))
         PASS("strict, main RAM: divide then %s -> slice ends at $%06X",
              r ? "moveq r0 (owed)" : "moveq r5 (unrelated)", pcAfter);
      else
         FAIL("strict, main RAM, %s: pc=$%06X r0=%u r5=%u (expected $%06X)",
              r ? "moveq r0" : "moveq r5", pcAfter, REG(0), REG(5),
              r ? 0x4004u : 0x4002u);
   }

   /* 12. Strict, an interrupt vectored between a slice-ending divide and
    * the move behind it (Qodo): the divide is the IMASK-clearing store's
    * hold-off slot, so the vector is taken right after it.  The handler's
    * first instruction is left to the next slice. */
   *p_hwHazards = 2;
   prep();
   gw16(0x000, OP_MOVEQ(3, 4));          /* handler: moveq #3,r4 */
   gw_idle(0x002);
   p_GPUSetFlags(G_IMASK | G_INT_ENA0);
   p_GPUUpdateRegisterBanks();
   REG(31) = GPU_RAM_BASE + 0xF00;
   REG(2)  = G_INT_ENA0;                 /* clears IMASK */
   REG(3)  = GPU_FLAGS_ADDR;
   REG(4)  = 100;
   REG(5)  = 7;
   gw16(0x100, OP_STORE(3, 2));
   gw16(0x102, OP_DIV_(5, 4));
   gw16(0x104, OP_MOVEQ(3, 4));          /* would be owed without the vector */
   gw_idle(0x106);
   go_from_100();
   p_GPUSetIRQLine(0, 1);
   p_GPUExec(1);                         /* the store */
   p_GPUExec(1);                         /* the divide, then the vector */
   pcAfter = *p_gpu_pc;
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   *p_hwHazards = 0;
   if (pcAfter == GPU_RAM_BASE && REG(4) == 14)
      PASS("strict: interrupt after a slice-ending divide -- the handler waits (r4 = 14)");
   else
      FAIL("strict, interrupt after the divide: pc=$%06X r4=%u (expected $F03000, 14)",
           pcAfter, REG(4));

   /* 13. A divide in a taken jr's delay slot, one instruction, then a
    * moveq into its register (Qodo): with the pipeline model on, the
    * divide is still pending and is reported like any other. */
   if (p_vjs)
   {
      for (r = 0; r <= 1; r++)
      {
         *p_hwHazards = 1;
         p_vjs->gpuPipelineTiming = true;
         prep();
         if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
         p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
         REG(0) = 100;
         REG(1) = 7;
         gw16(0x100, OP_JR(0, 1));       /* jr T,$104 */
         gw16(0x102, OP_DIV_(1, 0));     /* slot */
         gw16(0x104, r ? OP_ADD(0, 2) : OP_NOP);   /* r = 1: reads r0 */
         gw16(0x106, OP_MOVEQ(3, 0));
         gw_idle(0x108);
         run(40);
         p_vjs->gpuPipelineTiming = false;
         *p_hwHazards = 0;
         if (p_gpu_hazard_places[2] == (r ? 0u : 1u))
            PASS("warn, timed: slot divide, %s, moveq r0 -> %s",
                 r ? "add r0 (waits for it)" : "nop", r ? "not logged" : "logged");
         else
            FAIL("timed slot divide, %s: logged=%u (expected %u)",
                 r ? "add r0" : "nop", p_gpu_hazard_places[2], r ? 0u : 1u);
      }

      /* The slot divide first waits for a pending divide into its
       * divisor: that wait comes before it issues, so it is still
       * running at the moveq two instructions past the branch (Codex). */
      *p_hwHazards = 1;
      p_vjs->gpuPipelineTiming = true;
      prep();
      if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
      p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
      REG(0) = 100;
      REG(1) = 70;
      REG(2) = 7;
      gw16(0x100, OP_DIV_(2, 1));        /* r1 = 70 / 7 */
      gw16(0x102, OP_JR(0, 2));          /* jr T,$108 */
      gw16(0x104, OP_DIV_(1, 0));        /* slot: waits for r1 */
      gw16(0x106, OP_NOP);               /* skipped */
      gw16(0x108, OP_NOP);
      gw16(0x10A, OP_MOVEQ(3, 0));
      gw_idle(0x10C);
      run(40);
      p_vjs->gpuPipelineTiming = false;
      *p_hwHazards = 0;
      if (p_gpu_hazard_places[2] == 1u)
         PASS("warn, timed: slot divide that waits for its divisor, nop, moveq r0 -> logged");
      else
         FAIL("timed slot divide after a wait: logged=%u (expected 1)",
              p_gpu_hazard_places[2]);

      /* The quotient is due 16 ticks after the divide issues, which is
       * after the branch's own tick and the slot's: a moveq at the last
       * tick before that still warns, one tick later it does not
       * (Qodo).  k nops after the branch, then the moveq. */
      {
         unsigned k;
         for (k = 12; k <= 13; k++)
         {
            unsigned w;
            *p_hwHazards = 1;
            p_vjs->gpuPipelineTiming = true;
            prep();
            if (p_GPUPipeTimingReset) p_GPUPipeTimingReset();
            p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
            REG(0) = 100;
            REG(1) = 7;
            gw16(0x100, OP_JR(0, 1));       /* jr T,$104 */
            gw16(0x102, OP_DIV_(1, 0));     /* slot */
            for (w = 0; w < k; w++)
               gw16(0x104 + 2 * w, OP_NOP);
            gw16(0x104 + 2 * k, OP_MOVEQ(3, 0));
            gw_idle(0x106 + 2 * k);
            run(60);
            p_vjs->gpuPipelineTiming = false;
            *p_hwHazards = 0;
            if (p_gpu_hazard_places[2] == (k == 12 ? 1u : 0u))
               PASS("warn, timed: slot divide, %u nops, moveq r0 -> %s",
                    k, k == 12 ? "logged (quotient still due)" : "not logged");
            else
               FAIL("timed slot divide, %u nops: logged=%u (expected %u)",
                    k, p_gpu_hazard_places[2], k == 12 ? 1u : 0u);
         }
      }
   }
   else
      printf("  SKIP: vjs not exported (slot divide under the model)\n");
}

static void test_flags_window_savestate(void)
{
   static uint8_t state[65536];

   printf("\n--- G_FLAGS store retire window: savestate inside the window ---\n");
   if (!p_GPUStateSave || !p_GPUStateLoad) {
      printf("  SKIP: GPUStateSave/GPUStateLoad not exported\n");
      return;
   }
   flags_bank_setup();
   gw16(0x100, OP_STORE(1, 0));
   gwmovei(0x102, 0x44444444, 5);
   gwmovei(0x108, 0x55555555, 6);
   gw_idle(0x10E);

   go_from_100();
   /* One cycle = the store alone: the slice ends inside the window. */
   p_GPUExec(1);
   p_GPUStateSave(state);

   /* Scribble the live state (a host write commits bank 0 and drops any
    * window), then restore the mid-window snapshot. */
   p_GPUWriteLong(GPU_FLAGS_ADDR, 0, 1);
   p_GPUStateLoad(state);
   p_GPUExec(12);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);

   if (REG(5) == 0x44444444 && REG1(5) == 0)
      PASS("instruction behind the store still used the pre-store bank after a load");
   else
      FAIL("after load: bank0 r5=$%08X bank1 r5=$%08X (expected bank 0)",
           REG(5), REG1(5));
   /* A load that dropped the window would leave bank 0 live for good. */
   if (REG1(6) == 0x55555555 && REG(6) == 0)
      PASS("the switch the store owed still happened after a load (bank-1 r6)");
   else
      FAIL("after load, past the window: bank0 r6=$%08X bank1 r6=$%08X (expected bank 1)",
           REG(6), REG1(6));
}

/* Interrupt-latched-while-masked setup for the next two tests: bank 0
 * live with IMASK set (raw poke -- a register write cannot SET IMASK),
 * r31 = $F03F00, the GPU running, interrupt 0 latched, and an idle loop
 * at the interrupt-0 vector ($F03000). */
static int irq_masked_setup(void)
{
   if (!p_GPUSetFlags || !p_GPUUpdateRegisterBanks || !p_GPUSetIRQLine) {
      printf("  SKIP: GPUSetFlags/GPUUpdateRegisterBanks/GPUSetIRQLine not exported\n");
      return 0;
   }
   prep();
   gw_idle(0x000);
   p_GPUSetFlags(G_IMASK | G_INT_ENA0);
   p_GPUUpdateRegisterBanks();
   REG(31) = GPU_RAM_BASE + 0xF00;
   go_from_100();
   p_GPUSetIRQLine(0, 1);
   return 1;
}

static void test_flags_store_imask_holdoff(void)
{
   uint32_t pushed;

   printf("\n--- G_FLAGS store retire window: IMASK clear, interrupt held off one instruction ---\n");
   if (!irq_masked_setup())
      return;
   REG(0) = G_INT_ENA0;            /* clears IMASK, keeps INT0 enabled */
   REG(1) = GPU_FLAGS_ADDR;
   /* $F03100 store r0,(r1)  ; IMASK cleared, interrupt 0 latched
    * $F03102 moveq #5,r6    ; in flight: still masked, so it runs
    * $F03104 jr T,self      ; the interrupt lands before this */
   gw16(0x100, OP_STORE(1, 0));
   gw16(0x102, OP_MOVEQ(5, 6));
   gw_idle(0x104);
   p_GPUExec(12);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   pushed = gr32(0xEFC);

   if (*p_gpu_pc >= GPU_RAM_BASE && *p_gpu_pc < GPU_RAM_BASE + 4)
      PASS("interrupt 0 was taken (PC in the vector, $%08X)", *p_gpu_pc);
   else
      FAIL("interrupt 0 not taken: PC=$%08X", *p_gpu_pc);
   if (REG(6) == 5 && pushed == GPU_RAM_BASE + 0x102)
      PASS("the instruction behind the store ran masked; pushed $%08X", pushed);
   else
      FAIL("pushed $%08X r6=%u (expected $F03102 and 5: one instruction after the store)",
           pushed, REG(6));
}

static void test_isr_epilogue_jump_store(void)
{
   uint32_t pushed;

   printf("\n--- G_FLAGS store retire window: jump (r28); store r29,(r30) ISR epilogue ---\n");
   if (!irq_masked_setup())
      return;
   REG(28) = GPU_RAM_BASE + 0x200; /* return address */
   REG(29) = G_INT_ENA0;           /* restored flags: IMASK clear */
   REG(30) = GPU_FLAGS_ADDR;
   /* JTRM v8 p.38-39 example ISR epilogue, with interrupt 0 already
    * latched again: the interrupt is taken at the jump target, which is
    * what gets pushed (target - 2); the target itself has not run. */
   gw16(0x100, OP_JUMP(0, 28));
   gw16(0x102, OP_STORE(30, 29));
   gw16(0x200, OP_MOVEQ(7, 5));
   gw_idle(0x202);
   p_GPUExec(12);
   p_GPUWriteLong(GPU_CTRL_ADDR, 0, 1);
   pushed = gr32(0xEFC);

   if (*p_gpu_pc >= GPU_RAM_BASE && *p_gpu_pc < GPU_RAM_BASE + 4
       && pushed == GPU_RAM_BASE + 0x1FE && REG(5) == 0)
      PASS("interrupt taken at the branch target (pushed $%08X, PC $%08X)",
           pushed, *p_gpu_pc);
   else
      FAIL("PC=$%08X pushed=$%08X r5=%u (expected vector, $F031FE, 0)",
           *p_gpu_pc, pushed, REG(5));
}

/* ============================================================ */

int main(int argc, char *argv[])
{
   void *handle;
   uint8_t *dummy_rom;
   struct retro_game_info game;
   (void)argc; (void)argv;

   printf("=== GPU Instruction Set Tests ===\n");

   handle = dlopen("./" CORE_FILENAME, RTLD_NOW);
   if (!handle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
   core_handle = handle;

#define LOAD(sym) do { \
   p_##sym = dlsym(handle, #sym); \
   if (!p_##sym) { fprintf(stderr, "Missing: %s\n", #sym); return 1; } \
} while(0)

   LOAD(retro_init);
   LOAD(retro_deinit);
   LOAD(retro_set_environment);
   LOAD(retro_set_video_refresh);
   LOAD(retro_set_audio_sample);
   LOAD(retro_set_audio_sample_batch);
   LOAD(retro_set_input_poll);
   LOAD(retro_set_input_state);
   LOAD(retro_load_game);
   LOAD(retro_unload_game);
   LOAD(GPUReset);
   LOAD(GPUExec);
   LOAD(GPUWriteLong);
   LOAD(GPUWriteWord);
   LOAD(GPUReadLong);
   p_GPUStateSave = (size_t (*)(uint8_t *))dlsym(handle, "GPUStateSave");
   p_GPUStateLoad = (size_t (*)(const uint8_t *))dlsym(handle, "GPUStateLoad");
   p_GPUSetFlags  = (void (*)(uint32_t))dlsym(handle, "GPUSetFlags");
   p_GPUUpdateRegisterBanks = (void (*)(void))dlsym(handle, "GPUUpdateRegisterBanks");
   p_GPUSetIRQLine = (void (*)(int, int))dlsym(handle, "GPUSetIRQLine");
   p_hotspot_configure = (int (*)(const struct HotspotConfig *, hotspot_log_t))
                         dlsym(handle, "hotspot_configure");
   p_hotspot_shutdown  = (void (*)(void))dlsym(handle, "hotspot_shutdown");
   p_vjs               = (struct VJSettingsPrefix *)dlsym(handle, "vjs");
   p_GPUPipeTimingReset = (void (*)(void))dlsym(handle, "GPUPipeTimingReset");
   p_hotspot_count     = (uint64_t (*)(int, uint32_t, uint64_t *))
                         dlsym(handle, "hotspot_count");

   p_hwHazards      = (uint32_t *)dlsym(handle, "hwHazards");
   p_gpu_hazard_places = (uint32_t *)dlsym(handle, "gpu_hazard_places");
   p_GPUBeginSlice = (void (*)(uint32_t))dlsym(handle, "GPUBeginSlice");
   p_GPUSliceRemaining = (int32_t (*)(void))dlsym(handle, "GPUSliceRemaining");
   p_GPUSyncToM68K = (void (*)(void))dlsym(handle, "GPUSyncToM68K");
   p_m68k_cycles_run = (int (*)(void))dlsym(handle, "m68k_cycles_run");
   p_regs = (struct regstruct *)dlsym(handle, "regs");
   p_gpu_pc         = dlsym(handle, "gpu_pc");
   p_gpu_reg_bank_0 = dlsym(handle, "gpu_reg_bank_0");
   p_gpu_reg_bank_1 = dlsym(handle, "gpu_reg_bank_1");

   if (!p_gpu_pc || !p_gpu_reg_bank_0 || !p_gpu_reg_bank_1) {
      fprintf(stderr, "Missing GPU internal symbols\n");
      return 1;
   }

   p_retro_set_environment(environment);
   p_retro_set_video_refresh(video_refresh);
   p_retro_set_audio_sample(audio_sample);
   p_retro_set_audio_sample_batch(audio_batch);
   p_retro_set_input_poll(input_poll);
   p_retro_set_input_state(input_state);
   p_retro_init();

   dummy_rom = calloc(1, 131072);
   dummy_rom[0x404] = 0x00; dummy_rom[0x405] = 0x80;
   dummy_rom[0x406] = 0x20; dummy_rom[0x407] = 0x00;
   dummy_rom[0x2000] = 0x60; dummy_rom[0x2001] = 0xFE;

   memset(&game, 0, sizeof(game));
   game.path = "dummy.jag";
   game.data = dummy_rom;
   game.size = 131072;

   if (!p_retro_load_game(&game)) {
      fprintf(stderr, "retro_load_game failed\n");
      p_retro_deinit(); free(dummy_rom);
      return 1;
   }

   /* Arithmetic */
   test_add();
   test_addc();
   test_addq();
   test_sub();
   test_neg();

   /* Logic */
   test_and();
   test_or();
   test_xor();
   test_not();

   /* Bit ops */
   test_bset();
   test_bclr();

   /* Multiply / Divide */
   test_mult();
   test_imult();
   test_div();
   test_abs();

   /* Shifts */
   test_sh();
   test_shlq();
   test_shrq();
   test_sha();
   test_sharq();
   test_ror();
   test_rorq();

   /* Compare */
   test_cmp();

   /* Data movement */
   test_move();
   test_moveq();
   test_movei();
   test_movei_ram_end();
   test_moveta_movefa();

   /* Memory */
   test_load_store();
   test_store_alignment();
   test_move_pc();
   test_nop();

   /* Control flow */
   test_jr();
   test_jump();
   test_hotspot_delay_slots();

   /* GPU-specific */
   test_sat8();
   test_sat16();
   test_sat24();
   test_pack();
   test_normi();

   /* G_FLAGS store retire window (#865) */
   test_flags_store_bank_movei();
   test_flags_store_bank_move();
   test_flags_store_then_jump();
   test_jump_with_flags_store_in_slot();
   test_jump_flags_slot_hazards();
   test_risc_hazards_1309();
   test_risc_hazards_review();
   test_flags_window_savestate();
   test_flags_store_imask_holdoff();
   test_isr_epilogue_jump_store();

   printf("\n=== Results: %d passed, %d failed ===\n", passes, fails);

   p_retro_unload_game();
   p_retro_deinit();
   dlclose(handle);
   free(dummy_rom);
   return fails > 0 ? 1 : 0;
}
