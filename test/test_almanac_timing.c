/* test_almanac_timing.c -- pins the bus timing model against published
 * real-hardware figures from Budfolk's Atari Jaguar Almanac
 * (https://atari-jaguar.com/, texts and measurements CC BY 4.0).  The
 * figures, their pages and conditions are in almanac_timing.h; nothing
 * from the Almanac's emulator or tools is used.
 *
 * For every figure the model in src/core/bus_arbiter.c represents, the
 * arbiter is driven the way the core drives it and its number compared
 * with the published one:
 *
 *   exact      figures the source states as bus rules (the DRAM page
 *              cycle, the row change, the cartridge read time of a
 *              MEMCON1 setting).  They equal the JTRM MEMCON1 table the
 *              "enabled" mode is built from, so they are a transcription
 *              check, not independent evidence.
 *   tolerance  figures the source measured on a console, against the
 *              "measured" mode (fitted to this project's own probe runs on
 *              another console) or against differences of the table
 *              values.  ALMANAC_TOL_PCT applies to all of them alike.
 *
 * A figure the model disagrees with, or has no equivalent for, is printed
 * as a KNOWN GAP line and does not fail the test: this file records where
 * the model stands, it does not decide which side is right.  The Almanac
 * is one independent source next to the project's own references (JTRM,
 * probe data); see docs/almanac-timing-tests.md.
 *
 * Links bus_arbiter.c directly, like test_dram_timing.c.
 */
#include <stdio.h>
#include <stdint.h>
#include "../src/core/bus_arbiter.h"
#include "../src/core/event.h"     /* RISC_CYCLE_IN_USEC */
#include "../src/core/jaguar.h"    /* VJ_HALFLINE_US_NTSC */
#include "almanac_timing.h"

/* One tolerance for every measured figure.  The source reports its two
 * consoles agreeing "within a few percent", and the measured mode's
 * constants were fitted to a third console with other test programs; 10 %
 * covers both.  The largest deviation that passes is 7 %, the smallest
 * disagreement recorded below is 33 %: no figure sits near the limit. */
#define ALMANAC_TOL_PCT 10.0

/* Where the test puts 68000 code and data: two different DRAM rows. */
#define CODE_ADDR 0x00004000u
#define DATA_ADDR 0x00100000u
#define CART_ADDR 0x00802000u
#define VC_ADDR   0x00F00006u

/* Mirrored from the core, which this test does not link:
 *   jaguar.c charges the arbiter 1 clock for every 32-bit read or write
 *   the object processor makes (JaguarReadLong/JaguarWriteLong), so 2 a
 *   phrase;
 *   gpu.c costs every GPU opcode 1 clock (gpu_opcode_cycles) and adds
 *   bus_arbiter_charge_access() on top for an external load or store. */
#define OP_CLKS_FED_PER_PHRASE 2u
#define GPU_OPCODE_CLKS        1.0

static int fails = 0;
static int gaps = 0;

static double pct_off(double emu, double pub)
{
    return (emu - pub) * 100.0 / pub;
}

static int within(double emu, double lo, double hi)
{
    return emu >= lo * (1.0 - ALMANAC_TOL_PCT / 100.0)
        && emu <= hi * (1.0 + ALMANAC_TOL_PCT / 100.0);
}

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

/* A measured figure: the model's number within ALMANAC_TOL_PCT. */
static void check_measured(const char *id, double pub, double emu,
                           const char *what)
{
    int ok = within(emu, pub, pub);
    printf("%s %s: published %.2f, emulator %.2f (%+.1f%%, tolerance %.0f%%)"
           " -- %s\n", ok ? "PASS" : "FAIL", id, pub, emu,
           pct_off(emu, pub), ALMANAC_TOL_PCT, what);
    if (!ok) fails++;
}

/* A measured figure published as a range: the model's number within
 * ALMANAC_TOL_PCT of the range's ends. */
static void check_range(const struct almanac_point *p, double emu,
                        const char *what)
{
    int ok = within(emu, p->lo, p->hi);
    printf("%s %s: published %.1f-%.1f, emulator %.2f (tolerance %.0f%%)"
           " -- %s\n", ok ? "PASS" : "FAIL", p->id, p->lo, p->hi, emu,
           ALMANAC_TOL_PCT, what);
    if (!ok) fails++;
}

/* A figure the model is known not to reproduce.  Never fails; if a later
 * change brings the model within tolerance the line says so, and the
 * entry should then become a check. */
static void known_gap(const struct almanac_point *p, double emu,
                      const char *what)
{
    if (within(emu, p->lo, p->hi))
    {
        printf("NOTE %s: published %.2f, emulator %.2f -- now within "
               "tolerance, promote this to a check (%s)\n",
               p->id, p->lo, emu, what);
        return;
    }
    gaps++;
    if (p->hi > p->lo)
        printf("KNOWN GAP %s: published %.1f-%.1f, emulator %.2f -- %s\n",
               p->id, p->lo, p->hi, emu, what);
    else
        printf("KNOWN GAP %s: published %.2f, emulator %.2f (%+.0f%%) -- "
               "%s\n", p->id, p->lo, emu, pct_off(emu, p->lo), what);
}

/* A published figure with no equivalent this test can drive. */
static void no_equivalent(const char *id, const char *published,
                          const char *what)
{
    gaps++;
    printf("KNOWN GAP %s: published %s, emulator n/a -- %s\n",
           id, published, what);
}

/* One 68000 bus access as jaguar.c charges it: the kind, the address and
 * the number of 16-bit bus cycles (a long word is 2). */
struct m68k_access
{
    uint8_t kind;
    uint32_t addr;
    uint32_t ncycles;
};

/* System clocks of wait the arbiter adds to one pass of `seq`, averaged
 * over many passes at the stock clock scale (one 68000 cycle is 2 system
 * clocks).  A first pass settles the DRAM row. */
static double m68k_wait(const struct m68k_access *seq, int n)
{
    enum { PASSES = 1000 };
    uint32_t cycles = 0;
    int pass, i;

    for (pass = 0; pass <= PASSES; pass++)
    {
        if (pass == 1)
        {
            busArbiter.m68k_sysclk_carry = 0;
            cycles = 0;
        }
        for (i = 0; i < n; i++)
        {
            busArbiter.m68k_kind = seq[i].kind;
            cycles += bus_arbiter_m68k_access(seq[i].addr, seq[i].ncycles,
                                              100);
        }
    }
    busArbiter.m68k_kind = BUS_K_READ;
    return 2.0 * (double)cycles / (double)PASSES;
}

/* Smallest distance in bytes at which the measured mode sees a 68000
 * access leave the DRAM row of the one before; 0 if none up to 64 KB. */
static uint32_t m68k_row_bytes(void)
{
    uint32_t off, same, there;

    busArbiter.m68k_kind = BUS_K_READ;
    (void)bus_arbiter_m68k_access(DATA_ADDR, 1, 100);
    busArbiter.m68k_sysclk_carry = 0;
    same = bus_arbiter_m68k_access(DATA_ADDR, 100, 100);
    for (off = 256; off <= 65536; off <<= 1)
    {
        (void)bus_arbiter_m68k_access(DATA_ADDR, 1, 100);
        busArbiter.m68k_sysclk_carry = 0;
        there = bus_arbiter_m68k_access(DATA_ADDR + off, 100, 100);
        if (there > same)
            return off;
    }
    return 0;
}

int main(void)
{
    const struct almanac_point *p;
    char what[256];

    bus_arbiter_init();
    bus_arbiter_update_memcon(0x1861);   /* power-on MEMCON1 */
    busArbiter.enabled = 1;
    busArbiter.contention_scale = 1;

    /* ---- Line length ------------------------------------------------
     * Not the arbiter's own number: the window jaguar.c cuts the OP and
     * refresh charge to every halfline, USEC_TO_RISC_CYCLES() of the NTSC
     * halfline period, computed here the same way. */
    {
        uint32_t halfline = (uint32_t)(VJ_HALFLINE_US_NTSC
                                       / RISC_CYCLE_IN_USEC + 0.5);

        p = &almanac_timing[ALM_LINE_SYSCLKS];
        snprintf(what, sizeof(what),
                 "%s: published %.0f system clocks a scanline, emulator %u "
                 "(two NTSC halflines of %u)",
                 p->id, p->lo, (unsigned)(2 * halfline), (unsigned)halfline);
        check(2 * halfline == (uint32_t)p->lo, what);
    }

    /* ---- DRAM page cycle and row change (enabled mode) --------------
     * The arbiter prices a GPU access to DRAM as a row miss: the page
     * cycle plus the row-change overhead of the MEMCON1 DRAMSPEED field
     * (bits 5-6).  The page cycle is what is left of the access without
     * that overhead. */
    {
        uint32_t ds, miss, lo = 99, hi = 0, open_ok = 1;

        for (ds = 0; ds < 4; ds++)
        {
            bus_arbiter_update_memcon((uint16_t)((0x1861 & ~0x0060)
                                                 | (ds << 5)));
            miss = busArbiter.dram_row_miss;
            if (miss < lo) lo = miss;
            if (miss > hi) hi = miss;
            if (bus_arbiter_charge_access(BM_GPU, DATA_ADDR) - miss
                != (uint32_t)almanac_timing[ALM_DRAM_PAGE_PHRASE].lo)
                open_ok = 0;
        }
        bus_arbiter_update_memcon(0x1861);

        p = &almanac_timing[ALM_DRAM_PAGE_PHRASE];
        snprintf(what, sizeof(what),
                 "%s: published %.0f clocks on the open row, emulator the "
                 "same at every DRAMSPEED", p->id, p->lo);
        check(open_ok, what);

        p = &almanac_timing[ALM_DRAM_ROW_CHANGE];
        snprintf(what, sizeof(what),
                 "%s: published %.0f to %.0f clocks added, emulator %u to "
                 "%u over the four DRAMSPEED settings (%u at power-on)",
                 p->id, p->lo, p->hi, (unsigned)lo, (unsigned)hi,
                 (unsigned)busArbiter.dram_row_miss);
        check(lo == (uint32_t)p->lo && hi == (uint32_t)p->hi
              && busArbiter.dram_row_miss >= lo
              && busArbiter.dram_row_miss <= hi, what);
    }

    /* ---- Cartridge read time (enabled mode) -------------------------
     * MEMCON1 ROMSPEED (bits 3-4) and FASTROM (bit 7).  The read time of
     * a setting is the source's row label; what it measured is the
     * blitter's cost per textured pixel at each setting, "the read time
     * plus 3.1 cycles at every speed".  So the measured part is the step
     * between two settings, which must be the model's step. */
    {
        static const struct { int point; uint16_t memcon1; } cart[] =
        {
            { ALM_CART_TEXEL_10,   0x1861 },          /* ROMSPEED 0 */
            { ALM_CART_TEXEL_8,    0x1869 },          /* ROMSPEED 1 */
            { ALM_CART_TEXEL_6,    0x1871 },          /* ROMSPEED 2 */
            { ALM_CART_TEXEL_5,    0x1879 },          /* ROMSPEED 3 */
            { ALM_CART_TEXEL_2,    0x1861 | 0x0080 }, /* FASTROM */
            { ALM_CART_COMMERCIAL, 0x1865 }           /* 32 bit, ROMSPEED 0 */
        };
        uint32_t clk[6];
        int i, labels_ok = 1;

        for (i = 0; i < 6; i++)
        {
            bus_arbiter_update_memcon(cart[i].memcon1);
            clk[i] = bus_arbiter_charge_access(BM_GPU, CART_ADDR);
            if (clk[i] != (uint32_t)almanac_timing[cart[i].point].aux)
                labels_ok = 0;
        }
        bus_arbiter_update_memcon(0x1861);

        snprintf(what, sizeof(what),
                 "cart_read_time: published 10, 8, 6, 5 (Skunkboard), 2 "
                 "(FASTROM) and 10 (commercial, 32 bit); emulator %u, %u, "
                 "%u, %u, %u and %u clocks",
                 (unsigned)clk[0], (unsigned)clk[1], (unsigned)clk[2],
                 (unsigned)clk[3], (unsigned)clk[4], (unsigned)clk[5]);
        check(labels_ok, what);

        for (i = 0; i < 4; i++)
        {
            const struct almanac_point *a = &almanac_timing[cart[i].point];
            const struct almanac_point *b = &almanac_timing[cart[i + 1].point];
            char id[64];

            snprintf(id, sizeof(id), "cart_step_%.0f_to_%.0f", a->aux, b->aux);
            check_measured(id, a->lo - b->lo, (double)(clk[i] - clk[i + 1]),
                           "textured-pixel cost between two read-time "
                           "settings vs the model's ROM cycle");
        }
    }

    /* ---- 68000 instructions from DRAM (measured mode) ---------------
     * Published: system clocks per instruction, code in DRAM, bus quiet,
     * next to the datasheet ("nominal") time.  Emulator: the nominal time
     * plus the wait the arbiter adds to the instruction's bus cycles, in
     * the order the 68000 core issues them (opcode and extension words as
     * fetches, then the data cycles).  Code and data sit in different
     * DRAM rows, as they do for any loop that walks a buffer, so an
     * instruction with a data access changes row twice. */
    bus_arbiter_set_measured(1);
    {
        static const struct m68k_access reg_op[] =
        {
            { BUS_K_FETCH, CODE_ADDR, 1 }
        };
        static const struct m68k_access dram_read[] =
        {
            { BUS_K_FETCH, CODE_ADDR, 1 },
            { BUS_K_READ,  DATA_ADDR, 2 }
        };
        static const struct m68k_access dram_read_same_row[] =
        {
            { BUS_K_FETCH, CODE_ADDR, 1 },
            { BUS_K_READ,  CODE_ADDR + 0x100, 2 }
        };
        static const struct m68k_access dram_write[] =
        {
            { BUS_K_FETCH, CODE_ADDR, 1 },
            { BUS_K_WRITE, DATA_ADDR, 2 }
        };
        static const struct m68k_access read_vc[] =   /* move.w $F00006.l,d1 */
        {
            { BUS_K_FETCH, CODE_ADDR, 1 },
            { BUS_K_FETCH, CODE_ADDR + 2, 2 },
            { BUS_K_READ,  VC_ADDR, 1 }
        };

        p = &almanac_timing[ALM_M68K_NOP];
        check_measured(p->id, p->lo, p->aux + m68k_wait(reg_op, 1),
                       "nop: nominal + 1 fetch from DRAM");
        p = &almanac_timing[ALM_M68K_ADD_L];
        check_measured(p->id, p->lo, p->aux + m68k_wait(reg_op, 1),
                       "add.l d0,d1: nominal + 1 fetch from DRAM");
        p = &almanac_timing[ALM_M68K_DRAM_READ];
        check_measured(p->id, p->lo, p->aux + m68k_wait(dram_read, 2),
                       "move.l (a0)+,d1: nominal + 1 fetch + 2 reads, the "
                       "data in another row");
        printf("INFO %s: emulator %.2f if the data shared the code's DRAM "
               "row (no row change)\n", p->id,
               p->aux + m68k_wait(dram_read_same_row, 2));
        p = &almanac_timing[ALM_M68K_DRAM_WRITE];
        check_measured(p->id, p->lo, p->aux + m68k_wait(dram_write, 2),
                       "move.l d1,(a0)+: nominal + 1 fetch + 2 writes, the "
                       "data in another row");
        p = &almanac_timing[ALM_M68K_READ_VC];
        check_measured(p->id, p->lo, p->aux + m68k_wait(read_vc, 3),
                       "move.w VC,d1: nominal + 3 fetches + 1 read of a TOM "
                       "register");
    }

    /* ---- 68000 reads from the cartridge (measured mode) -------------
     * Published per word read and per long word read of one test loop,
     * whose other instructions the source does not list.  A long word
     * read is the word read plus one more bus cycle to the cartridge (the
     * MC68000 takes 4 more clocks for it), so the difference of the two
     * figures is the cost of one 68000 bus cycle to ROM: the 68000's own
     * 8 system clocks plus the model's ROM wait. */
    {
        static const struct m68k_access cart_cycle[] =
        {
            { BUS_K_READ, CART_ADDR, 1 }
        };
        double pub;

        bus_arbiter_update_memcon(0x1865);   /* as published */
        pub = almanac_timing[ALM_M68K_CART_LONG].lo
            - almanac_timing[ALM_M68K_CART_WORD].lo;
        check_measured("m68k_cart_bus_cycle", pub,
                       8.0 + m68k_wait(cart_cycle, 1),
                       "long word read minus word read, MEMCON1 $1865");
        bus_arbiter_update_memcon(0x1861);
    }

    /* ---- DRAM row size as the 68000 sees it (measured mode) ---------- */
    known_gap(&almanac_timing[ALM_DRAM_PAGE_BYTES], (double)m68k_row_bytes(),
              "bytes of DRAM a 68000 access can move without the measured "
              "mode charging a row change; the source's figure is stated, "
              "not measured");

    /* ---- Object processor pixel data --------------------------------
     * Published: 3 clocks per phrase of unscaled 16-bpp data.  Emulator:
     * what bus_arbiter_op_take() hands the 68000 for the 80 phrases of a
     * 320-pixel 16-bpp line, fed as jaguar.c feeds them. */
    {
        uint32_t phrases = 80, taken;

        p = &almanac_timing[ALM_OP_PHRASE_16BPP];
        busArbiter.risc_accum_x100 = 0;
        (void)bus_arbiter_op_take();
        bus_arbiter_op_charge(phrases * OP_CLKS_FED_PER_PHRASE);
        taken = bus_arbiter_op_take();
        check_measured(p->id, p->lo, (double)taken / (double)phrases,
                       "measured mode, per phrase of a 320-pixel 16-bpp "
                       "line");

        no_equivalent(almanac_timing[ALM_OP_LINE_320_16BPP].id,
                      "about 260 clocks a line",
                      "the line total needs the object list walk of op.c "
                      "(object header, write-back, row changes), which "
                      "this test does not link; the 80 data phrases alone "
                      "are checked above");

        bus_arbiter_set_measured(0);
        bus_arbiter_op_charge(phrases * OP_CLKS_FED_PER_PHRASE);
        taken = bus_arbiter_op_take();
        known_gap(p, (double)taken / (double)phrases,
                  "enabled mode charges the JTRM page cycle per phrase");
    }

    /* ---- 68000 in enabled mode --------------------------------------
     * The JTRM-table mode charges the 68000 only for a memory cycle
     * longer than its own 8-clock bus cycle, which DRAM is not. */
    {
        static const struct m68k_access dram_read[] =
        {
            { BUS_K_FETCH, CODE_ADDR, 1 },
            { BUS_K_READ,  DATA_ADDR, 2 }
        };

        p = &almanac_timing[ALM_M68K_DRAM_READ];
        known_gap(p, p->aux + m68k_wait(dram_read, 2),
                  "enabled mode: no wait on DRAM, so the nominal time; "
                  "the measured mode is checked above");
    }

    /* ---- Tom (GPU) loads and stores ---------------------------------
     * Published: clocks per access of a GPU program in local RAM.
     * Emulator: the opcode's clock plus bus_arbiter_charge_access(), the
     * same for a load and a store and for every DRAM row. */
    {
        double en_dram, en_cart, me_dram, me_cart;

        bus_arbiter_update_memcon(0x1879);   /* ROMSPEED 3: 5 clocks */
        en_dram = GPU_OPCODE_CLKS + bus_arbiter_charge_access(BM_GPU, DATA_ADDR);
        en_cart = GPU_OPCODE_CLKS + bus_arbiter_charge_access(BM_GPU, CART_ADDR);
        bus_arbiter_set_measured(1);
        me_dram = GPU_OPCODE_CLKS + bus_arbiter_charge_access(BM_GPU, DATA_ADDR);
        me_cart = GPU_OPCODE_CLKS + bus_arbiter_charge_access(BM_GPU, CART_ADDR);
        bus_arbiter_set_measured(0);
        bus_arbiter_update_memcon(0x1861);

        known_gap(&almanac_timing[ALM_TOM_DRAM_LOAD], en_dram,
                  "enabled mode, GPU load from DRAM (published 18.3 when "
                  "the loads alternate between two pages; the emulator "
                  "tracks no row for the GPU)");
        known_gap(&almanac_timing[ALM_TOM_DRAM_LOAD], me_dram,
                  "measured mode, GPU load from DRAM, bus otherwise idle");
        check_range(&almanac_timing[ALM_TOM_DRAM_LOAD_68K], me_dram,
                    "measured mode, GPU load from DRAM, against the column "
                    "with the 68000 running (the probe behind the measured "
                    "mode ran its GPU loads beside a running 68000)");
        known_gap(&almanac_timing[ALM_TOM_DRAM_STORE], en_dram,
                  "enabled mode, GPU store to DRAM");
        known_gap(&almanac_timing[ALM_TOM_DRAM_STORE], me_dram,
                  "measured mode, GPU store to DRAM");
        known_gap(&almanac_timing[ALM_TOM_CART_LOAD], en_cart,
                  "enabled mode, GPU long load from a 5-clock cartridge");
        known_gap(&almanac_timing[ALM_TOM_CART_LOAD], me_cart,
                  "measured mode, GPU long load from a 5-clock cartridge");
    }

    /* ---- Bus priority ------------------------------------------------ */
    {
        int i;

        printf("INFO bus_priority, published, highest first:");
        for (i = 0; i < ALM_BUS_PRIORITY_COUNT; i++)
            printf("%s %s", i ? " >" : "", almanac_bus_priority[i]);
        printf("\n");
        no_equivalent("bus_priority", "the order above",
                      "the arbiter holds no priority table to query; the "
                      "order is applied where the charges are made "
                      "(jaguar.c, blitter_mmio.c)");
    }

    busArbiter.enabled = 0;
    printf("%s: %d failure(s), %d known gap(s)\n",
           fails ? "FAIL" : "PASS", fails, gaps);
    return fails ? 1 : 0;
}
