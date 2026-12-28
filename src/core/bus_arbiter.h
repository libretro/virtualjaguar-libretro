/*
 * bus_arbiter.h — GPU and 68K self-cost access timing (DRAM latency).
 *
 * Extracted from the full bus-arbiter experiment (PR #169) after device
 * testing showed its cross-processor half was harmful: deducting
 * GPU/blitter bus traffic from the 68K's cycle budget slowed innocent
 * 68K-paced work (real-BIOS boot logo animation, BIOS load) and made
 * pacing bursty (penalty applied in per-timeslice chunks).  What
 * survives here is the principled half: a GPU LOAD/STORE that leaves
 * local GPU RAM pays a DRAM access cost in system clocks, derived from
 * MEMCON1, charged to the GPU's OWN cycle budget in gpu.c; the 68K's
 * bus cycles pay their own DRAM cost via bus_arbiter_m68k_access().
 * Neither half can slow any other processor: costs are only ever
 * charged to the owning master's own cycle budget.  The 68K's
 * consumed time IS visible to time-based cross-processor sync points
 * (GPUSyncToM68K in gpu.c, keyed off m68k_cycles_run()) — that
 * coupling reads elapsed 68K time, not raw instruction count, so
 * DRAM wait-states folded into remainingCycles are exactly what it
 * should see.  That is the intended semantics, not a leak.
 *
 * The file keeps its name so the remaining #169 work (OP bus stealing,
 * blitter busy-time, 68K arbitration done right) can grow back around
 * it.
 *
 * CYCLE-DOMAIN CONTRACT (issue #318).  Every charge in this model is a
 * memory-system latency, and memory-system latencies are WALL TIME:
 * they come from DRAM/ROM silicon, which does not speed up when a core
 * option overclocks a processor.  Instruction costs (gpu_opcode_cycles,
 * the UAE 68K's published timings) are CORE TIME and scale with their
 * processor's clock.  Concretely, per charge:
 *
 *   68K per-access wait states  computed in sysclks here, converted to
 *     the 68K's SCALED cycle domain by bus_arbiter_m68k_access() (the
 *     caller passes its clock-scale percent) so the wall time of a wait
 *     state is invariant under the m68k_clock_scale enhancement.
 *   GPU per-access self-cost    returned in sysclks by
 *     bus_arbiter_charge_access(); gpu.c converts to the GPU's scaled
 *     cycle domain at the point it deducts from the slice budget.
 *   OP fetch / row-change / DRAM refresh  charged to the 68K as
 *     m68k_pending_stall and drained by M68KExecuteWithStalls() BEFORE
 *     the 68K clock scale is applied — already wall time.
 *   DSP per-access self-cost    returned in sysclks by
 *     bus_arbiter_dsp_access() (issue #313, timing-campaign S1); dsp.c
 *     converts to the DSP's scaled cycle domain at the point it deducts
 *     from the slice budget, exactly as gpu.c does.  Charged under the
 *     same two options as the GPU: dram_timing (immediate self-cost) or
 *     gpu_pipeline_timing (gateway/scoreboard model in dsp.c).
 *
 * One deliberate simplification: the 68K wait-state THRESHOLD
 * (M68K_BUS_CYCLE_SYSCLKS, the stock 8-sysclk bus cycle an access must
 * exceed before it costs anything) stays defined against the STOCK bus
 * cycle even when the 68K is overclocked.  A hypothetical overclocked
 * 68000 would have a shorter bus cycle and see more wait states; the
 * clock scales are enhancement levers documented as "bug reports only
 * valid at 1x", so the model keeps the stock threshold and only makes
 * the charged excess wall-time invariant.
 *
 * MEMCON1 default on Jaguar: 0x1861
 *   Bits 3-4 (ROMSPEED): 0b00 = 10 system clocks per ROM access
 *     (JTRM: 0=10, 1=8, 2=6, 3=5; bit 7 FASTROM overrides to 2, test-only)
 *   Bits 5-6 (DRAMSPEED): 0b11 -> row-change (page miss) overhead of
 *     3 system clocks (precharge 2 + RAS-to-CAS 1, from the JTRM
 *     MEMCON1 table).  Page-mode (page hit) cycle time is always 2
 *     clocks, fixed, regardless of DRAMSPEED.  Full row-miss overhead
 *     table indexed by DRAMSPEED: { 7, 7, 5, 3 }.
 *   This model uses the row-miss cost as an average DRAM access cost
 *   (2 + row-miss) since GPU/68K access patterns are not tracked for
 *   page-hit/page-miss state -- see the DRAM cost model in
 *   bus_arbiter.c.
 */
#ifndef BUS_ARBITER_H
#define BUS_ARBITER_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bus masters.  Locality is per-master: an address that is free for
 * one master (its own local RAM) is a bus transaction for another. */
enum BusMaster {
    BM_GPU = 0,
    BM_CPU,
    BM_COUNT
};

struct BusArbiter {
    /* DRAM row-change (page miss) overhead in system clocks, derived
     * from MEMCON1 DRAMSPEED (bits 5-6).  Page-mode (page hit) cycle
     * time is a fixed 2 clocks and is not stored here (DRAM_PAGE_CYCLE
     * in bus_arbiter.c).  NOT serialized: recomputed from MEMCON1 via
     * bus_arbiter_update_memcon() on savestate load. */
    uint8_t dram_row_miss;

    /* Cartridge ROM cycle time in system clocks, derived from MEMCON1
     * ROMSPEED (bits 3-4), overridden by FASTROM (bit 7).  NOT
     * serialized: recomputed from MEMCON1 via bus_arbiter_update_memcon()
     * on savestate load. */
    uint8_t rom_clocks;

    /* Cost of ONE refresh cycle in system clocks, derived from MEMCON1
     * DRAMSPEED (the "refresh" column of the JTRM MEMCON1 table).  NOT
     * serialized: recomputed via bus_arbiter_update_memcon(). */
    uint8_t dram_refresh_clks;

    /* MEMCON2 REFRATE (bits 8-11): refresh requests occur at
     * CLK / (64 * (REFRATE+1)); 0 = refresh disabled (JTRM).  NOT
     * serialized: recomputed via bus_arbiter_update_memcon2(). */
    uint8_t refrate;

    /* Feature toggle (from core option). */
    uint8_t enabled;

    /* Calibration multiplier applied to charged cycles.  NOT a user
     * option: settable only via the VJ_DRAM_SCALE env var while the
     * correct physical cost (OP occupancy, load latency, master
     * handoff) is being pinned down against measured game pace.
     * Applies to the GPU, 68K, OP and refresh charges only -- the DSP's
     * bus_arbiter_dsp_access() always returns the 1x cost (#892). */
    uint8_t contention_scale;

    /* 68K self-cost carry: sub-cycle remainder from converting wall
     * sysclks into scaled 68K cycles.  Units are sysclk-hundredths
     * (sysclks x scale_pct), remainder modulo 200 — at stock scale
     * (100) this is exactly the old odd-sysclk carry with values
     * 0/100 instead of 0/1.  Savestate field; an old state's 0/1
     * value loads as a sub-cycle epsilon, which is harmless. */
    uint32_t m68k_sysclk_carry;

    /* Elapsed system clocks not yet folded into a refresh request
     * (remainder modulo 64*(REFRATE+1)).  Savestate field. */
    uint32_t refresh_clk_carry;

    /* OP bus occupancy accumulated during the current halfline's
     * object-list processing, in system clocks.  Fed by
     * bus_arbiter_op_charge() from the OP's phrase traffic, drained
     * once per halfline by bus_arbiter_op_take().  Savestate field. */
    uint32_t op_clk_accum;

    /* OP-fetch + refresh occupancy (system clocks) waiting to be
     * deducted from the 68K's next execution slice(s) — the 68K is
     * the lowest-priority bus master (JTRM: refresh pri 2, OP pri 6,
     * CPU pri 11).  Savestate field. */
    uint32_t m68k_pending_stall;

    /* Everything below is the measured mode's; it comes last so the
     * fields above keep their offsets (test_dsp_unit reads them by byte). */

    /* "measured" mode (DRAM Timing = measured): costs calibrated against
     * a real NTSC Jaguar with the jaguar-hw-probe cart rather than derived
     * from the JTRM tables.  On hardware every 68K bus cycle goes through
     * TOM's arbitration and DTACK synchronisation, so it costs the memory
     * time PLUS a fixed handshake overhead, not max(memory time, 8): a
     * 68K loop running from DRAM measures ~1.48x its datasheet cycles.
     * Set from the option, NOT serialized. */
    uint8_t measured;

    /* measured mode: TOM's handshake overhead per 68K bus cycle, in
     * hundredths of a system clock, added to the memory time
     * (bus_arbiter_dram_cost()); anything above the 68K's own 8-sysclk
     * bus cycle is charged as wait states.  NOT serialized. */
    uint16_t m68k_overhead_x100;

    /* measured mode: OP bus occupancy charged to the 68K, in percent of
     * the model's phrase/row-change clocks.  NOT serialized. */
    uint16_t op_scale_pct;

    /* measured mode: blitter write cost in sysclk-hundredths per unit
     * (see blit_rs_x100/blit_rd_x100 for the read ports).  NOT
     * serialized. */
    uint16_t blit_w_x100;

    /* measured mode: the 68K's wait per DRAM bus cycle by kind --
     * instruction fetch, data read, data write -- in sysclk-hundredths
     * beyond the 68K's own 8-sysclk cycle, when the cycle stays in the
     * DRAM row of its last one (see w_miss_x100 and w_rom_x100 below
     * for a row change and for ROM), and the 68K bus time each GPU
     * access to ROM or DRAM takes from the 68K (risc_x100).  m68k_kind
     * is the kind of the access being charged (BUS_K_*).  NOT
     * serialized. */
    uint16_t w_fetch_x100;
    uint16_t w_read_x100;
    uint16_t w_write_x100;
    uint16_t risc_x100;
    uint16_t risc_cap;                   /* of that, at most this many sysclks a halfline */
    /* measured mode, blitter by port (bus probe: a fill 2.2 sysclks a
     * phrase, a copy 11.4, a copy that reads its destination too 13.7):
     * sysclk-hundredths per unit for a source read and a destination
     * read, on top of blit_w_x100 for the write.  gpu_pct scales the
     * GPU's own ROM/DRAM access cost.  NOT serialized. */
    uint16_t blit_rs_x100;
    uint16_t blit_rd_x100;
    uint16_t gpu_pct;
    /* measured mode, the bus probe (NTSC console, 2026-12-03): the 68K's
     * wait per bus cycle is by where the cycle goes, not only by its
     * kind.  ROM: w_rom_x100 at ROMSPEED 0 (10 clocks), 1 sysclk less
     * for each sysclk rom_clocks is below 10 (so 2 a ROMSPEED step).  DRAM: w_fetch/w_read/
     * w_write_x100 when the cycle stays in the DRAM row of the 68K's
     * last one, plus w_miss_x100 when it changes row (m68k_row, a row
     * 4096 bytes).  risc_dsp_x100 is the 68K bus time a DSP word access
     * takes (risc_x100: a GPU access); dsp_pct scales the DSP's own
     * ROM/DRAM access cost as gpu_pct does the GPU's.  m68k_row and
     * risc_accum_x100 are state: savestate chunk "BAM1"
     * (bus_arbiter_measured_state_save), so run-ahead and netplay replay
     * the same 68K timing. */
    uint16_t w_rom_x100;
    uint16_t w_miss_x100;
    uint16_t risc_dsp_x100;
    uint16_t dsp_pct;
    uint32_t m68k_row;
    uint32_t risc_accum_x100;
    uint8_t m68k_kind;
    /* TOM has a CPU interrupt outstanding: set when it raises its request
     * to the 68K, cleared once the handler has both written INT2
     * ($F000E2, "CPU interrupt resume") and returned.  The write alone is
     * not enough: on the console the blitter waits until the RTE either
     * way (Budfolk's Almanac, hardware/registers.html, INT1 and INT2), and
     * BattleSphere's handler writes INT2 first and does its work after.
     * An INT2 write outside a handler clears it at once.  (INT2 does give
     * the GPU its priority back; the few clocks of GPU traffic the handler
     * then owes wait for the RTE as well rather than being split out.)
     * While it is set the 68K runs at "CPU under
     * interrupt" bus priority, which outranks the GPU and the blitter at
     * their normal priority (JTRM bus priority list; refresh, the OP and
     * the DSP still outrank it).  Kept up to date in every mode, used
     * only by measured mode: there a blit or RISC charge does not hold
     * the 68K off while this is set (M68KExecuteWithStalls).  State:
     * last byte of the "BAM1" chunk. */
    uint8_t m68k_irq_prio;
    /* Where the 68K is in that handler: M68K_HANDLER_*.  Same byte of the
     * chunk. */
    uint8_t m68k_irq_handler;
};

#define M68K_HANDLER_NONE     0   /* not in an interrupt handler */
#define M68K_HANDLER_RUNNING  1   /* entered, INT2 not written since the
                                   * last request */
#define M68K_HANDLER_RESUMED  2   /* INT2 written, not returned yet */

/* The level every Jaguar interrupt reaches the 68K at; the handler runs
 * until SR's mask drops below it. */
#define M68K_JAGUAR_IRQ_LEVEL 2

extern struct BusArbiter busArbiter;

enum { BUS_K_READ, BUS_K_FETCH, BUS_K_WRITE };

void bus_arbiter_init(void);

/* The CPU interrupt's bus priority, from request to return: TOM raises a
 * request, the 68K enters the handler, the handler writes INT2, the 68K
 * writes SR (RTE, MOVE to SR, STOP) with a new interrupt mask. */
void bus_arbiter_irq_request(void);
void bus_arbiter_irq_enter(void);
void bus_arbiter_irq_resume(void);
void bus_arbiter_irq_mask(int intmask);
void bus_arbiter_irq_reset(void);

/* Switch measured mode on or off: loads the calibrated constants, which
 * these environment variables override for calibration runs (measured
 * mode only; hundredths of a sysclk unless noted): VJ_W_ROM, VJ_W_MISS,
 * VJ_W_FETCH, VJ_W_READ, VJ_W_WRITE, VJ_RISC_68K, VJ_RISC_DSP,
 * VJ_RISC_CAP (sysclks a halfline), VJ_GPU_PCT and VJ_DSP_PCT (percent),
 * VJ_BLIT_W, VJ_BLIT_RS, VJ_BLIT_RD, VJ_M68K_OVERHEAD, VJ_OP_SCALE
 * (percent).  The row and RISC-traffic state is cleared only when the
 * mode actually changes, so an unrelated option update keeps it. */
void bus_arbiter_set_measured(int on);

/* Measured-mode state (m68k_row, risc_accum_x100, m68k_irq_prio
 * and m68k_irq_handler) as a
 * trailing savestate chunk behind the magic "BAM1".  Load with a missing
 * or wrong magic (an older state) resets them all to idle. */
size_t bus_arbiter_measured_state_size(void);
size_t bus_arbiter_measured_state_save(uint8_t *buf);
size_t bus_arbiter_measured_state_load(const uint8_t *buf);

/* Called when MEMCON1 is written to recompute DRAM timing. */
void bus_arbiter_update_memcon(uint16_t memcon1);

/* Called when MEMCON2 is written to recompute the refresh rate. */
void bus_arbiter_update_memcon2(uint16_t memcon2);

/* Accumulate OP bus occupancy (system clocks) for the current halfline. */
void bus_arbiter_op_charge(uint32_t sysclks);

/* Drain the OP occupancy accumulator (scaled by contention_scale). */
uint32_t bus_arbiter_op_take(void);

/* Refresh clocks stolen during `elapsed_sysclks` of wall time, per
 * MEMCON2 REFRATE, carrying the sub-period remainder.  Scaled by
 * contention_scale. */
uint32_t bus_arbiter_refresh_clocks(uint32_t elapsed_sysclks);

/* Cost (in system clocks, scaled) the master pays for one access to
 * `addr`.  0 for local RAM. */
uint32_t bus_arbiter_charge_access(int master, uint32_t addr);

/* 68K self-cost: whole 68K cycles to charge for `naccesses` 16-bit
 * bus cycles at `addr` (a longword access passes 2).  Converts wall
 * system clocks into the 68K's cycle domain at `scale_pct` (the
 * m68k_clock_scale percent, 100 = stock): cycles = sysclks x
 * scale_pct / 200, sub-cycle remainder carried in
 * busArbiter.m68k_sysclk_carry.  At 100 this is exactly the old
 * system/2 conversion.  Wall time of a wait state is thus invariant
 * under the clock scale — see the cycle-domain contract above.  Does
 * not check busArbiter.enabled — call sites gate, same as the GPU
 * half. */
uint32_t bus_arbiter_m68k_access(uint32_t addr, uint32_t naccesses,
                                 uint32_t scale_pct);

/* DSP self-cost (system clocks, NOT scaled by contention_scale) for one
 * external LOAD/STORE at `addr`; 0 for the DSP's own local bus.  JERRY
 * has a 16-bit interface to external memory (JTRM v8 p.97; XD pin
 * note p.124), so a long transfer (`is_long` != 0) is split by JERRY's
 * bus interface into two word cycles (jag_sim netlists/jerry/JMEM.NET,
 * "if the DSP is 16 bits long transfers are split").  Does not check
 * busArbiter.enabled -- call sites gate, same as the GPU half. */
uint32_t bus_arbiter_dsp_access(uint32_t addr, int is_long);

#ifdef __cplusplus
}
#endif

#endif /* BUS_ARBITER_H */
