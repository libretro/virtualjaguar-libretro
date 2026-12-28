/*
 * Unit test for blitter 64-bit register MMIO byte ordering.
 *
 * Verifies that the longword swap in BlitterWriteByte correctly maps
 * the Jaguar's F-bus layout (lower address = low longword) to the
 * internal blitter_ram layout expected by GET64 and the Gouraud
 * byte-level reads.
 *
 * Build (via Makefile):
 *   make TEST_EXPORTS=1 test/test_blitter_mmio
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "libretro.h"

#include "vjag_memory.h"
#include "settings.h"
#include "blitter.h"

/* Provide blitter_ram storage (normally in blitter.c) */
uint8_t blitter_ram[0x100];

/* Stubs for dependencies we don't need */
struct VJSettings vjs = { 0 };
/* blitter_mmio.c logs a refused nested blit (#659) through src/core/log.h.
 * NULL here makes VJ_LOG fall back to its vj_log_stderr path, so the warning
 * still works standalone instead of the include becoming a link error. */
retro_log_printf_t vj_log_cb = NULL;
int BlitterCompareIsEnabled(void) { return 0; }
void BlitterRunComparison(void) {}
void blitter_blit(uint32_t cmd) { (void)cmd; }
void BlitterMidsummer2(void) {}
/* The B_CMD decode statics live in blitter.c, which this test
 * deliberately does not link; the real one is exercised by
 * test/tools/blitter_static_leak (#479). */
void BlitterResetDecodeState(void) {}
int BlitMemoLaunch(void) { return 0; }   /* memo off: dispatch as before */
int texDumpEnabled = 0;                  /* texture dump off */
void TexDumpLaunch(void) {}
int texReplaceEnabled = 0;               /* texture replacement off */
int TexReplacePreBlit(void) { return 0; }
void TexReplacePostBlit(void) {}
void CrashDetectNoteBlit(uint32_t b_count, uint32_t b_cmd, uint32_t a1_base,
                         uint32_t dst_flags, uint32_t dst_x)
{ (void)b_count; (void)b_cmd; (void)a1_base; (void)dst_flags; (void)dst_x; }   /* inframe_hang (#740, #800) */
uint32_t hwHazards = 0;                  /* hardware hazard checks off (#1310) */
void BusHazardBlit(uint32_t who, uint32_t b_cmd, uint32_t b_count,
                   uint32_t dst_flags, uint32_t dst_x)
{ (void)who; (void)b_cmd; (void)b_count; (void)dst_flags; (void)dst_x; }

/* Blitter bus-time model dependencies (vjs.blitterTiming stays 0 in the
 * stub settings above, so the timing path short-circuits; these only
 * need to link). */
#include "bus_arbiter.h"
#include "bus_profile.h"
#include "perf_advisor.h"
struct BusArbiter busArbiter;
void GPUChargeBusStall(uint32_t sysclks) { (void)sysclks; }
/* the 68K's registers: measured mode stalls the 68K for a blit it starts
 * (regs.remainingCycles); measured mode stays off here */
#include "../src/m68000/cpudefs.h"
struct regstruct regs;
uint32_t m68kClockScalePct = 100;
/* blitter_mmio.c asks whether a 68K slice is running (measured mode: a
 * GPU-started blit inside one is taken from that slice) */
static int sliceActive = 0;
int JaguarM68KSliceActive(void) { return sliceActive; }

static int failures = 0;

#define CHECK(cond, fmt, ...) do { \
   if (!(cond)) { \
      fprintf(stderr, "FAIL: " fmt "\n", __VA_ARGS__); \
      failures++; \
   } \
} while(0)

/* Register offsets (same as blitter_mmio.c) */
#define SRCDATA      ((uint32_t)0x40)
#define DSTDATA      ((uint32_t)0x48)
#define DSTZ         ((uint32_t)0x50)
#define SRCZINT      ((uint32_t)0x58)
#define SRCZFRAC     ((uint32_t)0x60)
#define PATTERNDATA  ((uint32_t)0x68)
#define PHRASEINT0   ((uint32_t)0x7C)
#define PHRASEINT1   ((uint32_t)0x80)
#define PHRASEINT2   ((uint32_t)0x84)
#define PHRASEINT3   ((uint32_t)0x88)

static void write_long(uint32_t offset, uint32_t val)
{
   BlitterWriteByte(offset + 0, (val >> 24) & 0xFF, 0);
   BlitterWriteByte(offset + 1, (val >> 16) & 0xFF, 0);
   BlitterWriteByte(offset + 2, (val >> 8)  & 0xFF, 0);
   BlitterWriteByte(offset + 3, (val)       & 0xFF, 0);
}

static void test_swap_one_register(const char *name, uint32_t reg)
{
   uint64_t got;

   BlitterReset();

   /* Simulate GPU writing two 32-bit longwords to a 64-bit register.
    * On hardware, the low F-bus address (reg+0) carries the LOW longword
    * and the high address (reg+4) carries the HIGH longword.
    * After the swap, GET64 should return (high_data << 32) | low_data. */
   write_long(reg + 0, 0x11223344);  /* low longword to low address */
   write_long(reg + 4, 0xAABBCCDD);  /* high longword to high address */

   got = GET64(blitter_ram, reg);

   CHECK(got == 0xAABBCCDD11223344ULL,
         "%s: GET64 = 0x%016llX, expected 0xAABBCCDD11223344",
         name, (unsigned long long)got);
}

static void test_phraseint_unaffected(void)
{
   BlitterReset();

   /* PHRASEINT writes bypass the swap and go directly to blitter_ram.
    * Pixel 0 intensity → PATTERNDATA byte 7
    * Pixel 3 intensity → PATTERNDATA byte 1 */
   BlitterWriteByte(PHRASEINT0 + 1, 0xAA, 0);  /* pixel 0 → PATTERNDATA+7 */
   BlitterWriteByte(PHRASEINT3 + 1, 0xBB, 0);  /* pixel 3 → PATTERNDATA+1 */

   CHECK(blitter_ram[PATTERNDATA + 7] == 0xAA,
         "PHRASEINT0 pixel 0 intensity: got 0x%02X at PATTERNDATA+7, expected 0xAA",
         blitter_ram[PATTERNDATA + 7]);
   CHECK(blitter_ram[PATTERNDATA + 1] == 0xBB,
         "PHRASEINT3 pixel 3 intensity: got 0x%02X at PATTERNDATA+1, expected 0xBB",
         blitter_ram[PATTERNDATA + 1]);
}

static void test_gouraud_byte_layout(void)
{
   /* Verify the Gouraud init reads (gd_c[]/gd_i[] in blitter.c)
    * see the correct per-pixel data after PHRASEINT writes.
    *
    * The Gouraud code reads:
    *   gd_c[0] = blitter_ram[PATTERNDATA + 6]  (pixel 0 color)
    *   gd_i[0] = blitter_ram[PATTERNDATA + 7]  (pixel 0 intensity)
    *   gd_c[3] = blitter_ram[PATTERNDATA + 0]  (pixel 3 color)
    *   gd_i[3] = blitter_ram[PATTERNDATA + 1]  (pixel 3 intensity)
    */
   BlitterReset();

   /* Write distinct values for each pixel via PHRASEINT */
   BlitterWriteByte(PHRASEINT0 + 1, 0x10, 0);  /* pixel 0 intensity → byte 7 */
   BlitterWriteByte(PHRASEINT1 + 1, 0x20, 0);  /* pixel 1 intensity → byte 5 */
   BlitterWriteByte(PHRASEINT2 + 1, 0x30, 0);  /* pixel 2 intensity → byte 3 */
   BlitterWriteByte(PHRASEINT3 + 1, 0x40, 0);  /* pixel 3 intensity → byte 1 */

   /* Verify Gouraud read positions */
   CHECK(blitter_ram[PATTERNDATA + 7] == 0x10,
         "Gouraud pixel 0 intensity at byte 7: got 0x%02X, expected 0x10",
         blitter_ram[PATTERNDATA + 7]);
   CHECK(blitter_ram[PATTERNDATA + 5] == 0x20,
         "Gouraud pixel 1 intensity at byte 5: got 0x%02X, expected 0x20",
         blitter_ram[PATTERNDATA + 5]);
   CHECK(blitter_ram[PATTERNDATA + 3] == 0x30,
         "Gouraud pixel 2 intensity at byte 3: got 0x%02X, expected 0x30",
         blitter_ram[PATTERNDATA + 3]);
   CHECK(blitter_ram[PATTERNDATA + 1] == 0x40,
         "Gouraud pixel 3 intensity at byte 1: got 0x%02X, expected 0x40",
         blitter_ram[PATTERNDATA + 1]);
}

static void test_direct_write_does_not_corrupt_phraseint(void)
{
   /* A direct write to PATTERNDATA+0..3 should go to blitter_ram+4..7
    * (via swap), NOT to bytes 0..3 which hold pixel 2-3 PHRASEINT data. */
   BlitterReset();

   /* First set pixel 3 intensity via PHRASEINT */
   BlitterWriteByte(PHRASEINT3 + 1, 0xFF, 0);  /* → PATTERNDATA byte 1 */
   CHECK(blitter_ram[PATTERNDATA + 1] == 0xFF,
         "pre-check: pixel 3 intensity at byte 1: got 0x%02X",
         blitter_ram[PATTERNDATA + 1]);

   /* Now do a direct 32-bit write to PATTERNDATA+0 (low address).
    * With the swap this goes to bytes 4-7, not bytes 0-3.
    * Pixel 3's intensity at byte 1 must be preserved. */
   write_long(PATTERNDATA + 0, 0xDEADBEEF);

   CHECK(blitter_ram[PATTERNDATA + 1] == 0xFF,
         "direct write to PATTERNDATA+0..3 must not clobber byte 1: got 0x%02X",
         blitter_ram[PATTERNDATA + 1]);

   /* The written data should land at bytes 4-7 */
   CHECK(blitter_ram[PATTERNDATA + 4] == 0xDE,
         "PATTERNDATA+0 write → byte 4: got 0x%02X, expected 0xDE",
         blitter_ram[PATTERNDATA + 4]);
   CHECK(blitter_ram[PATTERNDATA + 7] == 0xEF,
         "PATTERNDATA+3 write → byte 7: got 0x%02X, expected 0xEF",
         blitter_ram[PATTERNDATA + 7]);
}

static void test_asymmetric_halves(void)
{
   /* This is the Battle Sphere regression case: writing different values
    * to the two halves of a 64-bit register must produce the correct
    * GET64 result.  Without the swap, the halves get transposed. */
   uint64_t got;

   BlitterReset();

   /* Write pattern: low half = all zeros, high half = white pixels */
   write_long(PATTERNDATA + 0, 0x00000000);  /* low address = low data */
   write_long(PATTERNDATA + 4, 0xFFFFFFFF);  /* high address = high data */

   got = GET64(blitter_ram, PATTERNDATA);

   CHECK(got == 0xFFFFFFFF00000000ULL,
         "asymmetric PATTERNDATA: GET64 = 0x%016llX, expected 0xFFFFFFFF00000000",
         (unsigned long long)got);

   /* Reverse pattern */
   BlitterReset();
   write_long(PATTERNDATA + 0, 0xFFFFFFFF);
   write_long(PATTERNDATA + 4, 0x00000000);

   got = GET64(blitter_ram, PATTERNDATA);
   CHECK(got == 0x00000000FFFFFFFFULL,
         "asymmetric PATTERNDATA reversed: GET64 = 0x%016llX, expected 0x00000000FFFFFFFF",
         (unsigned long long)got);
}

/* --- Measured DRAM timing: who pays for a blit, and in which units --- */

#define T_A1_FLAGS  ((uint32_t)0x04)
#define T_A2_FLAGS  ((uint32_t)0x28)
#define T_B_CMD     ((uint32_t)0x38)
#define T_B_COUNT   ((uint32_t)0x3C)
#define T_PIXEL16   ((uint32_t)0x00010020)   /* XADD = pixel, 16 bpp */
#define T_PHRASE16  ((uint32_t)0x00000020)   /* XADD = phrase, 16 bpp */

/* Starts a 16 x 16 write-only blit.  At 2.00 clocks a write that is 512
 * system clocks (256 68K cycles) in pixel mode and 128 in phrase mode. */
static void measured_blit(uint32_t a1flags, uint32_t a2flags, uint32_t cmd,
                          uint32_t who, int slice, int irq, int32_t budget)
{
   BlitterReset();
   BlitterTimingSetBusy(0);
   memset(&busArbiter, 0, sizeof(busArbiter));
   busArbiter.measured     = 1;
   busArbiter.blit_w_x100  = 200;
   busArbiter.blit_rs_x100 = 300;
   busArbiter.blit_rd_x100 = 300;
   busArbiter.m68k_irq_prio = irq ? 1 : 0;
   sliceActive = slice;
   regs.remainingCycles = budget;
   BlitterWriteLong(T_A1_FLAGS, a1flags, who);
   BlitterWriteLong(T_A2_FLAGS, a2flags, who);
   BlitterWriteLong(T_B_COUNT, 0x00100010, who);
   BlitterWriteLong(T_B_CMD, cmd, who);
}

static void test_measured_blit_charge(void)
{
   /* 68K starts it: taken from the running slice at once */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, M68K, 1, 0, 100000);
   CHECK(BlitterTimingGetBusy() == 512, "measured: 16x16 pixel-mode write = %u clks, expected 512",
         (unsigned)BlitterTimingGetBusy());
   CHECK(regs.remainingCycles == 100000 - 256 && busArbiter.m68k_pending_stall == 0,
         "measured: 68K-started blit: slice %d debt %u, expected %d and 0",
         (int)regs.remainingCycles, (unsigned)busArbiter.m68k_pending_stall, 100000 - 256);

   /* ... and what the slice cannot cover is owed */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, M68K, 1, 0, 100);
   CHECK(regs.remainingCycles == 0 && busArbiter.m68k_pending_stall == (256 - 100) * 2,
         "measured: short slice: slice %d debt %u, expected 0 and %d",
         (int)regs.remainingCycles, (unsigned)busArbiter.m68k_pending_stall, (256 - 100) * 2);

   /* GPU starts it while it runs inside a 68K slice: the 68K is mid-slice
    * at that moment, so the same slice pays (not the next one) */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, GPU, 1, 0, 100000);
   CHECK(regs.remainingCycles == 100000 - 256 && busArbiter.m68k_pending_stall == 0,
         "measured: GPU blit inside a 68K slice: slice %d debt %u, expected %d and 0",
         (int)regs.remainingCycles, (unsigned)busArbiter.m68k_pending_stall, 100000 - 256);

   /* GPU starts it from its own run: owed from the 68K's next slice */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, GPU, 0, 0, 100000);
   CHECK(regs.remainingCycles == 100000 && busArbiter.m68k_pending_stall == 512,
         "measured: GPU blit outside a 68K slice: slice %d debt %u, expected 100000 and 512",
         (int)regs.remainingCycles, (unsigned)busArbiter.m68k_pending_stall);

   /* CPU interrupt outstanding: the handler outranks the blitter and
    * keeps its slice; the whole blit is owed after it */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, M68K, 1, 1, 100000);
   CHECK(regs.remainingCycles == 100000 && busArbiter.m68k_pending_stall == 512,
         "measured: blit under a CPU interrupt: slice %d debt %u, expected 100000 and 512",
         (int)regs.remainingCycles, (unsigned)busArbiter.m68k_pending_stall);

   /* The debt is capped at one field */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, GPU, 0, 0, 0);
   busArbiter.m68k_pending_stall = 442780u - 10u;
   BlitterTimingSetBusy(0);
   BlitterWriteLong(T_B_CMD, 0, GPU);
   CHECK(busArbiter.m68k_pending_stall == 442780u,
         "measured: debt cap: %u, expected 442780", (unsigned)busArbiter.m68k_pending_stall);
}

/* The bus profiler reports what the cap let through, never more. */
static void test_measured_blit_profile(void)
{
   const struct BusProfFrame *f;

   bus_profile_configure(BUSPROF_OUT_LOG, NULL, NULL);

   /* 10 clocks of headroom: the blit is billed 10 */
   measured_blit(T_PIXEL16, T_PIXEL16, 0, GPU, 0, 0, 0);
   busArbiter.m68k_pending_stall = 442780u - 10u;
   BlitterTimingSetBusy(0);
   bus_profile_end_frame();
   BlitterWriteLong(T_B_CMD, 0, GPU);
   bus_profile_end_frame();
   f = bus_profile_last();
   CHECK(f && f->x100[BUSPROF_BLIT_HOLD] == 10u * 100u,
         "profile: blit at the cap billed %lu, expected 1000",
         f ? (unsigned long)f->x100[BUSPROF_BLIT_HOLD] : 0ul);
   CHECK(f && f->count[BUSPROF_BLIT_HOLD] == 1,
         "profile: a billed blit counts once, got %lu",
         f ? (unsigned long)f->count[BUSPROF_BLIT_HOLD] : 0ul);

   /* The halfline charge is not capped, so the debt can already be over
    * the cap.  The clamp then lowers it and the blit is billed nothing. */
   busArbiter.m68k_pending_stall = 442780u + 1000u;
   BlitterTimingSetBusy(0);
   BlitterWriteLong(T_B_CMD, 0, GPU);
   bus_profile_end_frame();
   f = bus_profile_last();
   CHECK(f && f->x100[BUSPROF_BLIT_HOLD] == 0,
         "profile: blit over the cap billed %lu, expected 0",
         f ? (unsigned long)f->x100[BUSPROF_BLIT_HOLD] : 0ul);
   CHECK(f && f->count[BUSPROF_BLIT_HOLD] == 0,
         "profile: a blit billed nothing is not counted, got %lu",
         f ? (unsigned long)f->count[BUSPROF_BLIT_HOLD] : 0ul);

   bus_profile_shutdown();
}

static void test_measured_dsta2_units(void)
{
   /* A1 -> A2 blit (DSTA2): the destination window is A2, so phrase mode
    * and pixel size come from A2_FLAGS */
   measured_blit(T_PIXEL16, T_PHRASE16, 0x0800, GPU, 0, 0, 0);
   CHECK(BlitterTimingGetBusy() == 128, "measured: DSTA2 with a phrase-mode A2 = %u clks, expected 128",
         (unsigned)BlitterTimingGetBusy());
   measured_blit(T_PHRASE16, T_PIXEL16, 0x0800, GPU, 0, 0, 0);
   CHECK(BlitterTimingGetBusy() == 512, "measured: DSTA2 with a pixel-mode A2 = %u clks, expected 512",
         (unsigned)BlitterTimingGetBusy());
   /* A2 -> A1 blit: A1_FLAGS, as before */
   measured_blit(T_PHRASE16, T_PIXEL16, 0, GPU, 0, 0, 0);
   CHECK(BlitterTimingGetBusy() == 128, "measured: A1 destination in phrase mode = %u clks, expected 128",
         (unsigned)BlitterTimingGetBusy());

   /* The other timing modes keep A1's flags for every blit */
   BlitterReset();
   BlitterTimingSetBusy(0);
   memset(&busArbiter, 0, sizeof(busArbiter));
   vjs.blitterTiming = 1;
   BlitterWriteLong(T_A1_FLAGS, T_PIXEL16, M68K);
   BlitterWriteLong(T_A2_FLAGS, T_PHRASE16, M68K);
   BlitterWriteLong(T_B_COUNT, 0x00100010, M68K);
   BlitterWriteLong(T_B_CMD, 0x0800, M68K);
   CHECK(BlitterTimingGetBusy() == 512, "blitter timing (not measured): DSTA2 = %u clks, expected 512",
         (unsigned)BlitterTimingGetBusy());
   vjs.blitterTiming = 0;
   BlitterTimingSetBusy(0);
   memset(&busArbiter, 0, sizeof(busArbiter));
}

/* Performance adviser: register setup writes are counted once per access
 * a master makes, whatever its width.  setup_clks_per_field is the count
 * times the master's estimated cost (68000 8, GPU 2, DSP 5 clocks), so
 * one field of writes per case reads the count back. */
enum { W_BYTE, W_WORD, W_LONG };

static double adviser_setup_clks(int width, uint32_t offset, uint32_t who)
{
   struct PerfAdvFrame f;
   const struct PerfAdvReport *r;

   memset(&f, 0, sizeof(f));
   f.sysclk_hz = 26590906.0;
   f.field_hz = 60.0;
   f.risc_scale_pct = 100;
   perf_advisor_baseline(&f);
   if (width == W_BYTE)
      BlitterWriteByte(offset, 0x12, who);
   else if (width == W_WORD)
      BlitterWriteWord(offset, 0x1234, who);
   else
      BlitterWriteLong(offset, 0x12345678, who);
   perf_advisor_frame(&f);
   r = perf_advisor_last();
   return r ? r->setup_clks_per_field : -1.0;
}

static void test_adviser_setup_write_widths(void)
{
   static const struct
   {
      const char *name;
      int width;
      uint32_t offset;
      uint32_t who;
      double clks;
   } cases[] =
   {
      { "68K byte",            W_BYTE, 0x01, M68K, 8.0 },
      { "GPU byte",            W_BYTE, 0x01, GPU,  2.0 },
      { "DSP byte",            W_BYTE, 0x03, DSP,  5.0 },
      { "68K word",            W_WORD, 0x00, M68K, 8.0 },
      { "68K word, low half",  W_WORD, 0x02, M68K, 8.0 },
      { "GPU word",            W_WORD, 0x00, GPU,  2.0 },
      { "GPU word, low half",  W_WORD, 0x06, GPU,  2.0 },
      { "DSP word",            W_WORD, 0x00, DSP,  5.0 },
      { "DSP word, low half",  W_WORD, 0x06, DSP,  5.0 },
      { "68K long (2 cycles)", W_LONG, 0x00, M68K, 16.0 },
      { "GPU long",            W_LONG, 0x00, GPU,  2.0 },
      { "DSP long",            W_LONG, 0x00, DSP,  5.0 },
      { "GPU long, low half",  W_LONG, 0x02, GPU,  2.0 },
      { "DSP long, low half",  W_LONG, 0x02, DSP,  5.0 },
      { "blitter's own write", W_BYTE, 0x01, BLITTER, 0.0 }
   };
   unsigned i;

   BlitterReset();
   perf_advisor_configure(PERFADV_OUT_LOG, NULL, 1, 0, NULL);
   CHECK(perfAdvisorActive, "%s", "adviser: configure did not start it");
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
   {
      double got = adviser_setup_clks(cases[i].width, cases[i].offset,
                                      cases[i].who);
      CHECK(got == cases[i].clks,
            "adviser: %s counted %.1f setup clocks, expected %.1f",
            cases[i].name, got, cases[i].clks);
   }
   perf_advisor_shutdown();
   BlitterReset();
}

int main(void)
{
   printf("test_blitter_mmio: 64-bit register byte ordering\n");

   test_swap_one_register("SRCDATA",     SRCDATA);
   test_swap_one_register("DSTDATA",     DSTDATA);
   test_swap_one_register("DSTZ",        DSTZ);
   test_swap_one_register("SRCZINT",     SRCZINT);
   test_swap_one_register("SRCZFRAC",    SRCZFRAC);
   test_swap_one_register("PATTERNDATA", PATTERNDATA);

   test_phraseint_unaffected();
   test_gouraud_byte_layout();
   test_direct_write_does_not_corrupt_phraseint();
   test_asymmetric_halves();
   test_measured_blit_charge();
   test_measured_blit_profile();
   test_measured_dsta2_units();
   test_adviser_setup_write_widths();

   if (failures == 0)
      printf("All tests passed.\n");
   else
      printf("%d test(s) FAILED.\n", failures);

   return failures ? 1 : 0;
}
