/* test_dram_timing.c — unit test for the symmetric DRAM self-cost timing
 * (the GPU self-stall and 68K self-cost extracted from the full bus arbiter, PR #169).
 *
 * The model: each master (GPU, 68K) pays DRAM access cost for its own
 * memory accesses — a LOAD/STORE that leaves local RAM pays system
 * clocks (base + page-miss from MEMCON1), multiplied by scale.  Local
 * RISC RAM is free only for the owning processor (internal bus); the
 * 68K accessing RISC local RAM incurs an I/O-bus transaction (~2
 * clocks).  The 68K-side cost is carried across calls to handle the
 * 68K's half-system-clock rate.  Disabled costs nothing anywhere.
 * There is NO cross-processor penalty: charging the 68K for GPU/blitter
 * bus traffic was measured to slow innocent 68K-paced work (real-BIOS
 * boot logo animation) and is deliberately not implemented.
 *
 * Links bus_arbiter.c directly (like test_jlink does jlink.c).
 */
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include "../src/core/bus_arbiter.h"

static int fails = 0;

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

int main(void)
{
    uint32_t ext1, scaled;

    bus_arbiter_init();
    check(busArbiter.enabled == 0, "init: disabled by default");
    bus_arbiter_update_memcon(0x1861);   /* power-on default */
    check(busArbiter.dram_row_miss == 3 && busArbiter.rom_clocks == 10,
          "MEMCON1 0x1861 -> DRAMSPEED 0b11 row_miss=3, ROMSPEED 0b00 rom_clocks=10");

    /* FASTROM (bit 7) overrides ROMSPEED to 2 clocks. Check it, then
     * restore power-on timing so it doesn't affect what follows. */
    bus_arbiter_update_memcon(0x1861 | 0x80);
    check(busArbiter.rom_clocks == 2, "FASTROM overrides rom_clocks to 2");
    bus_arbiter_update_memcon(0x1861);

    busArbiter.enabled = 1;
    busArbiter.contention_scale = 1;

    /* Local GPU/DSP RAM are on internal buses: no DRAM transaction. */
    check(bus_arbiter_charge_access(BM_GPU, 0x00F03000) == 0,
          "GPU local RAM costs 0");
    check(bus_arbiter_charge_access(BM_GPU, 0x00F1B000) == 0,
          "DSP local RAM costs 0");

    /* Main DRAM costs page cycle + row-miss overhead (2 + 3 at defaults,
     * per JTRM MEMCON1 DRAMSPEED=0b11 -> precharge 2, RAS-to-CAS 1). */
    ext1 = bus_arbiter_charge_access(BM_GPU, 0x00080000);
    check(ext1 == 5, "main DRAM access costs page+row-miss (5 clocks)");

    /* Cart ROM is ROMSPEED-derived (bits 3-4 = 0 at reset -> 10 clocks). */
    check(bus_arbiter_charge_access(BM_GPU, 0x00800000) == 10,
          "cart ROM access costs ROMSPEED clocks (10 at reset)");
    check(bus_arbiter_charge_access(BM_GPU, 0x00E00000) == 10,
          "bootstrap ROM bank uses ROMSPEED timing");
    check(bus_arbiter_charge_access(BM_GPU, 0x00F00050) == 2,
          "TOM/JERRY register access costs 2 clocks");

    /* Calibration scale multiplies the charge. */
    busArbiter.contention_scale = 8;
    scaled = bus_arbiter_charge_access(BM_GPU, 0x00080000);
    check(scaled == ext1 * 8, "scale 8x multiplies the DRAM cost by 8");

    /* Slower DRAMSPEED settings track MEMCON1. */
    bus_arbiter_update_memcon(0x0000);   /* DRAMSPEED 0b00 -> row-miss 7 */
    busArbiter.contention_scale = 1;
    check(bus_arbiter_charge_access(BM_GPU, 0x00080000) == 9,
          "DRAMSPEED 0b00 -> 2+7 clocks");

    /* ---- 68K half (symmetric self-cost) ---- */

    /* Restore power-on timing for the 68K checks. */
    bus_arbiter_update_memcon(0x1861);
    busArbiter.contention_scale = 1;

    /* GPU/DSP local RAM is free only for the owning RISC.  For the 68K
     * it is modeled as an I/O-bus transaction: IO_BUS_CLOCKS_ESTIMATE
     * (2, unsourced -- no JTRM figure found for 68K access to RISC
     * local RAM; this is a model assertion, not a hardware fact). */
    check(bus_arbiter_charge_access(BM_CPU, 0x00F03000) == 2,
          "68K access to GPU local RAM charged IO_BUS_CLOCKS_ESTIMATE (2, unsourced)");
    check(bus_arbiter_charge_access(BM_CPU, 0x00F1B000) == 2,
          "68K access to DSP local RAM charged IO_BUS_CLOCKS_ESTIMATE (2, unsourced)");
    check(bus_arbiter_charge_access(BM_GPU, 0x00F03000) == 0,
          "GPU access to GPU local RAM still free");

    /* bus_arbiter_m68k_access charges only WAIT STATES -- the excess of
     * an access over M68K_BUS_CYCLE_SYSCLKS (8), which is the four CPU
     * clocks an MC68000 bus cycle already takes and which the datasheet
     * instruction timings already include.  It then converts system
     * clocks to 68K cycles (the 68K runs at system/2), carrying an odd
     * clock.  Charging the absolute access cost instead double-counted
     * that baseline. */

    /* Main DRAM at MEMCON1 0x1861 costs 5 sysclks -- FASTER than the
     * CPU's own bus cycle, so the 68K never waits on it. */
    busArbiter.m68k_sysclk_carry = 0;
    check(bus_arbiter_m68k_access(0x00080000, 1, 100) == 0,
          "DRAM (5 sysclks) is faster than a 68K bus cycle: no stall");
    check(busArbiter.m68k_sysclk_carry == 0,
          "no carry from a free access");
    check(bus_arbiter_m68k_access(0x00080000, 2, 100) == 0,
          "longword to DRAM still free");

    /* I/O bus (2 sysclks) likewise costs the 68K nothing. */
    check(bus_arbiter_m68k_access(0x00F00050, 1, 100) == 0,
          "I/O (2 sysclks) does not stall the 68K");

    /* Cart ROM at ROMSPEED=0 costs 10 sysclks: 2 over the baseline,
     * i.e. 1 68K cycle.  This is the only thing that stalls the CPU at
     * the reset MEMCON1 -- and it is why 68K code executing from cart
     * ROM runs measurably slower than its datasheet cycle counts. */
    check(bus_arbiter_m68k_access(0x00800000, 1, 100) == 1,
          "cart ROM (10 sysclks) stalls 1 68K cycle per access");
    check(busArbiter.m68k_sysclk_carry == 0,
          "even wait leaves no carry");
    check(bus_arbiter_m68k_access(0x00800000, 2, 100) == 2,
          "longword from cart ROM stalls 2 68K cycles");

    /* Odd waits carry.  DRAMSPEED=0 gives row-miss 7, so DRAM costs
     * 2 + 7 = 9 sysclks -- 1 over the baseline, an odd number.  Carry
     * units are sysclk-hundredths (sysclks x scale_pct, modulo 200), so
     * the carried odd clock reads as 100, not 1. */
    bus_arbiter_update_memcon((uint16_t)(0x1861 & ~0x0060));
    busArbiter.m68k_sysclk_carry = 0;
    check(bus_arbiter_m68k_access(0x00080000, 1, 100) == 0,
          "slow DRAM: 1 sysclk of wait is less than one 68K cycle");
    check(busArbiter.m68k_sysclk_carry == 100,
          "odd system clock carried (100 hundredths)");
    check(bus_arbiter_m68k_access(0x00080000, 1, 100) == 1,
          "carry + 1 sysclk completes a 68K cycle");
    check(busArbiter.m68k_sysclk_carry == 0,
          "carry drained");
    bus_arbiter_update_memcon(0x1861);

    /* --- Cycle-domain contract under m68k_clock_scale (#318) --------
     * Wait states are wall time: an overclocked 68K's budget holds
     * scale/100 cycles per stock cycle, so the SAME wall wait must
     * consume scale/100 times the cycles.  cycles = sysclks*pct/200. */

    /* 2x: cart ROM's 2-sysclk wait = 1 stock cycle = 2 scaled cycles. */
    busArbiter.m68k_sysclk_carry = 0;
    check(bus_arbiter_m68k_access(0x00800000, 1, 200) == 2,
          "2x scale: cart ROM wait charges 2 scaled cycles (same wall time)");
    check(busArbiter.m68k_sysclk_carry == 0,
          "2x scale: even conversion leaves no carry");

    /* 0.5x: the same wait is half a scaled cycle -- carried, then
     * completed by the next access. */
    busArbiter.m68k_sysclk_carry = 0;
    check(bus_arbiter_m68k_access(0x00800000, 1, 50) == 0,
          "0.5x scale: one ROM wait is sub-cycle, carried");
    check(busArbiter.m68k_sysclk_carry == 100,
          "0.5x scale: half a scaled cycle in the carry");
    check(bus_arbiter_m68k_access(0x00800000, 1, 50) == 1,
          "0.5x scale: second ROM wait completes a scaled cycle");
    check(busArbiter.m68k_sysclk_carry == 0,
          "0.5x scale: carry drained");

    /* --- DRAM refresh model (MEMCON2 REFRATE) --------------------- */
    bus_arbiter_update_memcon(0x1861);   /* DRAMSPEED=3 */
    bus_arbiter_update_memcon2(0x35CC);  /* TOM reset value: REFRATE=5 */
    check(busArbiter.refrate == 5, "MEMCON2 0x35CC -> REFRATE 5");
    check(busArbiter.dram_refresh_clks == 3,
          "DRAMSPEED 3 -> refresh cycle costs 3 clocks");
    busArbiter.refresh_clk_carry = 0;
    /* One NTSC halfline = 845 system clocks.  REFRATE=5 -> request
     * period 64*6 = 384 clocks -> 2 refreshes owed, remainder 77,
     * cost 2 * 3 = 6 clocks. */
    check(bus_arbiter_refresh_clocks(845) == 6,
          "845-clock halfline steals 2 refresh cycles (6 clocks)");
    check(busArbiter.refresh_clk_carry == 77,
          "refresh remainder carries across halflines");
    check(bus_arbiter_refresh_clocks(845) == 6,
          "second halfline: (77+845)/384 = 2 again");
    check(busArbiter.refresh_clk_carry == 154, "carry accumulates");
    bus_arbiter_update_memcon2(0x0000);  /* REFRATE=0 */
    check(bus_arbiter_refresh_clocks(10000) == 0,
          "REFRATE 0 disables refresh entirely");
    bus_arbiter_update_memcon2(0x35CC);
    /* Slower DRAM costs more per refresh: DRAMSPEED=0 -> 5 clocks. */
    bus_arbiter_update_memcon(0x1861 & ~0x60);
    check(busArbiter.dram_refresh_clks == 5,
          "DRAMSPEED 0 -> refresh cycle costs 5 clocks");
    bus_arbiter_update_memcon(0x1861);

    /* --- OP occupancy accumulator --------------------------------- */
    busArbiter.contention_scale = 1;
    check(bus_arbiter_op_take() == 0, "OP accumulator starts empty");
    bus_arbiter_op_charge(80);   /* e.g. 40 phrases page-mode */
    bus_arbiter_op_charge(6);    /* row-miss surcharge */
    check(bus_arbiter_op_take() == 86, "OP accumulator sums charges");
    check(bus_arbiter_op_take() == 0, "OP accumulator drains on take");
    /* Calibration scale (dev-only env) multiplies on drain. */
    busArbiter.contention_scale = 4;
    bus_arbiter_op_charge(10);
    check(bus_arbiter_op_take() == 40, "contention_scale applies to OP clocks");
    busArbiter.contention_scale = 1;

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    /* ---- DSP half (issue #313, timing-campaign S1) ----
     * JERRY's own local bus is $F18000-$F1FFFF (DSP_MEM.NET); GPU RAM
     * is a main-bus transaction for it.  JERRY has a 16-bit external
     * interface (JTRM v8 p.97), so a LONG transfer is two word cycles
     * (JMEM.NET): first word at full cost, a 1-clock pause, then the
     * second word -- a DRAM page hit (2) on the same row, a full repeat
     * for ROM and I/O. */
    bus_arbiter_update_memcon(0x1861);
    busArbiter.contention_scale = 1;
    check(bus_arbiter_dsp_access(0x00F1B000, 1) == 0,
          "DSP: own local RAM free");
    check(bus_arbiter_dsp_access(0x00F1A100, 1) == 0,
          "DSP: own control registers free");
    check(bus_arbiter_dsp_access(0x00F03000, 0) == 2,
          "DSP: GPU local RAM is a main-bus I/O transaction (2)");
    check(bus_arbiter_dsp_access(0x00080000, 0) == 5,
          "DSP: DRAM word = 2 + row_miss 3");
    check(bus_arbiter_dsp_access(0x00080000, 1) == 5 + 1 + 2,
          "DSP: DRAM long = word + pause 1 + page-hit word 2");
    check(bus_arbiter_dsp_access(0x00800000, 1) == 10 + 1 + 10,
          "DSP: cart ROM long = two full ROM cycles + pause");
    check(bus_arbiter_dsp_access(0x00F00050, 1) == 2 + 1 + 2,
          "DSP: TOM register long = two I/O cycles + pause");
    busArbiter.contention_scale = 2;
    check(bus_arbiter_dsp_access(0x00080000, 1) == 8,
          "DSP: contention_scale (VJ_DRAM_SCALE) does not scale the DSP");
    busArbiter.contention_scale = 1;

    /* Measured mode: the 68K's wait is by where the cycle goes.  100
     * accesses a call, the carry cleared before each, in 68K cycles. */
    {
        uint32_t rom0, rom1, rom2, ram_new, ram_same, off;

        busArbiter.enabled = 1;
        bus_arbiter_set_measured(1);
        busArbiter.m68k_kind = BUS_K_FETCH;
        bus_arbiter_update_memcon(0x1865);            /* ROMSPEED 0: 10 clocks */
        busArbiter.m68k_sysclk_carry = 0;
        rom0 = bus_arbiter_m68k_access(0x00802000, 100, 100);
        bus_arbiter_update_memcon(0x186D);            /* ROMSPEED 1: 8 clocks */
        busArbiter.m68k_sysclk_carry = 0;
        rom1 = bus_arbiter_m68k_access(0x00802000, 100, 100);
        bus_arbiter_update_memcon(0x1875);            /* ROMSPEED 2: 6 clocks */
        busArbiter.m68k_sysclk_carry = 0;
        rom2 = bus_arbiter_m68k_access(0x00802000, 100, 100);
        bus_arbiter_update_memcon(0x1865);
        busArbiter.m68k_sysclk_carry = 0;
        ram_new = bus_arbiter_m68k_access(0x00004000, 100, 100);
        busArbiter.m68k_sysclk_carry = 0;
        ram_same = bus_arbiter_m68k_access(0x00004800, 100, 100);
        check(rom0 > ram_same * 3,
              "measured: code in ROM at ROMSPEED 0 waits several times a DRAM fetch");
        check(rom0 - rom1 == 100 && rom1 - rom2 == 100,
              "measured: each ROMSPEED step takes 2 sysclks (1 68K cycle) off a ROM cycle");
        check(ram_new > ram_same && ram_new - ram_same <= 3,
              "measured: a DRAM row change costs once, not per access");
        busArbiter.m68k_kind = BUS_K_WRITE;
        busArbiter.m68k_sysclk_carry = 0;
        check(bus_arbiter_m68k_access(0x00004800, 100, 100) > ram_same,
              "measured: a DRAM write waits longer than a fetch");
        busArbiter.m68k_kind = BUS_K_READ;

        /* $E40000-$EFFFFF is not ROM: DRAM-priced like the arbiter's map. */
        busArbiter.m68k_kind = BUS_K_FETCH;
        busArbiter.m68k_sysclk_carry = 0;
        (void)bus_arbiter_m68k_access(0x00E80000, 1, 100);   /* settle the row */
        busArbiter.m68k_sysclk_carry = 0;
        check(bus_arbiter_m68k_access(0x00E80000, 100, 100) == ram_same,
              "measured: $E40000-$EFFFFF is priced as DRAM, not ROM");
        busArbiter.m68k_kind = BUS_K_READ;

        /* A GPU load from DRAM: the bus probe's console ran a four-
         * instruction GPU loop at 7 clocks a turn in its own RAM and 30
         * with one DRAM load in it; Budfolk's Almanac publishes 25.3 to
         * 26.0 clocks for the load beside a running 68000.  The load
         * holds the GPU for about that, not for two loads' worth. */
        {
            uint32_t gpu_dram = bus_arbiter_charge_access(BM_GPU, 0x00080000);
            check(gpu_dram >= 23 && gpu_dram <= 28,
                  "measured: a GPU load from DRAM costs 23 to 28 sysclks");
        }
        /* A DSP long load, two word cycles on JERRY's 16-bit bus: the
         * probe's console ran the same loop at 41 clocks a turn with the
         * gateway's 4 clocks in it. */
        {
            uint32_t dsp_dram = bus_arbiter_dsp_access(0x00080000, 1);
            check(dsp_dram >= 35 && dsp_dram <= 39,
                  "measured: a DSP long load from DRAM costs 35 to 39 sysclks");
        }

        /* Re-applying the option (an unrelated option change) keeps the
         * row and the pending RISC traffic; a mode change clears them. */
        busArbiter.m68k_row = 0x4;
        busArbiter.risc_accum_x100 = 1234;
        bus_arbiter_set_measured(1);
        check(busArbiter.m68k_row == 0x4 && busArbiter.risc_accum_x100 == 1234,
              "measured: re-applying the same mode keeps the row and RISC traffic");

        /* Savestate chunk "BAM1" round-trips, and an older state (no
         * magic: zero-filled tail) loads as idle. */
        {
            uint8_t blob[16];
            size_t n;
            memset(blob, 0, sizeof(blob));
            n = bus_arbiter_measured_state_save(blob);
            check(n == bus_arbiter_measured_state_size(), "BAM1: save writes its size");
            busArbiter.m68k_row = 0x99;
            busArbiter.risc_accum_x100 = 7;
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_row == 0x4 && busArbiter.risc_accum_x100 == 1234,
                  "BAM1: load restores the row and RISC traffic");
            memset(blob, 0, sizeof(blob));
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_row == 0xFFFFFFFFu && busArbiter.risc_accum_x100 == 0,
                  "BAM1: a state without the chunk loads as idle");

            /* ...and so does the CPU-interrupt bus priority flag */
            busArbiter.m68k_irq_prio = 1;
            n = bus_arbiter_measured_state_save(blob);
            check(n == 13 && n == bus_arbiter_measured_state_size(),
                  "BAM1: 13 bytes with the interrupt priority flag");
            busArbiter.m68k_irq_prio = 0;
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_irq_prio == 1, "BAM1: load restores the interrupt priority flag");
            busArbiter.m68k_irq_handler = M68K_HANDLER_RESUMED;
            bus_arbiter_measured_state_save(blob);
            bus_arbiter_irq_reset();
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_irq_prio == 1
                  && busArbiter.m68k_irq_handler == M68K_HANDLER_RESUMED,
                  "BAM1: load restores a handler that has written INT2");
            blob[12] = 0;
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_irq_prio == 0, "BAM1: a clear flag loads clear");
            busArbiter.m68k_irq_prio = 1;
            memset(blob, 0, sizeof(blob));
            bus_arbiter_measured_state_load(blob);
            check(busArbiter.m68k_irq_prio == 0,
                  "BAM1: a state without the chunk loads with no interrupt outstanding");
        }

        /* CPU interrupt priority: a second request that lands inside a
         * handler, before its INT2 write, still gets its own priority. */
        bus_arbiter_irq_reset();
        bus_arbiter_irq_request();
        bus_arbiter_irq_enter();
        bus_arbiter_irq_request();
        bus_arbiter_irq_resume();
        check(busArbiter.m68k_irq_prio == 1, "irq priority: INT2 in a handler keeps it");
        bus_arbiter_irq_mask(7);
        check(busArbiter.m68k_irq_prio == 1, "irq priority: a raised mask keeps it");
        bus_arbiter_irq_mask(0);
        check(busArbiter.m68k_irq_prio == 0, "irq priority: the RTE ends it");
        bus_arbiter_irq_enter();
        check(busArbiter.m68k_irq_prio == 1,
              "irq priority: the second request's handler has it");
        bus_arbiter_irq_resume();
        bus_arbiter_irq_mask(0);
        check(busArbiter.m68k_irq_prio == 0, "irq priority: and gives it back");
        bus_arbiter_irq_reset();

        bus_arbiter_set_measured(0);
        busArbiter.m68k_sysclk_carry = 0;
        off = bus_arbiter_m68k_access(0x00802000, 100, 100);
        check(off == 100, "measured off: ROM back to the table's 10 clocks (2 over the 68K's 8)");
        busArbiter.enabled = 0;
    }

    return fails ? 1 : 0;
}
