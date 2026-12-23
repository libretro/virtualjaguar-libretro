/*
 * bus_arbiter.c — GPU external-memory access timing.
 *
 * See bus_arbiter.h for scope and history.
 *
 * MiSTer reference: rtl/Rework/arb.v, mem.v, gateway.v
 */

#include "bus_arbiter.h"
#include "bus_profile.h"
#include "bus_trace.h"
#include <string.h>
#include <stdlib.h>
#include "bus_timeline.h"

struct BusArbiter busArbiter;

/* DRAMSPEED field (MEMCON1 bits 5-6) -> row-change (page miss) overhead,
 * in system clocks (precharge + RAS-to-CAS from the JTRM MEMCON1 table):
 *   DRAMSPEED  precharge  RAS-to-CAS  refresh  row-miss overhead
 *       0          4          3          5           7
 *       1          4          3          4           7
 *       2          3          2          4           5
 *       3          2          1          3           3
 * Page-mode (page hit) cycle time is always 2 clocks, fixed -- that is
 * DRAM_PAGE_CYCLE below, independent of DRAMSPEED. */
static const uint8_t dram_row_miss_table[4] = { 7, 7, 5, 3 };

/* Fixed page-mode (page hit) cycle time, per JTRM: "The page mode cycle
 * time is always two clock cycles." */
#define DRAM_PAGE_CYCLE 2

/* ROMSPEED field (MEMCON1 bits 3-4) -> ROM cycle time in system clocks,
 * per JTRM: 0=10, 1=8, 2=6, 3=5.  FASTROM (bit 7) overrides to 2 clocks
 * ("for test purposes only"). */
static const uint8_t rom_speed_table[4] = { 10, 8, 6, 5 };
#define ROM_FASTROM_CLOCKS 2

/* DRAMSPEED field -> cost of one refresh cycle in system clocks (the
 * "refresh" column of the JTRM MEMCON1 table, transcribed above). */
static const uint8_t dram_refresh_table[4] = { 5, 4, 4, 3 };

/* 68K access to GPU/DSP local RAM (an I/O-bus transaction for the 68K,
 * free for the owning RISC's internal bus) and to TOM/JERRY registers.
 * Estimate only: no JTRM figure was found for 68K/RISC-local-RAM access
 * cost.  IOSPEED (MEMCON1 bits 11-12) governs EXTERNAL peripherals, a
 * different bus, so it does not source this number. */
#define IO_BUS_CLOCKS_ESTIMATE 2

/* One MC68000 bus cycle with no wait states, expressed in system clocks:
 * four CPU clocks (S0-S7), and the Jaguar clocks the 68K at half the
 * system clock.  See bus_arbiter_m68k_access() for why the 68K is charged
 * only the excess of an access over this. */
#define M68K_BUS_CYCLE_SYSCLKS 8

/* Bus timeline (bus_timeline.h): `n` 68K bus cycles, each the 68K's own
 * 8-sysclk cycle, plus `wait_x100` sysclk-hundredths of wait states.  The
 * BUSTL_* hooks below sit just ahead of the profiler's tallies. */
#define BUSTL_M68K_CYCLES(n, wait_x100) \
    BUSTL_ACCESS(BUSTL_M68K, (n) * (M68K_BUS_CYCLE_SYSCLKS * 100u) + (wait_x100))

/* measured mode defaults (bus_arbiter.h): fitted to two bus probes run on
 * an NTSC Jaguar (2026-12-03): 68K loops in ROM and in DRAM with and
 * without data cycles, the same while the GPU and the DSP load from DRAM,
 * and blits by kind and size, all timed with the frame and line counters.
 * See bus_arbiter_set_measured(). */
#define MEASURED_M68K_OVERHEAD_X100 930
#define MEASURED_OP_SCALE_PCT       160
#define MEASURED_BLIT_W_X100        220
#define MEASURED_W_FETCH_X100       283
#define MEASURED_W_READ_X100        283
#define MEASURED_W_WRITE_X100       492
#define MEASURED_RISC_X100          700
#define MEASURED_RISC_CAP           420
#define MEASURED_BLIT_RS_X100       920
#define MEASURED_BLIT_RD_X100       230
/* The GPU's ROM/DRAM access as a percentage of the table cost.  The
 * console ran the probe's four-instruction GPU loop at 7 clocks a turn
 * in its own RAM and 30 with one DRAM load in it.  The gateway takes one
 * bus transaction at a time (gpu.c, GPUPipeMemAccess), so the loop then
 * turns once per transaction: issue 2 + grant 2 + 26.  This was 1100
 * (55 clocks) while the pipeline model let two loads share the bus,
 * which fitted the loop's rate with twice the real cost per load. */
#define MEASURED_GPU_PCT            520
#define MEASURED_W_ROM_X100         1180
#define MEASURED_W_MISS_X100        450
#define MEASURED_RISC_DSP_X100      950
/* The DSP's ROM/DRAM access likewise.  The console ran the probe's loop
 * at 41 clocks a turn with one DRAM long load in it (the 68K running);
 * the gateway takes one bus transaction at a time (dsp.c,
 * DSPPipeMemAccess), so a turn is issue 2 + grant 2 + 37.  This was 1105
 * (88 clocks a long) while the pipeline model let two loads share the
 * bus, twice the real cost for code that waits for its data: a DSP mixing
 * samples from DRAM ran out of time and dropped output samples
 * (Cybermorph's music). */
#define MEASURED_DSP_PCT            460

void bus_arbiter_init(void)
{
    memset(&busArbiter, 0, sizeof(busArbiter));
    /* Match reset MEMCON1 = 0x1861: DRAMSPEED=3 -> row_miss 3,
     * ROMSPEED=0, FASTROM=0 -> rom_clocks 10. */
    busArbiter.dram_row_miss = 3;
    busArbiter.rom_clocks = 10;
    busArbiter.dram_refresh_clks = 3;
    /* Match TOM reset MEMCON2 = 0x35CC: REFRATE = 5. */
    busArbiter.refrate = 5;
    /* Default OFF: timing modeling is experimental and must be a
     * zero-behavior-change opt-in.  check_variables() enables it when
     * the virtualjaguar_dram_timing core option is set. */
    busArbiter.enabled = 0;
    busArbiter.contention_scale = 1;
}

void bus_arbiter_set_measured(int on)
{
    const char *e;
    uint8_t was = busArbiter.measured;

    busArbiter.measured = on ? 1 : 0;
    busArbiter.m68k_overhead_x100 = MEASURED_M68K_OVERHEAD_X100;
    busArbiter.op_scale_pct = MEASURED_OP_SCALE_PCT;
    busArbiter.blit_w_x100 = MEASURED_BLIT_W_X100;
    busArbiter.w_fetch_x100 = MEASURED_W_FETCH_X100;
    busArbiter.w_read_x100 = MEASURED_W_READ_X100;
    busArbiter.w_write_x100 = MEASURED_W_WRITE_X100;
    busArbiter.risc_x100 = MEASURED_RISC_X100;
    busArbiter.risc_cap = MEASURED_RISC_CAP;
    busArbiter.blit_rs_x100 = MEASURED_BLIT_RS_X100;
    busArbiter.blit_rd_x100 = MEASURED_BLIT_RD_X100;
    busArbiter.gpu_pct = MEASURED_GPU_PCT;
    busArbiter.w_rom_x100 = MEASURED_W_ROM_X100;
    busArbiter.w_miss_x100 = MEASURED_W_MISS_X100;
    busArbiter.risc_dsp_x100 = MEASURED_RISC_DSP_X100;
    busArbiter.dsp_pct = MEASURED_DSP_PCT;
    if (busArbiter.measured != was)
    {
        busArbiter.m68k_row = 0xFFFFFFFFu;
        busArbiter.risc_accum_x100 = 0;
    }
    if (!on)
        return;
    e = getenv("VJ_W_ROM");
    if (e && e[0])
        busArbiter.w_rom_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_W_MISS");
    if (e && e[0])
        busArbiter.w_miss_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_RISC_DSP");
    if (e && e[0])
        busArbiter.risc_dsp_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_DSP_PCT");
    if (e && e[0])
        busArbiter.dsp_pct = (uint16_t)atoi(e);
    e = getenv("VJ_W_FETCH");
    if (e && e[0])
        busArbiter.w_fetch_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_W_READ");
    if (e && e[0])
        busArbiter.w_read_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_W_WRITE");
    if (e && e[0])
        busArbiter.w_write_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_BLIT_RS");
    if (e && e[0])
        busArbiter.blit_rs_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_BLIT_RD");
    if (e && e[0])
        busArbiter.blit_rd_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_GPU_PCT");
    if (e && e[0])
        busArbiter.gpu_pct = (uint16_t)atoi(e);
    e = getenv("VJ_RISC_CAP");
    if (e && e[0])
        busArbiter.risc_cap = (uint16_t)atoi(e);
    e = getenv("VJ_RISC_68K");
    if (e && e[0])
        busArbiter.risc_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_BLIT_W");
    if (e && e[0])
        busArbiter.blit_w_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_M68K_OVERHEAD");
    if (e && e[0])
        busArbiter.m68k_overhead_x100 = (uint16_t)atoi(e);
    e = getenv("VJ_OP_SCALE");
    if (e && e[0])
        busArbiter.op_scale_pct = (uint16_t)atoi(e);
}

void bus_arbiter_update_memcon(uint16_t memcon1)
{
    uint8_t dramspeed;
    uint8_t romspeed;
    dramspeed = (memcon1 >> 5) & 0x03;
    romspeed = (memcon1 >> 3) & 0x03;
    busArbiter.dram_row_miss = dram_row_miss_table[dramspeed];
    busArbiter.rom_clocks = (memcon1 & 0x80) ? ROM_FASTROM_CLOCKS
                                              : rom_speed_table[romspeed];
    busArbiter.dram_refresh_clks = dram_refresh_table[dramspeed];
}

static uint32_t bus_arbiter_dram_cost(uint32_t addr)
{
    /* GPU local RAM: 0xF03000-0xF03FFF — no bus transaction */
    if (addr >= 0xF03000 && addr <= 0xF03FFF)
        return 0;

    /* DSP local RAM: 0xF1B000-0xF1CFFF — no bus transaction */
    if (addr >= 0xF1B000 && addr <= 0xF1CFFF)
        return 0;

    /* Main DRAM (0x000000-0x1FFFFF): full DRAM access cost.
     * Use page-miss cost as the average — sequential access patterns
     * would get page hits, but without tracking row state, the miss
     * cost is a reasonable average for scattered GPU access patterns. */
    if (addr < 0x200000)
        return DRAM_PAGE_CYCLE + busArbiter.dram_row_miss;

    /* Cartridge ROM (0x800000-0xDFFFFF): ROMSPEED-derived cost from
     * MEMCON1 bits 3-4 (FASTROM override on bit 7).  ROM is the
     * hottest path here — 68K instruction fetches run out of it. */
    if (addr >= 0x800000 && addr < 0xE00000)
        return busArbiter.rom_clocks;

    /* Bootstrap ROM bank ($E00000-$E3FFFF): same ROMSPEED-derived
     * timing as the cartridge bank (JTRM: both ROM banks share width
     * and speed). */
    if (addr >= 0xE00000 && addr <= 0xE3FFFF)
        return busArbiter.rom_clocks;

    /* TOM/JERRY registers: I/O bus. */
    if (addr >= 0xF00000)
        return IO_BUS_CLOCKS_ESTIMATE;

    /* Default for other addresses (0x200000-0x7FFFFF, 0xE40000-0xEFFFFF):
     * treat as DRAM-equivalent, same approximation as main DRAM above. */
    return DRAM_PAGE_CYCLE + busArbiter.dram_row_miss;
}

/* A measured-mode GPU/DSP access is billed to the 68K (a handover) only
 * while the halfline's RISC hold is under risc_cap: bus_arbiter_op_take()
 * caps what it bills, so an access past the cap takes nothing from it.
 * Read only; it changes no timing. */
static int bus_arbiter_risc_billable(void)
{
    return busArbiter.risc_accum_x100 < (uint32_t)busArbiter.risc_cap * 100u;
}

uint32_t bus_arbiter_charge_access(int master, uint32_t addr)
{
    uint32_t cost;
    cost = bus_arbiter_dram_cost(addr);
    if (cost == 0)
    {
        /* GPU/DSP local RAM: internal bus for the owning RISC (free),
         * but an I/O-bus transaction for the 68K. */
        if (master != BM_CPU)
            return 0;
        cost = IO_BUS_CLOCKS_ESTIMATE;
    }
    if (busArbiter.contention_scale > 1)
        cost *= busArbiter.contention_scale;
    if (busArbiter.measured && master == BM_GPU && (addr & 0xFFFFFF) < 0xE40000)
        cost = (cost * busArbiter.gpu_pct + 50u) / 100u;
    if (master == BM_GPU)
        BUSTL_ACCESS(BUSTL_GPU, cost * 100u);
    if (busArbiter.measured && master != BM_CPU && (addr & 0xFFFFFF) < 0xE40000
        && ((addr & 0xFFFFFF) < 0x200000 || (addr & 0xFFFFFF) >= 0x800000))
    {
        /* billed to the 68K below (op_take): the bus left it, unless the
         * halfline's capped RISC hold is already full */
        BUSPROF_EVENT(BUSPROF_EV_M68K_HANDOVER, bus_arbiter_risc_billable());
        busArbiter.risc_accum_x100 += busArbiter.risc_x100;
    }
    if (master == BM_GPU)
    {
        BUSPROF_ADD(BUSPROF_GPU_BUS, cost * 100u, 1);
        BUSTRACE_NOTE(BT_GPU, cost * 100u);
    }
    return cost;
}

uint32_t bus_arbiter_m68k_access(uint32_t addr, uint32_t naccesses,
                                 uint32_t scale_pct)
{
    uint32_t per_access, sysclks, cycles;

    per_access = bus_arbiter_dram_cost(addr);
    if (per_access == 0)
        per_access = IO_BUS_CLOCKS_ESTIMATE;   /* GPU/DSP local RAM: I/O bus for the 68K */

    if (busArbiter.measured)
    {
        /* ROM and DRAM: a wait by access kind (timing cart); the I/O
         * bus: memory time plus TOM's handshake, in sysclk-hundredths,
         * the part beyond the 68K's own bus cycle being wait states. */
        uint32_t x100;
        if ((addr & 0xFFFFFF) >= 0x800000 && (addr & 0xFFFFFF) < 0xE40000)
        {
            /* Cartridge and bootstrap ROM ($800000-$E3FFFF, the same
             * banks bus_arbiter_dram_cost() prices as ROM): by its
             * speed (1 sysclk per sysclk of rom_clocks below 10, so
             * 2 a ROMSPEED step) */
            uint32_t off = (10u - (busArbiter.rom_clocks < 10 ? busArbiter.rom_clocks : 10u)) * 100u;
            x100 = busArbiter.w_rom_x100 > off ? busArbiter.w_rom_x100 - off : 0u;
            x100 *= naccesses;
            BUSTL_M68K_CYCLES(naccesses, x100);
            BUSPROF_ADD(BUSPROF_M68K_WAIT_ROM, x100, x100 ? naccesses : 0u);
            BUSTRACE_NOTE(BT_M68K, x100);
        }
        else if (addr < 0xF00000)
        {
            /* DRAM (and the DRAM-equivalent gaps of the map): by kind,
             * and a row change before the first cycle */
            uint32_t row = (addr & 0xFFFFFF) >> 12;
            x100 = busArbiter.m68k_kind == BUS_K_FETCH ? busArbiter.w_fetch_x100
                 : busArbiter.m68k_kind == BUS_K_WRITE ? busArbiter.w_write_x100
                 : busArbiter.w_read_x100;
            x100 *= naccesses;
            if (row != busArbiter.m68k_row)
            {
                x100 += busArbiter.w_miss_x100;
                busArbiter.m68k_row = row;
            }
            BUSTL_M68K_CYCLES(naccesses, x100);
            BUSPROF_ADD(BUSPROF_M68K_WAIT_DRAM, x100, x100 ? naccesses : 0u);
            BUSTRACE_NOTE(BT_M68K, x100);
        }
        else
        {
            x100 = per_access * 100u + busArbiter.m68k_overhead_x100;
            if (x100 <= M68K_BUS_CYCLE_SYSCLKS * 100u)
            {
                BUSTL_M68K_CYCLES(naccesses, 0u);
                return 0;
            }
            x100 -= M68K_BUS_CYCLE_SYSCLKS * 100u;
            x100 *= naccesses;
            BUSTL_M68K_CYCLES(naccesses, x100);
            BUSPROF_ADD(BUSPROF_M68K_WAIT_IO, x100, naccesses);
            BUSTRACE_NOTE(BT_M68K, x100);
        }
        /* carry is in sysclk x scale_pct units (see below) */
        busArbiter.m68k_sysclk_carry += x100 * scale_pct / 100u;
        cycles = busArbiter.m68k_sysclk_carry / 200u;
        busArbiter.m68k_sysclk_carry %= 200u;
        return cycles;
    }

    /* Charge only the WAIT STATES, not the whole access.
     *
     * An MC68000 bus cycle is four CPU clocks (states S0-S7) with no wait
     * states, and the published instruction timings the UAE core returns
     * already include the fetches an instruction performs.  The Jaguar
     * clocks the 68K at half the system clock, so those four CPU clocks
     * are already 8 system clocks of budget.  Charging the absolute
     * access time on top of the datasheet count bills that baseline
     * twice: it made a `subq.l/bne.s` pair out of cart ROM cost ~28
     * cycles instead of 18+2, i.e. 1.49x rather than the correct 1.11x.
     *
     * Consequence worth knowing: at the reset MEMCON1 ($1861) cart ROM is
     * 10 system clocks, so 68K code fetched from ROM pays 2 clocks (one
     * CPU cycle) per access -- while DRAM (2 + row-miss = 5) and the I/O
     * bus (2) are both FASTER than the CPU's own bus cycle and cost it
     * nothing at all.  The 68K is simply not a master that DRAM latency
     * can stall; only slow ROM stalls it.  The GPU half in gpu.c is
     * unaffected -- a RISC LOAD/STORE has no comparable built-in bus
     * cycle to subtract, so it still pays the full access cost. */
    if (per_access <= M68K_BUS_CYCLE_SYSCLKS)
    {
        BUSTL_M68K_CYCLES(naccesses, 0u);
        return 0;
    }
    per_access -= M68K_BUS_CYCLE_SYSCLKS;

    if (busArbiter.contention_scale > 1)
        per_access *= busArbiter.contention_scale;

    sysclks = per_access * naccesses;
    if (sysclks == 0)
        return 0;
    BUSTL_M68K_CYCLES(naccesses, sysclks * 100u);
    BUSPROF_ADD(((addr & 0xFFFFFF) >= 0x800000 && (addr & 0xFFFFFF) < 0xE40000)
                   ? BUSPROF_M68K_WAIT_ROM
                   : (addr & 0xFFFFFF) >= 0xF00000 ? BUSPROF_M68K_WAIT_IO
                                                   : BUSPROF_M68K_WAIT_DRAM,
                sysclks * 100u, naccesses);
    BUSTRACE_NOTE(BT_M68K, sysclks * 100u);

    /* Wall sysclks -> the 68K's scaled cycle domain (cycle-domain
     * contract, bus_arbiter.h): a stock 68K cycle is 2 sysclks and the
     * budget holds scale_pct/100 cycles per stock cycle, so
     * cycles = sysclks * scale_pct / 200, remainder carried.  At
     * scale_pct == 100 this reduces exactly to the old system/2
     * conversion (carry 0/100 instead of 0/1). */
    busArbiter.m68k_sysclk_carry += sysclks * scale_pct;
    cycles = busArbiter.m68k_sysclk_carry / 200u;
    busArbiter.m68k_sysclk_carry %= 200u;
    return cycles;
}

/* DSP local bus: JERRY's DSP_MEM.NET decodes $F18000-$F1FFFF as local
 * space ("Local space is at 00F18000h to 00F1FFFFh" -- control
 * registers, the 8K RAM and the wave-table ROM all sit inside it; JTRM
 * v8 p.98).  Everything else, GPU local RAM included, is a transaction
 * on the main bus through JERRY's 16-bit external interface. */
#define DSP_LOCAL_LO 0xF18000u
#define DSP_LOCAL_HI 0xF1FFFFu

/* JMEM.NET split-transfer state machine: after the first word cycle's
 * dtack the controller sits in state 2 ("pause") until dtack drops,
 * then re-requests in state 3 with A1 set.  That pause is at least one
 * system clock.  INFERRED from the netlist state machine, not
 * simulated: the JERRY<->TOM dreq/dtack handshake latency itself is
 * not modeled beyond this (no Verilator rig for JERRY exists). */
#define DSP_SPLIT_PAUSE_CLKS 1

uint32_t bus_arbiter_dsp_access(uint32_t addr, int is_long)
{
    uint32_t first, second, cost;

    addr &= 0xFFFFFF;
    if (addr >= DSP_LOCAL_LO && addr <= DSP_LOCAL_HI)
        return 0;

    first = bus_arbiter_dram_cost(addr);
    if (first == 0)
        first = IO_BUS_CLOCKS_ESTIMATE;   /* GPU local RAM: TOM I/O for JERRY */
    if (busArbiter.measured && addr < 0xE40000
        && (addr < 0x200000 || addr >= 0x800000))
    {
        BUSPROF_EVENT(BUSPROF_EV_M68K_HANDOVER, bus_arbiter_risc_billable());
        busArbiter.risc_accum_x100 += busArbiter.risc_dsp_x100 * (is_long ? 2u : 1u);
    }
    cost = first;
    if (is_long)
    {
        /* Second word of the split transfer: same DRAM row as the
         * first (adjacent word; main RAM and its mirrors below
         * $800000), so a page-mode hit; ROM and I/O
         * cycles have no page mode and repeat in full. */
        second = (addr < 0x800000) ? DRAM_PAGE_CYCLE : first;
        cost += DSP_SPLIT_PAUSE_CLKS + second;
    }
    if (busArbiter.measured && addr < 0xE40000)
        cost = (cost * busArbiter.dsp_pct + 50u) / 100u;
    /* Deliberately NOT multiplied by contention_scale (maintainer
     * decision on #892).  VJ_DRAM_SCALE is the #406 stress knob for the
     * GPU/68K liveness sweep and keeps scaling exactly what it scaled
     * before S1; the DSP always pays its real 1x bus cost.  Scaling it
     * too starved Doom's MiniLoop on the dspfinished handshake at
     * scales >= 10 -- a property of the stress knob, not of hardware. */
    BUSTL_ACCESS(BUSTL_DSP, cost * 100u);
    BUSPROF_ADD(BUSPROF_DSP_BUS, cost * 100u, 1);
    BUSTRACE_NOTE(BT_DSP, cost * 100u);
    return cost;
}

void bus_arbiter_update_memcon2(uint16_t memcon2)
{
    busArbiter.refrate = (memcon2 >> 8) & 0x0F;
}

void bus_arbiter_op_charge(uint32_t sysclks)
{
    busArbiter.op_clk_accum += sysclks;
}

uint32_t bus_arbiter_op_take(void)
{
    uint32_t clks;
    uint32_t risc = 0;   /* the GPU/DSP share of clks, for the profiler */
    clks = busArbiter.op_clk_accum;
    busArbiter.op_clk_accum = 0;
    if (busArbiter.measured)
    {
        clks = clks * busArbiter.op_scale_pct / 100u;
        /* GPU/DSP bus traffic since the last halfline: on hardware a
         * RISC loading back to back still leaves the 68K about a
         * quarter of the bus (timing cart), so at most risc_cap */
        {
            uint32_t r = busArbiter.risc_accum_x100 / 100u;
            risc = r < busArbiter.risc_cap ? r : busArbiter.risc_cap;
            clks += risc;
            busArbiter.risc_accum_x100 = 0;
        }
    }
    if (busArbiter.contention_scale > 1)
    {
        clks *= busArbiter.contention_scale;
        risc *= busArbiter.contention_scale;
    }
    BUSTL_OP(clks - risc);
    BUSPROF_ADD(BUSPROF_OP_HOLD, (clks - risc) * 100u, clks > risc ? 1 : 0);
    /* The OP takes the bus once a halfline, for its whole list walk. */
    BUSPROF_EVENT(BUSPROF_EV_M68K_HANDOVER, clks > risc ? 1 : 0);
    BUSPROF_ADD(BUSPROF_RISC_HOLD, risc * 100u, risc ? 1 : 0);
    return clks;
}

uint32_t bus_arbiter_refresh_clocks(uint32_t elapsed_sysclks)
{
    uint32_t period, nrefresh, clks;
    if (busArbiter.refrate == 0)
        return 0;
    period = 64u * (uint32_t)(busArbiter.refrate + 1);
    busArbiter.refresh_clk_carry += elapsed_sysclks;
    nrefresh = busArbiter.refresh_clk_carry / period;
    busArbiter.refresh_clk_carry -= nrefresh * period;
    clks = nrefresh * busArbiter.dram_refresh_clks;
    if (busArbiter.contention_scale > 1)
        clks *= busArbiter.contention_scale;
    BUSTL_REFRESH(elapsed_sysclks, busArbiter.refresh_clk_carry, period,
                  nrefresh, nrefresh ? clks / nrefresh : 0u);
    BUSPROF_ADD(BUSPROF_REFRESH_HOLD, clks * 100u, nrefresh);
    BUSPROF_EVENT(BUSPROF_EV_REFRESH, nrefresh);
    BUSPROF_EVENT(BUSPROF_EV_M68K_HANDOVER, nrefresh);
    if (nrefresh)
        BUSTRACE_REFRESH(nrefresh, clks);
    return clks;
}

void bus_arbiter_irq_reset(void)
{
    busArbiter.m68k_irq_prio = 0;
    busArbiter.m68k_irq_handler = M68K_HANDLER_NONE;
}

void bus_arbiter_irq_request(void)
{
    busArbiter.m68k_irq_prio = 1;
    /* A new request while the handler still runs needs its own INT2. */
    if (busArbiter.m68k_irq_handler == M68K_HANDLER_RESUMED)
        busArbiter.m68k_irq_handler = M68K_HANDLER_RUNNING;
}

void bus_arbiter_irq_enter(void)
{
    /* Raised here too: a request that arrived in the previous handler
     * before its INT2 lost its priority to that handler's RTE. */
    busArbiter.m68k_irq_prio = 1;
    busArbiter.m68k_irq_handler = M68K_HANDLER_RUNNING;
}

void bus_arbiter_irq_resume(void)
{
    if (busArbiter.m68k_irq_handler == M68K_HANDLER_NONE)
        busArbiter.m68k_irq_prio = 0;
    else
        busArbiter.m68k_irq_handler = M68K_HANDLER_RESUMED;
}

void bus_arbiter_irq_mask(int intmask)
{
    if (busArbiter.m68k_irq_handler == M68K_HANDLER_NONE
        || intmask >= M68K_JAGUAR_IRQ_LEVEL)
        return;
    if (busArbiter.m68k_irq_handler == M68K_HANDLER_RESUMED)
        busArbiter.m68k_irq_prio = 0;
    busArbiter.m68k_irq_handler = M68K_HANDLER_NONE;
}

/* Measured-mode savestate chunk ("BAM1"): the DRAM row the 68K last
 * used, the GPU/DSP bus time gathered since the last halfline, and
 * whether a CPU interrupt is outstanding (m68k_irq_prio, bit 0 of the last
 * byte) and how far its handler is (m68k_irq_handler, bits 1-2).  They all
 * change the 68K's timing from the next slice on, so a rollback that left
 * them out replayed different timing (run-ahead, netplay).  Trailing and
 * magic-guarded like the other post-v16 chunks: an older state ends in
 * the zero-filled tail, so its load sees no magic and goes idle. */
#define BUS_ARBITER_MEASURED_MAGIC 0x314D4142u   /* "BAM1" */

size_t bus_arbiter_measured_state_size(void)
{
    return 4u + 4u + 4u + 1u;
}

size_t bus_arbiter_measured_state_save(uint8_t *buf)
{
    uint32_t magic = BUS_ARBITER_MEASURED_MAGIC;
    memcpy(buf, &magic, 4);
    memcpy(buf + 4, &busArbiter.m68k_row, 4);
    memcpy(buf + 8, &busArbiter.risc_accum_x100, 4);
    buf[12] = (uint8_t)((busArbiter.m68k_irq_prio ? 1 : 0)
                        | (busArbiter.m68k_irq_handler << 1));
    return 13u;
}

size_t bus_arbiter_measured_state_load(const uint8_t *buf)
{
    uint32_t magic;
    memcpy(&magic, buf, 4);
    if (magic != BUS_ARBITER_MEASURED_MAGIC)
    {
        busArbiter.m68k_row = 0xFFFFFFFFu;
        busArbiter.risc_accum_x100 = 0;
        bus_arbiter_irq_reset();
        return 4u;
    }
    memcpy(&busArbiter.m68k_row, buf + 4, 4);
    memcpy(&busArbiter.risc_accum_x100, buf + 8, 4);
    /* A chunk written before this byte existed is followed by the
     * state's zero-filled tail: it reads as "no interrupt outstanding". */
    busArbiter.m68k_irq_prio = buf[12] & 1;
    busArbiter.m68k_irq_handler = (buf[12] >> 1) & 3;
    if (busArbiter.m68k_irq_handler > M68K_HANDLER_RESUMED)
        busArbiter.m68k_irq_handler = M68K_HANDLER_NONE;
    return 13u;
}
