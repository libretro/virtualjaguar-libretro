//
// GPU Core
//
// Originally by David Raingeard (Cal2)
// GCC/SDL port by Niels Wagenaar (Linux/WIN32) and Caz (BeOS)
// Cleanups, endian wrongness, and bad ASM amelioration by James Hammons
// (C) 2010 Underground Software
//
// JLH = James Hammons <jlhamm@acm.org>
//
// Who  When        What
// ---  ----------  -------------------------------------------------------------
// JLH  01/16/2010  Created this log ;-)
// JLH  11/26/2011  Added fixes for LOAD/STORE alignment issues

//
// Note: Endian wrongness probably stems from the MAME origins of this emu and
//       the braindead way in which MAME handles memory. :-)
//
// Problem with not booting the BIOS was the incorrect way that the
// SUBC instruction set the carry when the carry was set going in...
// Same problem with ADDC...
//

#include <compat/msvc.h>  /* vsnprintf shim for MSVC < 2015 (hazard log) */
#include "gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>								// For memset
#include "bus_arbiter.h"
#include "bus_trace.h"
#include "log.h"
#include "dsp.h"
#include "jaguar.h"
#include "m68000/m68kinterface.h"
#include "tom.h"
#include "risc_div.h"
#include "event.h"
#include "settings.h"
#include "blit_memo.h"
#include "../core/vjtrace.h"
#include "../core/instr_trace.h"
#include "../core/crash_detect.h"
#include "../core/hotspot.h"
#include "perf_iface.h"
#include "gdbstub.h"


// Seems alignment in loads & stores was off...
#define GPU_CORRECT_ALIGNMENT
/* store (r15+rn) was the only long form left unaligned in GPU local RAM.
 * Hardware drops A1:A0 for every local-RAM access (MiSTer gpu_mem.v:
 * ram_addr[11:2] = dataddr[11:2], independent of opcode); Ruiner Pinball
 * patches movei immediates through it at word-aligned addresses (#866). */
#define GPU_CORRECT_ALIGNMENT_STORE

/* Bus contention: accumulates stall cycles for GPU external memory
 * accesses within a single instruction.  Reset before each opcode
 * in GPUExec(), then added to cycle cost after the opcode completes.
 * Units: system clocks (same as bus_arbiter charges). */
static uint32_t gpu_bus_stall;

/* Sub-cycle remainder from converting wall-sysclk bus stalls into the
 * GPU's scaled cycle domain (cycle-domain contract, bus_arbiter.h).
 * Units: sysclk-hundredths, remainder modulo 100.  Always 0 at stock
 * scale.  Not serialized — same precedent as m68kScaleAccum (a bounded
 * sub-cycle epsilon); reset alongside the scale in GPUClockScaleReset(). */
static uint32_t gpu_stall_scale_accum;

/* Charge an external memory access and accumulate the stall.
 * addr is the target address — GPU local RAM (0xF03000-0xF03FFF)
 * costs nothing; external addresses cost DRAM access time. */
#define GPU_EXT_ACCESS(addr) \
   do { \
      if (busArbiter.enabled) \
         gpu_bus_stall += bus_arbiter_charge_access(BM_GPU, (addr)); \
   } while (0)

void GPUChargeBusStall(uint32_t sysclks)
{
   gpu_bus_stall += sysclks;
}

/* ------------------------------------------------------------------ *
 * GPU pipeline / external-gateway timing model (issue #401 / #313,
 * core option virtualjaguar_gpu_pipeline_timing, default off).
 *
 * The emulated GPU historically executed most instructions in one
 * cycle with memory free, finishing real render kernels 2-4x faster
 * than silicon.  Titles that pace an UNGATED loop on render
 * completion (Jaguar Doom's menu and demo MiniLoop, Hover Strike)
 * therefore run measurably fast (#401).  The machine timing itself
 * (VBL rate, field length) is correct -- the missing time is
 * instruction-level.  This model implements the three mechanisms the
 * JTRM (rev 8, "Register Score-Boarding" / "Memory Interface" /
 * "Load and Store Operations") actually describes:
 *
 * 1. SINGLE EXTERNAL GATEWAY.  "The gateway between the GPU local bus
 *    and the external co-processor bus contains a control block for
 *    generating external memory transfers. ... If there is another
 *    load or store instruction in the program before the gateway has
 *    completed its transfer, then it will be held up until the
 *    gateway is idle."  One outstanding external transfer; the
 *    transfer itself runs in the BACKGROUND (the issuing load costs
 *    its normal tick), and the NEXT load/store stalls for whatever
 *    remains.  Back-to-back external ops therefore serialize at bus
 *    speed -- the dominant cost of a texel loop.
 *
 * 2. LOAD SCORE-BOARD.  "For load operations, the data is not loaded
 *    into the target register until the external transfer has taken
 *    place.  The score-board mechanism prevents use of this data
 *    before it has been loaded, but other computation may take
 *    place."  Reading a register with a pending load stalls to the
 *    transfer's completion.
 *
 * 3. ALU RAW INTERLOCK.  Reading a register "still in the process of
 *    being computed by the ALU" inserts a wait state; the JTRM's own
 *    advice is to interleave two calculation streams so consecutive
 *    instructions don't share registers.  Modeled as one wait state
 *    when an instruction reads the register written by the
 *    immediately-preceding instruction.
 *
 * Time base: gpu_pipe_clock counts executed GPU cycles (== sysclks at
 * stock clock scale).  Stall cycles feed the existing gpu_bus_stall
 * per-instruction accumulator, so slice accounting and the
 * risc_clock_scale conversion path are unchanged.  All state here is
 * transient micro-state (bounded by one external transfer, tens of
 * cycles): never serialized, zeroed on GPUReset and IRQ dispatch
 * (bank switch), so a savestate load diverges by at most one
 * in-flight transfer's worth of stall.
 *
 * Rule constants below are from the Flare design sources shipped in
 * jag_sim/netlists (the ORIGINAL commented netlists: SBOARD.NET,
 * INS_EXEC.NET, EXECON.NET, ARB.NET, MEM.NET) -- see
 * GPU-TIMING-SPEC.md from the #401 calibration session.  Pinned
 * there: ALU 1/tick; +1 result-use interlock (one-deep window); +1
 * flags interlock (CMP;JRcc and ADDC/SUBC after a flag-setter);
 * local LOAD 3-tick non-blocking latency, engine takes a new op
 * every 2 ticks; external loads are split-transaction with TWO
 * pending slots, best-case ~7-9 sysclks end-to-end; a store drains
 * pending loads first; DIV runs 16 background ticks (2 bits/tick);
 * MOVEI 3 ticks; indexed load +2 / indexed store +1; taken JUMP +2 /
 * JR +3 dead ticks (delay slot then executes).  Bus grant latency
 * under load (blitter/OP running) is the remaining sim-pinned item. */
/* External LOAD end-to-end latency, pinned by Verilator against the
 * jag_sim netlist GPU: L = 7 + D sysclks, where D is the memory
 * controller's occupancy (9 with a DRAM page hit, 12 at the page-miss
 * average this model's bus_arbiter uses).  The three constants below
 * decompose the fixed 7: issue 2 + grant 2 + return 3. */
#define GPU_PIPE_GRANT_CLKS   2u   /* request->grant, idle bus (ARB.NET) */
#define GPU_PIPE_EXT_ISSUE    2u   /* gateway address/issue phase */
#define GPU_PIPE_EXT_RETURN   3u   /* load data return + scoreboard write */
#define GPU_PIPE_IO_CLKS      4u   /* externals bus_arbiter prices at 0 (I/O) */
#define GPU_PIPE_LOCAL_LOAD   3u   /* local-RAM load latency (SBOARD.NET) */
#define GPU_PIPE_LOCAL_REPEAT 2u   /* local load engine: one op per 2 ticks */
#define GPU_PIPE_DIV_TICKS    16u  /* 32-bit quotient at 2 bits/tick */

/* CYCLE DOMAIN (bus_arbiter.h contract).  Two accumulators, because
 * the model produces costs in BOTH domains and they must not be
 * converted alike under the risc_clock_scale enhancement:
 *
 *   gpu_bus_stall       WALL time (sysclks).  External memory latency:
 *                       gateway waits, DRAM/ROM access.  Silicon does
 *                       not speed up when the RISC is overclocked, so
 *                       GPUExec rescales these into the scaled cycle
 *                       domain.
 *   gpu_pipe_core_stall CORE time (GPU cycles).  Everything internal
 *                       to the RISC: scoreboard/RAW/flags interlocks,
 *                       MOVEI and indexed-address extra ticks, jump
 *                       refill, the delay-slot instruction's own
 *                       cycles, local-RAM load latency (local RAM is
 *                       clocked at the GPU clock -- JTRM: "It can be
 *                       cycled at the graphics processor clock rate").
 *                       These scale WITH the processor, i.e. they are
 *                       already in the right domain and must be
 *                       deducted from the slice budget unscaled.
 *
 * Charging a pipeline interlock through gpu_bus_stall would make one
 * interlock cycle cost two at 2x clock, which is backwards. */
static uint32_t gpu_pipe_core_stall;

static uint64_t gpu_pipe_clock;        /* cycles executed since reset */
static uint64_t gpu_ext_done[2];       /* split-transaction load/store slots */
static uint64_t gpu_gate_issue_free;   /* gateway free: its bus transaction over */
static uint64_t gpu_local_busy_until;  /* local load engine */
static uint64_t gpu_reg_ready[32];     /* pending load/div result per reg */
/* Domain of each pending result: nonzero = the wait is external
 * (wall time), zero = internal (core time). */
static uint8_t  gpu_reg_ready_ext[32];
/* Hazard checks only (#1309, never read by the model): which bank a
 * pending result belongs to.  The model tracks register numbers, and a
 * G_FLAGS bank switch does not reset it, so at each switch the checks see
 * the results still pending are tagged with the bank they were issued in
 * (gpu_hz_bank_switch, with the checks off too); an untagged pending
 * result is the live bank's. */
static uint64_t gpu_reg_ready_tag[32];      /* the gpu_reg_ready it tags */
static uint8_t  gpu_reg_ready_tag_bank[32]; /* ...issued in bank 0 / 1 */
static uint8_t  gpu_pipe_prev_dest = 0xFF; /* prev instr's ALU dest, 0xFF none */
static uint8_t  gpu_pipe_prev_flags = 0;   /* prev instr set the flags */

/* Diagnostics (test ABI): stall cycles charged and external transfers
 * issued by the pipeline model.  MONOTONIC since the last GPUReset --
 * deliberately NOT cleared by GPUPipeTimingReset(), which also runs on
 * every interrupt bank switch and would blank these many times a frame,
 * leaving probes to difference against a moving zero.  Same convention
 * as the shadowHiresResolve* counters.  Not serialized. */
uint64_t gpu_pipe_stall_total = 0;
uint64_t gpu_pipe_ext_total   = 0;

/* Stall breakdown by cause (test ABI).  Same convention as
 * gpu_pipe_stall_total: monotonic since the last GPUReset, not cleared
 * by GPUPipeTimingReset().
 *
 *   score = the scoreboard waited for a pending load/div result
 *           (gpu_reg_ready, R5/R15)
 *   raw   = ALU result-use interlock (R2: this instruction reads the
 *           register the previous one wrote)
 *   port  = write-back port conflict (R4: the register bank is
 *           dual-ported, so a two-source instruction cannot conceal
 *           the previous write-back)
 *   flags = flags interlock (R3: a flag-dependent instruction right
 *           after a flag-setter)
 *   issue = instructions issued (the denominator for IPC)
 *   ticks = ticks the RISC consumed: issue + core stalls + bus stalls
 *
 * The split matters for schedule work: a schedule that is
 * "hazard-free by construction" should show ZERO raw/score stalls, and
 * any port/flags stall it shows is structural (the port conflict fires
 * on essentially every back-to-back ALU pair in compiled code, so it
 * appears in straight-line code too). */
uint64_t gpu_pipe_stall_score = 0;
uint64_t gpu_pipe_stall_raw   = 0;
uint64_t gpu_pipe_stall_port  = 0;
uint64_t gpu_pipe_stall_flags = 0;
uint64_t gpu_pipe_stall_extra = 0;   /* MOVEI/indexed issue extras (R16/R6/R7) */
/* The part of `score` that waited on an EXTERNAL load's data, which is
 * charged as wall time (gpu_bus_stall).  Lets the instruction trace
 * (instr_trace.c) tell it apart from the external bus/memory stall. */
uint64_t gpu_pipe_stall_score_ext = 0;
uint64_t gpu_pipe_issue_total = 0;
uint64_t gpu_pipe_ticks_total = 0;
/* Of the stalls above, the wall-time ones (system clocks): waits on the
 * gateway and on pending external loads (risc_pipe_counters.h).  Same
 * epoch as gpu_pipe_stall_total.  Read through GPUGetPipeCounters(). */
static uint64_t gpu_pipe_stall_wall = 0;
static uint64_t gpu_pipe_stall_score_wall = 0;

/* Per-opcode stall histogram (test ABI): which instruction actually
 * stalled.  A schedule author needs "which of my instructions is
 * paying the wait", not just "something paid 40 ticks" -- the
 * aggregate counters say how much, this says where.  Indexed by the
 * opcode (0-63). */
uint64_t gpu_pipe_raw_by_op[64];
uint64_t gpu_pipe_score_by_op[64];

/* Defined further down with the rest of the decode state; needed here
 * because the pipeline helpers read the current opcode's operand
 * fields. */
static uint32_t gpu_opcode_first_parameter;
static uint32_t gpu_opcode_second_parameter;

/* Late write-back of an external load (issue #811).  JTRM Rev 8 p.35:
 * "No score-board protection applies to writes. Therefore, if two
 * instructions both write to the same register and the first one
 * completes after the second, the data will be written out of
 * sequence"; and p.37 on loads through the external gateway, "the data
 * is not loaded into the target register, however, until the external
 * transfer has taken place".  p.136 lists the consequence as TOM/JERRY
 * bug 13, "Scoreboard failure on successive writes", with this very
 * example:
 *
 *     load  (r3),r2
 *     moveq 3,r2        ; load data is written into r2 AFTER the moveq
 *
 * This core writes load data immediately, so the second write used to
 * win.  Xenowings swaps its object-list double buffer with
 * `load (r0),r2 / moveq #0,r2 / ... / store r2,(r4=OLP)`: on silicon the
 * load lands last and OLP gets the list address; here OLP got 0, the OP
 * walked the STOP object at $000000 every field and gameplay was black.
 *
 * Modeled for the one case that is unambiguous: the instruction
 * IMMEDIATELY after an external load writes the load's target register
 * without reading it (a read would stall on the score-board, restoring
 * program order) and is not itself a load/store (the gateway serializes
 * those).  A one-tick write certainly completes before an external load
 * (>= 7 sysclks end-to-end even on an idle bus, see GPU_PIPE_* above).
 * Later instructions are left alone: how far the window reaches depends
 * on bus latency, which this core does not track by default.
 *
 * gpu_ldx_slot is set by the load body and consumed by the exec loop in
 * the same iteration; the armed fix-up lives in GPUExec() locals and the
 * loop always executes the following instruction before returning, so
 * nothing here outlives a slice or needs serializing. */
static uint32_t *gpu_ldx_slot = NULL;
static void GPULoadNoteExternal(uint32_t addr);
/* Diagnostics (test ABI): late write-backs applied since GPUReset.
 * Monotonic, not serialized -- same convention as gpu_pipe_stall_total. */
uint64_t gpu_load_wb_fixups = 0;

/* Per-opcode operand classification, indexed by opcode (gpu_dispatch
 * order).  Bit 0: field 1 (IMM_1) names a register this op READS.
 * Bit 1: field 2 (IMM_2) names a register this op READS.  Bit 2: this
 * op WRITES the field-2 register.  Ops whose field 1 is an immediate
 * (addq, btst, moveq...) do not set bit 0.  moveta/movefa touch the
 * alternate bank, which this model does not track. */
static const uint8_t gpu_pipe_flags[64] = {
   7, 7, 6, 6, 7, 7, 6, 6,   /* add addc addq addqt sub subc subq subqt */
   6, 7, 7, 7, 6, 2, 6, 6,   /* neg and or xor not btst bset bclr */
   7, 7, 3, 4, 3, 7, 6, 7,   /* mult imult imultn resmac imacn div abs sh */
   6, 6, 7, 6, 7, 6, 3, 2,   /* shlq shrq sha sharq ror rorq cmp cmpq */
   6, 6, 5, 4, 1, 4, 4, 5,   /* sat8 sat16 move moveq moveta movefa movei loadb */
   5, 5, 5, 4, 4, 3, 3, 3,   /* loadw load loadp load_r14_ix load_r15_ix storeb storew store */
   3, 2, 2, 4, 1, 0, 6, 5,   /* storep store_r14_ix store_r15_ix move_pc jump jr mmult mtoi */
   5, 0, 5, 5, 3, 3, 6, 6    /* normi nop load_r14_ri load_r15_ri store_r14_ri store_r15_ri sat24 pack */
};

void GPUPipeTimingReset(void)
{
   unsigned i;
   gpu_pipe_clock       = 0;
   gpu_pipe_core_stall  = 0;
   gpu_ext_done[0]      = 0;
   gpu_ext_done[1]      = 0;
   gpu_gate_issue_free  = 0;
   gpu_local_busy_until = 0;
   gpu_pipe_prev_dest   = 0xFF;
   gpu_pipe_prev_flags  = 0;
   for (i = 0; i < 32; i++)
   {
      gpu_reg_ready[i]     = 0;
      gpu_reg_ready_ext[i] = 0;
      gpu_reg_ready_tag[i] = 0;
      gpu_reg_ready_tag_bank[i] = 0;
   }
}

/* Flag-setting opcodes (JTRM ISA): the transparent variants (addqt,
 * subqt) and the pure moves/loads/stores/jumps do not touch flags. */
static const uint8_t gpu_pipe_sets_flags[64] = {
   1,1,1,0,1,1,1,0, 1,1,1,1,1,1,1,1,       /* add..bclr (addqt/subqt no) */
   1,1,0,0,0,1,1,1, 1,1,1,1,1,1,1,1,       /* mult..cmpq (imultn/imacn/resmac no) */
   1,1,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,       /* sat8,sat16; moves/loads no */
   0,0,0,0,0,0,0,0, 0,0,0,0,0,0,1,0       /* ...sat24 yes, pack no */
};

/* Score-board check before dispatch.  Wait sources overlap on
 * hardware, so the charge is the MAX of: pending load/div result on a
 * register this opcode reads (R5/R15), the one-deep ALU result-use
 * interlock (R2), and the flags interlock (R3: conditional JR/JUMP or
 * ADDC/SUBC immediately after a flag-setter).  Fixed per-opcode extras
 * (MOVEI +2, indexed load +2, indexed store +1) are added on top --
 * they are issue cost, not a wait. */
static void GPUPipeCheckUse(uint32_t index)
{
   uint8_t f = gpu_pipe_flags[index];
   uint64_t ready = gpu_pipe_clock;
   uint32_t wait, extra;
   int wait_is_ext = 0;
   /* Which interlock fired, for the per-cause stall counters. */
   int stall_kind = 0;   /* 0 none, 1 scoreboard, 2 RAW, 3 port, 4 flags */
   if (f & 1)
   {
      uint64_t r = gpu_reg_ready[gpu_opcode_first_parameter];
      if (r > ready)
      {
         ready = r;
         wait_is_ext = gpu_reg_ready_ext[gpu_opcode_first_parameter];
      }
   }
   if (f & 2)
   {
      uint64_t r = gpu_reg_ready[gpu_opcode_second_parameter];
      if (r > ready)
      {
         ready = r;
         wait_is_ext = gpu_reg_ready_ext[gpu_opcode_second_parameter];
      }
   }
   wait = (uint32_t)(ready - gpu_pipe_clock);
   if (wait)
      stall_kind = 1;                      /* scoreboard: pending result */
   if (wait < 1 && gpu_pipe_prev_dest != 0xFF)
   {
      if (((f & 1) && gpu_opcode_first_parameter == gpu_pipe_prev_dest)
       || ((f & 2) && gpu_opcode_second_parameter == gpu_pipe_prev_dest))
      {
         wait = 1;                          /* ALU RAW interlock */
         stall_kind = 2;
      }
      else if ((f & 1) && (f & 2))
      {
         /* Write-back port conflict (JTRM "Register Write-Back"): the
          * register bank is dual-port, so the previous instruction's
          * write-back can only be concealed if this instruction reads
          * its target or reads fewer than two registers.  Two reads,
          * neither the write-back target => one wait state.  Verilator
          * (jag_sim netlist GPU): every register-writing op in a
          * disjoint-register stream retires at 2.00 ticks, NOP streams
          * at 1.00 -- so this fires on essentially every back-to-back
          * ALU pair in compiled code and roughly halves real IPC. */
         wait = 1;                          /* write-back port conflict */
         stall_kind = 3;
      }
   }
   if (wait < 1 && gpu_pipe_prev_flags)
   {
      /* addc(1)/subc(5) always read carry; jump(52)/jr(53) read the
       * flags only for a real condition (cc field != 0 == "T"). */
      if (index == 1 || index == 5
         || ((index == 52 || index == 53) && gpu_opcode_second_parameter != 0))
      {
         wait = 1;                          /* flags interlock */
         stall_kind = 4;
      }
   }
   extra = 0;
   if (index == 38)                          extra = 2;  /* movei: 3 ticks */
   else if (index == 43 || index == 44
         || index == 58 || index == 59)      extra = 2;  /* indexed load */
   else if (index == 49 || index == 50
         || index == 60 || index == 61)      extra = 1;  /* indexed store */
   /* A wait on a pending EXTERNAL load is wall time (the transfer is
    * running in DRAM); every other cost here is internal RISC time. */
   if (wait)
   {
      if (wait_is_ext)
      {
         gpu_bus_stall += wait;
         gpu_pipe_stall_score_ext += wait;
         gpu_pipe_stall_wall += wait;
         gpu_pipe_stall_score_wall += wait;  /* only a scoreboard wait
                                              * can be external */
      }
      else
         gpu_pipe_core_stall += wait;
      gpu_pipe_stall_total += wait;
      switch (stall_kind)
      {
         case 1: gpu_pipe_stall_score += wait;
                  if (index < 64) gpu_pipe_score_by_op[index] += wait;
                  break;
         case 2: gpu_pipe_stall_raw   += wait;
                  if (index < 64) gpu_pipe_raw_by_op[index] += wait;
                  break;
         case 3: gpu_pipe_stall_port  += wait; break;
         case 4: gpu_pipe_stall_flags += wait; break;
         default: break;
      }
   }
   if (extra)
   {
      gpu_pipe_core_stall += extra;
      gpu_pipe_stall_total += extra;
      gpu_pipe_stall_extra += extra;
   }
}

/* A load/store opcode touched `addr`.  Local space (GPU regs, blitter
 * regs, local RAM: $F02000-$F03FFF) never uses the gateway: a local
 * load arms the 3-tick use-block and the local engine accepts one op
 * per 2 ticks.  Anything else is a split-transaction external
 * transfer: TWO pending slots, a store first drains pending loads
 * (EXECON.NET), the gateway takes back-to-back memops one bus
 * transaction at a time, and only USE of the result (or the gateway
 * being busy) blocks. */
static void GPUPipeMemAccess(uint32_t addr, int isLoad)
{
   uint64_t t, t0, done;
   uint32_t cost;
   int slot;
   addr &= 0xFFFFFF;
   t0 = gpu_pipe_clock + gpu_bus_stall + gpu_pipe_core_stall;
   t  = t0;
   if (addr >= 0xF02000 && addr <= 0xF03FFF)
   {
      if (gpu_local_busy_until > t)
         t = gpu_local_busy_until;
      gpu_local_busy_until = t + GPU_PIPE_LOCAL_REPEAT;
      if (isLoad)
      {
         gpu_reg_ready[gpu_opcode_second_parameter] = t + GPU_PIPE_LOCAL_LOAD;
         gpu_reg_ready_ext[gpu_opcode_second_parameter] = 0;
      }
      /* Local RAM is clocked at the GPU clock: core time. */
      if (t > t0)
      {
         gpu_pipe_core_stall += (uint32_t)(t - t0);
         gpu_pipe_stall_total += t - t0;
      }
      return;
   }
   gpu_pipe_ext_total++;
   if (!isLoad)
   {
      /* Store: wait out every pending load first. */
      if (gpu_ext_done[0] > t) t = gpu_ext_done[0];
      if (gpu_ext_done[1] > t) t = gpu_ext_done[1];
   }
   else if (gpu_ext_done[0] > t && gpu_ext_done[1] > t)
   {
      /* Both slots pending: third load waits for the earlier one. */
      t = (gpu_ext_done[0] < gpu_ext_done[1]) ? gpu_ext_done[0]
                                              : gpu_ext_done[1];
   }
   if (gpu_gate_issue_free > t)
      t = gpu_gate_issue_free;
   if (t > t0)
   {
      gpu_bus_stall += (uint32_t)(t - t0);
      gpu_pipe_stall_total += t - t0;
      gpu_pipe_stall_wall += t - t0;
   }
   cost = bus_arbiter_charge_access(BM_GPU, addr);
   if (cost == 0)
      cost = GPU_PIPE_IO_CLKS;
   done = t + GPU_PIPE_EXT_ISSUE + GPU_PIPE_GRANT_CLKS + cost
        + (isLoad ? GPU_PIPE_EXT_RETURN : 0);
   /* The gateway is active for the whole bus transaction and takes the
    * next load/store only then (R9/R10); a load's data return overlaps
    * it.  Netlist, D=2: back-to-back external loads at 6.00 clocks. */
   gpu_gate_issue_free = t + GPU_PIPE_EXT_ISSUE + GPU_PIPE_GRANT_CLKS + cost;
   /* Offsets from where the instruction began (the trace's `ready`),
    * not from t0: t0 already carries the scoreboard waits charged
    * before this access (GPUPipeCheckUse), and they belong in it. */
   BUSTRACE_NOTE_PIPE(BT_GPU, t - gpu_pipe_clock, done - gpu_pipe_clock);
   slot = (gpu_ext_done[0] <= gpu_ext_done[1]) ? 0 : 1;
   gpu_ext_done[slot] = done;
   if (isLoad)
   {
      gpu_reg_ready[gpu_opcode_second_parameter] = done;
      gpu_reg_ready_ext[gpu_opcode_second_parameter] = 1;
   }
}

/* Hook for the load/store opcode bodies.  Pipeline model on: gateway +
 * scoreboard semantics above (the access itself is then NOT charged as
 * an immediate stall -- it runs in the background).  Off: the legacy
 * dram_timing immediate self-cost, exactly as before. */
#define GPU_PIPE_LOAD(addr) \
   do { \
      VJT_BUS_GPU(addr); \
      GPULoadNoteExternal(addr); \
      if (vjs.gpuPipelineTiming) GPUPipeMemAccess((addr), 1); \
      else GPU_EXT_ACCESS(addr); \
   } while (0)
#define GPU_PIPE_STORE(addr) \
   do { \
      VJT_BUS_GPU(addr); \
      if (vjs.gpuPipelineTiming) GPUPipeMemAccess((addr), 0); \
      else GPU_EXT_ACCESS(addr); \
   } while (0)

#define GPU_TRACE_DEBUG 0
#if GPU_TRACE_DEBUG
#define GPU_TRACE(...) LOG_DBG("[GPU-TRACE] " __VA_ARGS__)
#else
#define GPU_TRACE(...) do {} while(0)
#endif

// For GPU dissasembly...

// Various bits

#define CINT0FLAG			0x0200
#define CINT1FLAG			0x0400
#define CINT2FLAG			0x0800
#define CINT3FLAG			0x1000
#define CINT4FLAG			0x2000
#define CINT04FLAGS			(CINT0FLAG | CINT1FLAG | CINT2FLAG | CINT3FLAG | CINT4FLAG)

// GPU_FLAGS bits

#define ZERO_FLAG		0x0001
#define CARRY_FLAG		0x0002
#define NEGA_FLAG		0x0004
#define IMASK			0x0008
#define INT_ENA0		0x0010
#define INT_ENA1		0x0020
#define INT_ENA2		0x0040
#define INT_ENA3		0x0080
#define INT_ENA4		0x0100
#define INT_CLR0		0x0200
#define INT_CLR1		0x0400
#define INT_CLR2		0x0800
#define INT_CLR3		0x1000
#define INT_CLR4		0x2000
#define REGPAGE			0x4000
#define DMAEN			0x8000

// Private function prototypes

void GPUUpdateRegisterBanks(void);

/* Hot opcode handlers are inlined into executeOpcode() by force.  They are
 * declared INLINE, but at -O3 the compiler declined for 32 of them (the
 * dispatcher is large), and a sampling profile of a GPU-bound frame showed
 * every load/store, movei, add/sub and shift as its own call: a call, a
 * return and a reload of the operand globals per emulated instruction.
 * Only the small, non-recursive handlers are forced: jump/jr run their
 * delay slot through executeOpcode() itself, and div/mmult/normi/pack are
 * large and rare.  Perf pass 2026-11, measured with test/tools/ir_ab.sh. */
#if defined(__GNUC__)
#define GPU_OP_HOT __attribute__((always_inline)) INLINE static
#elif defined(_MSC_VER)
#define GPU_OP_HOT __forceinline static
#else
#define GPU_OP_HOT INLINE static
#endif

/* The 64 RISC opcodes in encoding order (index = opcode >> 10): one list, used
 * for both dispatch tables below so they cannot drift apart. */
#define GPU_OPCODE_LIST(X) \
   X(add) \
   X(addc) \
   X(addq) \
   X(addqt) \
   X(sub) \
   X(subc) \
   X(subq) \
   X(subqt) \
   X(neg) \
   X(and) \
   X(or) \
   X(xor) \
   X(not) \
   X(btst) \
   X(bset) \
   X(bclr) \
   X(mult) \
   X(imult) \
   X(imultn) \
   X(resmac) \
   X(imacn) \
   X(div) \
   X(abs) \
   X(sh) \
   X(shlq) \
   X(shrq) \
   X(sha) \
   X(sharq) \
   X(ror) \
   X(rorq) \
   X(cmp) \
   X(cmpq) \
   X(sat8) \
   X(sat16) \
   X(move) \
   X(moveq) \
   X(moveta) \
   X(movefa) \
   X(movei) \
   X(loadb) \
   X(loadw) \
   X(load) \
   X(loadp) \
   X(load_r14_indexed) \
   X(load_r15_indexed) \
   X(storeb) \
   X(storew) \
   X(store) \
   X(storep) \
   X(store_r14_indexed) \
   X(store_r15_indexed) \
   X(move_pc) \
   X(jump) \
   X(jr) \
   X(mmult) \
   X(mtoi) \
   X(normi) \
   X(nop) \
   X(load_r14_ri) \
   X(load_r15_ri) \
   X(store_r14_ri) \
   X(store_r15_ri) \
   X(sat24) \
   X(pack)

GPU_OP_HOT void gpu_opcode_add(void);
GPU_OP_HOT void gpu_opcode_addc(void);
GPU_OP_HOT void gpu_opcode_addq(void);
INLINE static void gpu_opcode_addqt(void);
GPU_OP_HOT void gpu_opcode_sub(void);
GPU_OP_HOT void gpu_opcode_subc(void);
GPU_OP_HOT void gpu_opcode_subq(void);
INLINE static void gpu_opcode_subqt(void);
INLINE static void gpu_opcode_neg(void);
INLINE static void gpu_opcode_and(void);
INLINE static void gpu_opcode_or(void);
INLINE static void gpu_opcode_xor(void);
INLINE static void gpu_opcode_not(void);
INLINE static void gpu_opcode_btst(void);
INLINE static void gpu_opcode_bset(void);
INLINE static void gpu_opcode_bclr(void);
INLINE static void gpu_opcode_mult(void);
GPU_OP_HOT void gpu_opcode_imult(void);
GPU_OP_HOT void gpu_opcode_imultn(void);
INLINE static void gpu_opcode_resmac(void);
INLINE static void gpu_opcode_imacn(void);
INLINE static void gpu_opcode_div(void);
GPU_OP_HOT void gpu_opcode_abs(void);
GPU_OP_HOT void gpu_opcode_sh(void);
INLINE static void gpu_opcode_shlq(void);
GPU_OP_HOT void gpu_opcode_shrq(void);
GPU_OP_HOT void gpu_opcode_sha(void);
GPU_OP_HOT void gpu_opcode_sharq(void);
INLINE static void gpu_opcode_ror(void);
GPU_OP_HOT void gpu_opcode_rorq(void);
INLINE static void gpu_opcode_cmp(void);
GPU_OP_HOT void gpu_opcode_cmpq(void);
INLINE static void gpu_opcode_sat8(void);
INLINE static void gpu_opcode_sat16(void);
INLINE static void gpu_opcode_move(void);
INLINE static void gpu_opcode_moveq(void);
INLINE static void gpu_opcode_moveta(void);
INLINE static void gpu_opcode_movefa(void);
GPU_OP_HOT void gpu_opcode_movei(void);
GPU_OP_HOT void gpu_opcode_loadb(void);
GPU_OP_HOT void gpu_opcode_loadw(void);
GPU_OP_HOT void gpu_opcode_load(void);
GPU_OP_HOT void gpu_opcode_loadp(void);
GPU_OP_HOT void gpu_opcode_load_r14_indexed(void);
GPU_OP_HOT void gpu_opcode_load_r15_indexed(void);
GPU_OP_HOT void gpu_opcode_storeb(void);
GPU_OP_HOT void gpu_opcode_storew(void);
GPU_OP_HOT void gpu_opcode_store(void);
GPU_OP_HOT void gpu_opcode_storep(void);
GPU_OP_HOT void gpu_opcode_store_r14_indexed(void);
GPU_OP_HOT void gpu_opcode_store_r15_indexed(void);
INLINE static void gpu_opcode_move_pc(void);
INLINE static void gpu_opcode_jump(void);
INLINE static void gpu_opcode_jr(void);
INLINE static void gpu_opcode_mmult(void);
INLINE static void gpu_opcode_mtoi(void);
INLINE static void gpu_opcode_normi(void);
INLINE static void gpu_opcode_nop(void);
GPU_OP_HOT void gpu_opcode_load_r14_ri(void);
GPU_OP_HOT void gpu_opcode_load_r15_ri(void);
GPU_OP_HOT void gpu_opcode_store_r14_ri(void);
GPU_OP_HOT void gpu_opcode_store_r15_ri(void);
INLINE static void gpu_opcode_sat24(void);
INLINE static void gpu_opcode_pack(void);

INLINE static void executeOpcode(uint32_t index);

static const uint8_t gpu_opcode_cycles[64] =
{
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1,
	1,  1,  1,  1,  1,  1,  1,  1
};

static uint8_t gpu_ram_8[0x1000];
uint32_t gpu_pc;


/* Diagnostic IRQ counters (see gpu.h). Pure observability — incremented on
 * GPUSetIRQLine(line, ASSERT_LINE), reset in GPUReset. */
uint32_t gpu_irq0_count = 0;
uint32_t gpu_irq3_count = 0;
static uint32_t gpu_acc;
static uint32_t gpu_remain;
static uint32_t gpu_hidata;
static uint32_t gpu_flags;
static uint32_t gpu_matrix_control;
static uint32_t gpu_pointer_to_matrix;
static uint32_t gpu_data_organization;
static uint32_t gpu_control;
static uint32_t gpu_div_control;
// There is a distinct advantage to having these separated out--there's no need to clear
// a bit before writing a result. I.e., if the result of an operation leaves a zero in
// the carry flag, you don't have to zero gpu_flag_c before you can write that zero!
static uint8_t gpu_flag_z, gpu_flag_n, gpu_flag_c;
uint32_t gpu_reg_bank_0[32];
uint32_t gpu_reg_bank_1[32];
static uint32_t * gpu_reg;
static uint32_t * gpu_alternate_reg;

/* Issue #811 helpers -- see the comment at gpu_ldx_slot.  The local
 * window is the same one GPUPipeMemAccess() treats as the GPU's own
 * bus; everything else goes through the external gateway. */
static void GPULoadNoteExternal(uint32_t addr)
{
   addr &= 0xFFFFFF;
   if (addr < 0xF02000 || addr > 0xF03FFF)
      gpu_ldx_slot = &gpu_reg[gpu_opcode_second_parameter];
}

/* Called right after an external load executed (gpu_ldx_slot set).
 * Decodes the instruction at gpu_pc -- the next one to execute -- and
 * returns the load's register slot if that instruction will overwrite
 * it ahead of the load data, else NULL.  Only peeks GPU local RAM, so
 * the fetch has no bus side effects. */
static uint32_t *GPULoadOverwritePeek(uint32_t *val, uint32_t *pc)
{
   uint32_t off, n, p1, p2;
   uint16_t op;
   uint8_t f;

   if (gpu_pc < GPU_WORK_RAM_BASE || gpu_pc >= GPU_WORK_RAM_BASE + 0x1000 - 1)
      return NULL;
   off = gpu_pc - GPU_WORK_RAM_BASE;
   op  = ((uint16_t)gpu_ram_8[off] << 8) | (uint16_t)gpu_ram_8[off + 1];
   n   = op >> 10;
   p1  = (op >> 5) & 0x1F;
   p2  = op & 0x1F;
   f   = gpu_pipe_flags[n];
   /* Must write field 2 without reading it (bit 2 set, bit 1 clear)... */
   if ((f & 6) != 4)
      return NULL;
   /* ...without reading it through field 1 either... */
   if ((f & 1) && p1 == p2)
      return NULL;
   /* ...and must not be a load/store (39-50, 58-61): those wait for the
    * external gateway, so they complete after the pending load. */
   if ((n >= 39 && n <= 50) || (n >= 58 && n <= 61))
      return NULL;
   if (&gpu_reg[p2] != gpu_ldx_slot)
      return NULL;
   *val = *gpu_ldx_slot;
   *pc  = gpu_pc;
   return gpu_ldx_slot;
}

static uint32_t gpu_instruction;
static uint32_t gpu_opcode_first_parameter;
static uint32_t gpu_opcode_second_parameter;

/* Branch delay-slot IRQ hazard state.  gpu_opcode_jump/jr execute their
 * delay-slot instruction inline and then apply the branch target to gpu_pc.
 * If the delay-slot instruction's side effects dispatch a GPU interrupt
 * synchronously (a GPU interrupt raised by a store in the slot, e.g. a
 * G_CTRL GPUINT0 self-interrupt while IMASK is already clear), then
 * GPUHandleIRQs must push the BRANCH TARGET as the return address
 * (the delay slot has completed; the next instruction is the target), and
 * the jump must NOT overwrite gpu_pc afterwards, or the vector jump is
 * clobbered: IMASK stays set forever, no interrupt is ever delivered again,
 * and CD transfers wedge (video_stall / cd_seek_wedge with G_FLAGS IMASK
 * stuck).  Transient within a single opcode's execution -- never live at a
 * savestate boundary, so deliberately not serialized.
 *
 * The canonical CD BIOS / game streaming-ISR epilogue -- `JUMP T,(Rret)`
 * with an IMASK-clearing `STORE Rflags,(G_FLAGS)` in the delay slot while
 * a FIFO interrupt is already latched -- used to be the main client of
 * this.  Since #865 it no longer dispatches inside the slot: the store's
 * interrupt re-check waits for the store to retire, which jump/jr reach
 * only AFTER applying the branch target, and that dispatch pushes the same
 * target-2 return address through the ordinary path. */
static uint32_t gpu_ds_branch_target;
static uint8_t  gpu_in_delay_slot;
static uint8_t  gpu_ds_irq_dispatched;

/* Instruction slots a GPU-issued G_FLAGS store waits out before it
 * retires: the slot holding the store itself, plus the one instruction
 * already past Read Operands behind it in the pipeline (JTRM v8 p.59).
 * While the delay is outstanding the register-bank switch the store
 * selects has not happened yet -- gpu_reg / gpu_alternate_reg still point
 * at the bank that was live when the store issued, so EVERY register
 * operand of the instruction behind it uses the pre-store bank -- and an
 * IMASK the store cleared is not yet clear for interrupt recognition
 * (gpuFlagsIRQPending).  The switch is committed (GPUUpdateRegisterBanks)
 * when the delay reaches zero, before a taken jump/jr's delay slot, or by
 * an interrupt.  The GPU port of the DSP's D_FLAGS model (#853, #865);
 * see the G_FLAGS case in GPUWriteLong for the citations. */
#define GPU_FLAGS_RETIRE_DELAY 2
static uint32_t gpuFlagsRetireDelay = 0;
/* hardware hazard checks (virtualjaguar_hw_hazards): the delay slot being
 * run, and the places already logged */
static uint32_t gpu_slot_pc;
static uint64_t gpuHazardSeen[64];   /* pc << 3 | kind */
static unsigned gpuHazardSeenCount;
/* Diagnostics (test ABI): places logged per hazard kind (GPU_HZ_*) since
 * GPUReset.  Not serialized. */
uint32_t gpu_hazard_places[8];
/* Per-instruction hazard checks (#1309).  All transient: what the
 * previous instruction left pending, the open mmult window and a strict
 * fix-up for the instruction being run.  Reset with GPUReset and on a
 * state load, never serialized; none of it touches emulation unless the
 * option is 'strict' (gpuHzRestore).
 *
 * Why a state load may drop it: the one part that touches emulation is a
 * divide whose quotient strict mode writes back after the next move, and
 * that pair never straddles the end of a GPUExec call -- under strict a
 * divide whose next instruction is a move/moveq into its register runs
 * the slice one instruction past its budget, the way the #811 late load
 * write-back does (hzDivArmed, gpu_hz_div_owed), and anything left at
 * the end is dropped.  Savestates are taken between slices, so a state
 * never holds one; a divide followed by anything else needs no fix-up.  What can be left pending is warn-only (loads, the
 * mmult window) and only decides what is logged.
 *
 * The history is dropped (gpu_hz_break) wherever the instruction the
 * hardware runs next is not the one after it in the program: an
 * interrupt vectoring, the GPU being started, and the option changing
 * between slices (gpuHzMode: history from before an off period, or from
 * the other mode, is stale). */
#define GPU_HZ_SLOT_INDEXED  0   /* indexed load/store in a delay slot */
#define GPU_HZ_SLOT_FLAGS    1   /* bank-switching flags store there */
#define GPU_HZ_LATE_WRITE    2   /* move/moveq over a pending result (bug 13) */
#define GPU_HZ_MMULT_WRITE   3   /* register write between two mmults */
#define GPU_HZ_MMULT_EXTLOAD 4   /* mmult with an external load pending */
#define GPU_HZ_STALE_ENABLES 5   /* GO with G_FLAGS enables never written */
static uint32_t *gpuHzPrevSlot;      /* register the previous op loads/divides into */
static uint8_t   gpuHzPrevKind;      /* 0 none, 1 local load, 2 external load, 3 divide */
static uint8_t   gpuHzMmultOpen;     /* an mmult ran, no jump since */
static uint8_t   gpuHzMmultWrote;    /* ...and a register was written after it */
static uint32_t  gpuHzMmultWritePc;
static uint32_t *gpuHzRestore;       /* strict: put the quotient back after this op */
static uint32_t  gpuHzRestoreVal;
/* A taken jump/jr ran its delay slot through the checks, so the jump's
 * own gpu_hz_post keeps what the slot left (the slot is the instruction
 * right before the target). */
static uint8_t   gpuHzSlotRan;
/* hwHazards as of the last GPUExec slice; 0xFF = none since reset. */
static uint8_t   gpuHzMode = 0xFF;
/* A divide in a taken jump's delay slot, pipeline model on: the model
 * only scoreboards divides GPUExec dispatches itself, so the checks keep
 * the slot's one here (register, in its bank, and when its quotient is
 * due) until it is read, due, or the history is dropped.  Diagnostic
 * only, like the bank tags. */
static uint32_t *gpuHzSlotDiv;
static uint64_t  gpuHzSlotDivDone;
/* G_FLAGS has been written (any width, by anyone) since GPUReset. */
static uint8_t   gpuFlagsWritten;
static void gpu_hazard(uint32_t pc, unsigned kind, const char *fmt, ...);
static void gpu_hz_break(void);
static int  gpu_hz_div_owed(void);
static void gpu_hz_bank_switch(int oldBank);
/* A GPU-issued G_FLAGS store cleared IMASK and interrupt recognition has
 * not re-opened yet.  The GPU's analog of the DSP's IMASKCleared: the
 * G_FLAGS store used to call GPUHandleIRQs itself, and now the retire
 * point does instead (GPUExec's countdown, or a taken jump/jr after its
 * redirect). */
static uint8_t  gpuFlagsIRQPending = 0;

/* 68K -> GPU-local-RAM communication sync.
 *
 * JaguarExecuteNew() runs the 68000 for a whole scheduler slice and only then
 * gives the GPU the matching number of RISC cycles, so the 68000 can advance
 * a couple of hundred cycles -- easily a whole interrupt entry -- before the
 * GPU observes anything the 68000 wrote.  On silicon the two run
 * concurrently: the GPU is clocked at the full system clock and the 68000 at
 * system_clock/2 (JTRM clock hierarchy: 26.590906 MHz vs 13.295453 MHz NTSC,
 * exactly 2:1), and the 68000 is the *lowest* priority bus master (JTRM bus
 * priority table: CPU is 11 of 11, below GPU normal at 9), so a GPU spinning
 * on a location in its own local RAM samples a 68000 write within a handful
 * of RISC cycles.
 *
 * Pitfall: The Mayan Adventure depends on that.  Its GPU parks in a 3-word
 * poll loop on a mailbox at $F03E30, and the 68000 feeds it a parameter block
 * at $F03E00 followed by the routine address in the mailbox.  With the
 * coarse-grained interleaving the 68000 got as far as taking an interrupt and
 * rewriting a parameter before the GPU sampled the mailbox, so the object
 * list builder ran with the *next* caller's element count (800 instead of
 * 213) and wrote 587 longwords of colour data past the end of its buffer,
 * over the game's own data at $43FBC-$448E8 (issue #138: it corrupts the
 * palette-fade parameter block, whose GPU ISR then loops for ~65000
 * iterations, never reaches its epilogue, and leaks 4 bytes of GPU stack per
 * interrupt until r31 walks out of local RAM; it also leaves the odd pointer
 * that makes the 68000 take the address error fixed in 3ba2f56).
 *
 * GPUSyncToM68K() closes the gap without changing anybody's cycle budget: at
 * a 68000 write into GPU local RAM the GPU is advanced to the position the
 * 68000 has already reached inside the current slice (68K cycles run x 2),
 * clamped to the slice budget, and the scheduler's end-of-slice call then
 * runs only the remainder.  Total RISC cycles per slice are unchanged; only
 * *when* within the slice they are spent moves. */
static int32_t gpuSliceBudget;
static int32_t gpuSliceSpent;
/* Log stamps only (GPURunElapsedUs): RISC cycles the GPU ran in earlier
 * GPUExec() calls since the scheduler's slice ended -- the Object
 * Processor's inline steps from a halfline event -- so a later step's
 * [hazard] line is not stamped from the same event time as an earlier one.
 * gpuSliceOpen: between GPUBeginSlice() and GPUEndSlice(), when runs are
 * counted in the slice instead.  Transient, not serialized. */
static int32_t gpuEventSpent;
static int     gpuSliceOpen;

#define GPU_RUNNING	(gpu_control & 0x01)

#define RM		gpu_reg[gpu_opcode_first_parameter]
#define RN		gpu_reg[gpu_opcode_second_parameter]
#define ALTERNATE_RM	gpu_alternate_reg[gpu_opcode_first_parameter]
#define ALTERNATE_RN	gpu_alternate_reg[gpu_opcode_second_parameter]
#define IMM_1		gpu_opcode_first_parameter
#define IMM_2		gpu_opcode_second_parameter

#define SET_FLAG_Z(r)	(gpu_flag_z = ((r) == 0));
#define SET_FLAG_N(r)	(gpu_flag_n = (((uint32_t)(r) >> 31) & 0x01));

#define RESET_FLAG_Z()	gpu_flag_z = 0;
#define RESET_FLAG_N()	gpu_flag_n = 0;
#define RESET_FLAG_C()	gpu_flag_c = 0;

#define CLR_Z			(gpu_flag_z = 0)
#define CLR_ZN			(gpu_flag_z = gpu_flag_n = 0)
#define CLR_ZNC			(gpu_flag_z = gpu_flag_n = gpu_flag_c = 0)
#define SET_Z(r)		(gpu_flag_z = ((r) == 0))
#define SET_N(r)		(gpu_flag_n = (((uint32_t)(r) >> 31) & 0x01))
#define SET_C_ADD(a,b)		(gpu_flag_c = ((uint32_t)(b) > (uint32_t)(~(a))))
#define SET_C_SUB(a,b)		(gpu_flag_c = ((uint32_t)(b) > (uint32_t)(a)))
#define SET_ZN(r)		SET_N(r); SET_Z(r)
#define SET_ZNC_ADD(a,b,r)	SET_N(r); SET_Z(r); SET_C_ADD(a,b)
#define SET_ZNC_SUB(a,b,r)	SET_N(r); SET_Z(r); SET_C_SUB(a,b)

static const uint32_t gpu_convert_zero[32] =
	{ 32,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31 };

uint8_t * branch_condition_table = 0;
#define BRANCH_CONDITION(x)	branch_condition_table[(x) + ((jaguar_flags & 7) << 5)]

static uint32_t gpu_in_exec = 0;
static uint32_t gpu_releaseTimeSlice_flag = 0;
/* GPU execution LIVENESS counter -- not an exact executed-opcode count:
 * delay-slot instructions run inline inside jump/jr without incrementing
 * it.  That cannot produce a frozen counter on a live core (the jump/jr
 * that owns the delay slot is itself counted), which is all the consumer
 * needs: the crash watchdog (src/core/crash_detect.c) asks "is the GPU
 * actually executing?" -- the sampled PC alone aliases on wait/spin loops
 * under deterministic slice budgets (the Super Burnout false positive,
 * issue #378 pilot).  Wraparound is fine: consumers compare deltas. */
uint32_t gpu_exec_opcode_count = 0;
/* Delay-slot instructions run inline by a taken jump/jr, which the
 * liveness counter above leaves out (the idle-skip probe relies on that).
 * The hazard log adds the two to report how many instructions ran. */
static uint32_t gpu_ds_opcode_count = 0;
/* Delay-slot instructions the jump/jr bodies run inline (above), which
 * gpu_exec_opcode_count leaves out.  Diagnostic only, never read by the
 * emulation: GPUGetPipeCounters() adds it so the performance adviser
 * (src/core/perf_advisor.c) sees every executed instruction.  Wraps. */
static uint32_t gpu_exec_delay_slots = 0;

#ifdef VJ_TRACE
/* GPU busy-time census (timing campaign S0, docs/timing-campaign-plan.md).
 *
 * Test ABI only: compiled under VJ_TRACE, which the Makefile defines
 * exactly when TEST_EXPORTS=1, so shipped objects contain none of this
 * (no symbols, no branch in GPUExec).  Never serialised.
 *
 * The GPU is budget-saturated in every configuration -- it never idles,
 * it spins -- so opcode counts cannot say how much of a field the GPU was
 * actually WORKING.  This splits the cycles deducted from the slice budget
 * (opcode cycles + bus stall + pipeline stall, after the RISC-clock-scale
 * conversion, i.e. exactly what `cycles -=` consumes) into:
 *   - spin cycles: instruction start PC inside one of up to
 *     GPU_BUSY_MAX_WINDOWS caller-supplied [lo,hi) windows (the probe
 *     fills the table via dlsym; no game address lives in src/);
 *   - work cycles: everything else.
 * Cycles consumed in bulk by the idle-loop fast-forward are credited to
 * the window that holds the loop head (a skipped loop is a spin loop by
 * construction), so the totals are identical with the fast-forward on
 * or off.
 *
 * Disarmed cost: GPUExec caches gpu_busy_armed in a local at slice entry
 * (same shape as gdbArmedSlice) -- one never-taken branch per instruction.
 * Arm with gpu_busy_arm(1); windows are set with gpu_busy_set_window(). */
#define GPU_BUSY_MAX_WINDOWS 8
int      gpu_busy_armed = 0;
uint32_t gpu_busy_nwin = 0;
uint32_t gpu_busy_win_lo[GPU_BUSY_MAX_WINDOWS];
uint32_t gpu_busy_win_hi[GPU_BUSY_MAX_WINDOWS];
uint64_t gpu_busy_win_cycles[GPU_BUSY_MAX_WINDOWS];
uint64_t gpu_busy_work_cycles = 0;
uint64_t gpu_busy_work_ops = 0;
uint64_t gpu_busy_total_cycles = 0;

void gpu_busy_set_window(uint32_t i, uint32_t lo, uint32_t hi)
{
	if (i >= GPU_BUSY_MAX_WINDOWS)
		return;
	gpu_busy_win_lo[i] = lo;
	gpu_busy_win_hi[i] = hi;
	gpu_busy_win_cycles[i] = 0;
	if (i + 1 > gpu_busy_nwin)
		gpu_busy_nwin = i + 1;
}

void gpu_busy_arm(int on)
{
	gpu_busy_armed = on ? 1 : 0;
}

void gpu_busy_reset(void)
{
	uint32_t i;
	for (i = 0; i < GPU_BUSY_MAX_WINDOWS; i++)
		gpu_busy_win_cycles[i] = 0;
	gpu_busy_work_cycles = 0;
	gpu_busy_work_ops = 0;
	gpu_busy_total_cycles = 0;
}

/* `ops` is the instruction count the cycles stand for (1 per executed
 * instruction; n*opcost for a fast-forwarded stretch). */
static void gpu_busy_account(uint32_t pc, uint32_t cyc, uint32_t ops)
{
	uint32_t i;
	gpu_busy_total_cycles += cyc;
	for (i = 0; i < gpu_busy_nwin; i++)
	{
		if (pc >= gpu_busy_win_lo[i] && pc < gpu_busy_win_hi[i])
		{
			gpu_busy_win_cycles[i] += cyc;
			return;
		}
	}
	gpu_busy_work_cycles += cyc;
	gpu_busy_work_ops += ops;
}
#endif /* VJ_TRACE */

/* Timeslice bookkeeping for GPU-raised 68K interrupts (CPUINT).
 *
 * The main loop runs the 68K's timeslice to completion BEFORE the GPU's
 * (JaguarExecuteNew), so the GPU observes 68K writes "from the future": a
 * mailbox command written near the END of a 68K slice is visible to the GPU
 * at the START of its own slice covering the same emulated interval.  If the
 * GPU responds with a CPUINT and we deliver it synchronously, the 68K can
 * receive the interrupt BEFORE it has executed the instructions that follow
 * the mailbox write -- on silicon that ordering is physically impossible,
 * because the GPU's decode path from mailbox poll to the G_CTRL store takes
 * thousands of GPU cycles while `move.l -> stop` is ~6 CPU cycles.  Games
 * built on the standard coprocessor handshake (command; stop; wait for the
 * one-shot CPUINT) then deadlock on a lost wakeup (BrainDead 13 FMV engine).
 *
 * Fix: deliver GPU-raised CPUINT through the event scheduler at
 *   (slice budget + GPU cycles actually consumed to reach the store) usec,
 * i.e. the GPU's own measured decode latency replayed into the 68K's next
 * slice.  That is provably never EARLIER than silicon (write time <= slice
 * end, decode consumed >= true decode path) and late by at most one slice
 * (~32 usec), well inside real-world interrupt-latency slack.  No tuned
 * constants: the offset is whatever the emulated GPU actually executed. */
static int32_t gpuExecSliceBudget = 0;
static int32_t gpuExecSliceRemaining = 0;

void GPUReleaseTimeslice(void)
{
	gpu_releaseTimeSlice_flag = 1;
}

/* Event-scheduler callback: deliver a GPU-raised CPUINT to the 68K.
 * TOMSetPendingGPUInt() latches the pending bit and asserts the 68K IRQ
 * if the GPU interrupt is still enabled in INT1 (TOMAssertEnabledIRQs). */
void GPUCPUINTCallback(void)
{
	TOMSetPendingGPUInt();
}

uint32_t GPUGetPC(void)
{
	return gpu_pc;
}

/* Diagnostic-only accessor, added for `monitor regs gpu` (the GDB stub,
 * issue #652): the raw G_CTRL value (GPUGO, SINGLE_STEP, IMASK and the
 * REGPAGE bit), read-only -- writing this is not exposed, since it is
 * exactly the register real hardware uses to start/stop the RISC core
 * and a debugger accidentally toggling GPUGO would be far more
 * surprising than useful. */
uint32_t GPUGetControl(void)
{
	return gpu_control;
}

/* Diagnostic-only accessor (issue #406 investigation): expose the active
 * register bank so test harnesses can inspect GPU register state without
 * a full savestate. Not part of the shipped ABI (production link uses
 * exports.list, which does not have the _GPU* wildcard). Also used
 * unconditionally by the GDB stub (src/debug/gdbtarget.c, issue #652)
 * to serve GDB thread 2's register file -- see GPUSetReg below for the
 * write side. */
uint32_t GPUGetReg(int n)
{
	if (n < 0 || n > 31)
		return 0;
	return gpu_reg[n];
}

/* Write side of GPUGetReg, added for the GDB stub (issue #652): "G"
 * (write all registers) pokes the ACTIVE bank directly, exactly
 * mirroring what GPUGetReg reads -- not the $F02000-$F020FF MMIO window,
 * which addresses both banks unconditionally by register number and
 * would silently write the wrong one whenever REGPAGE has bank_1
 * active. A raw poke, like m68k_set_reg(): no side effects, same as any
 * other debugger register write. */
void GPUSetReg(int n, uint32_t v)
{
	if (n < 0 || n > 31)
		return;
	gpu_reg[n] = v;
}

/* GPUGetPC's write counterpart, added for the GDB stub (issue #652). A
 * raw poke of gpu_pc, not a simulated G_CTRL PC-latch write -- GDB
 * setting PC must not also toggle GPUGO or any other control-register
 * side effect. */
void GPUSetPC(uint32_t pc)
{
	gpu_pc = pc;
}

/* Diagnostic accessor: the GPU_FLAGS register value.  The live N/C/Z
 * bits are kept separately in gpu_flag_n/c/z (cheap RMW for the ALU
 * ops) and folded into gpu_flags only on the $F02100 bus-read path, so
 * the word's own low bits can be stale; this returns the word with the
 * live bits merged in, like a DEBUGGER read of $F02100, and stores
 * nothing (the fold into gpu_flags is savestate-visible).  Unlike that
 * read it does not mask the write-only CINT strobe bits.
 *
 * Originally vjtrace-only (#408) and gated behind VJ_TRACE; the GDB stub
 * (issue #652) needs it in every build (shipped-by-default, off by
 * default -- see docs/gdb-stub-design.md), so it is unconditional now.
 * This does not change the shipped dylib's exported symbol list --
 * production links still use exports.list, which never listed this. */
uint32_t GPUGetFlags(void)
{
	return (gpu_flags & 0xFFFFFFF8)
		| ((uint32_t)(gpu_flag_n ? 1 : 0) << 2)
		| ((uint32_t)(gpu_flag_c ? 1 : 0) << 1)
		| (uint32_t)(gpu_flag_z ? 1 : 0);
}

/* See gpu.h.  gpuFlagsIRQPending is set only by a GPU store that cleared
 * IMASK, and both are dropped when the store retires. */
int GPUIMaskClearPending(void)
{
	return (gpuFlagsRetireDelay && gpuFlagsIRQPending) ? 1 : 0;
}

/* Write side of GPUGetFlags, added for the GDB stub (issue #652) and
 * used by the debug interface's set_reg.  Leaves the GPU in the state a
 * host write of the same value to G_FLAGS leaves it in, as far as the
 * flags themselves go: the word, the live N/C/Z bits the ALU and the
 * condition codes actually use, and the register bank REGPAGE / IMASK
 * select.  It is still not the G_FLAGS MMIO write path -- see the
 * GPUSetPC comment above: no interrupt-latch clear (the CINT strobes act
 * on G_CTRL, not on the flags), no interrupt dispatch, and IMASK is
 * taken as given, so a debugger can put back a flags word it read
 * (a bus write can only clear IMASK).  An IMASK this clears is serviced
 * when the GPU next runs: GPUExec re-checks interrupts on entry.  A
 * GPU-issued G_FLAGS store still in its retire window keeps its
 * interrupt re-check; its bank commit recomputes the same bank. */
void GPUSetFlags(uint32_t v)
{
	gpu_flags  = v;
	gpu_flag_z = (uint8_t)(v & ZERO_FLAG);
	gpu_flag_c = (uint8_t)((v & CARRY_FLAG) >> 1);
	gpu_flag_n = (uint8_t)((v & NEGA_FLAG) >> 2);
	GPUUpdateRegisterBanks();
	/* The enables now hold what the debugger chose, not what the boot
	 * left: the stale-enables hazard check (#1309) must not fire. */
	gpuFlagsWritten = 1;
}

/* See gpu.h.  Pure reads: nothing here is written. */
void GPUDbgGetRegs(GPUDbgRegs *o) {
	if (!o)
		return;
	o->flags = ((gpu_flags & 0xFFFFFFF8) | ((gpu_flag_n ? 1u : 0u) << 2) | ((gpu_flag_c ? 1u : 0u) << 1) | (gpu_flag_z ? 1u : 0u)) & 0xFFFFC1FF;
	o->mtxc = gpu_matrix_control;
	o->mtxa = gpu_pointer_to_matrix;
	o->end = gpu_data_organization;
	o->hidata = gpu_hidata;
	o->remain = gpu_remain;
	o->divctrl = gpu_div_control;
}

#ifdef VJ_TRACE
/* Diagnostic-only accessor (vjtrace #408 snapshot export): expose GPU
 * local work RAM (the REGSGPU/GPURAM sections of vjtrace_snapshot()).
 * Same not-in-shipped-ABI caveat as GPUGetReg above. */
uint8_t * GPUGetRAM(void)
{
	return gpu_ram_8;
}
#endif /* VJ_TRACE */

void build_branch_condition_table(void)
{
   unsigned i, j;

   if (branch_condition_table)
      return;

   branch_condition_table = (uint8_t *)malloc(32 * 8 * sizeof(branch_condition_table[0]));

   if (!branch_condition_table)
      return;

   for(i=0; i<8; i++)
   {
      for(j=0; j<32; j++)
      {
         int result = 1;
         if (j & 1)
            if (i & ZERO_FLAG)
               result = 0;
         if (j & 2)
            if (!(i & ZERO_FLAG))
               result = 0;
         if (j & 4)
            if (i & (CARRY_FLAG << (j >> 4)))
               result = 0;
         if (j & 8)
            if (!(i & (CARRY_FLAG << (j >> 4))))
               result = 0;
         branch_condition_table[i * 32 + j] = result;
      }
   }
}

// GPU byte access (read)
uint8_t GPUReadByte(uint32_t offset, uint32_t who/*=UNKNOWN*/)
{
	if ((offset >= GPU_WORK_RAM_BASE) && (offset < GPU_WORK_RAM_BASE+0x1000))
		return gpu_ram_8[offset & 0xFFF];
	else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset < GPU_CONTROL_RAM_BASE+0x20))
	{
		uint32_t data = GPUReadLong(offset & 0xFFFFFFFC, who);

		if ((offset & 0x03) == 0)
			return data >> 24;
		else if ((offset & 0x03) == 1)
			return (data >> 16) & 0xFF;
		else if ((offset & 0x03) == 2)
			return (data >> 8) & 0xFF;
		else if ((offset & 0x03) == 3)
			return data & 0xFF;
	}

	return JaguarReadByte(offset, who);
}

// GPU word access (read)
uint16_t GPUReadWord(uint32_t offset, uint32_t who/*=UNKNOWN*/)
{
	if ((offset >= GPU_WORK_RAM_BASE) && (offset < GPU_WORK_RAM_BASE+0x1000))
	{
		uint16_t data;
		offset &= 0xFFF;
		data    = ((uint16_t)gpu_ram_8[offset] << 8) | (uint16_t)gpu_ram_8[offset+1];
		return data;
	}
	else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset < GPU_CONTROL_RAM_BASE+0x20))
	{
		uint32_t data;

		// This looks and smells wrong...
		// But it *might* be OK...
		if (offset & 0x01)			// Catch cases 1 & 3... (unaligned read)
			return (GPUReadByte(offset, who) << 8) | GPUReadByte(offset+1, who);

		data = GPUReadLong(offset & 0xFFFFFFFC, who);

		if (offset & 0x02)			// Cases 0 & 2...
			return data & 0xFFFF;
		return data >> 16;
	}

	return JaguarReadWord(offset, who);
}

// GPU dword access (read)
uint32_t GPUReadLong(uint32_t offset, uint32_t who/*=UNKNOWN*/)
{
	if (offset >= 0xF02000 && offset <= 0xF020FF)
	{
		uint32_t reg = (offset & 0xFC) >> 2;
		return (reg < 32 ? gpu_reg_bank_0[reg] : gpu_reg_bank_1[reg - 32]);
	}

	if ((offset >= GPU_WORK_RAM_BASE) && (offset <= GPU_WORK_RAM_BASE + 0x0FFC))
	{
		offset &= 0xFFF;
		return ((uint32_t)gpu_ram_8[offset] << 24) | ((uint32_t)gpu_ram_8[offset+1] << 16)
			| ((uint32_t)gpu_ram_8[offset+2] << 8) | (uint32_t)gpu_ram_8[offset+3];//*/
	}
	else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset <= GPU_CONTROL_RAM_BASE + 0x1C))
	{
		offset &= 0x1F;
		switch (offset)
		{
			case 0x00:
				/* A debugger read (vjdebug peek / RISC disassembly, the GDB
				 * stub) gets the same value without folding the live N/C/Z
				 * bits back into gpu_flags: that store is invisible to the
				 * GPU but changes the savestate, and a peek must change
				 * nothing. */
				if (who == DEBUGGER)
					return ((gpu_flags & 0xFFFFFFF8)
						| ((uint32_t)(gpu_flag_n ? 1 : 0) << 2)
						| ((uint32_t)(gpu_flag_c ? 1 : 0) << 1)
						| (uint32_t)(gpu_flag_z ? 1 : 0)) & 0xFFFFC1FF;

				gpu_flag_c = (gpu_flag_c ? 1 : 0);
				gpu_flag_z = (gpu_flag_z ? 1 : 0);
				gpu_flag_n = (gpu_flag_n ? 1 : 0);

				gpu_flags = (gpu_flags & 0xFFFFFFF8) | (gpu_flag_n << 2) | (gpu_flag_c << 1) | gpu_flag_z;

				return gpu_flags & 0xFFFFC1FF;
			case 0x04:
				return gpu_matrix_control;
			case 0x08:
				return gpu_pointer_to_matrix;
			case 0x0C:
				return gpu_data_organization;
			case 0x10:
				return gpu_pc;
			case 0x14:
				return gpu_control;
			case 0x18:
				return gpu_hidata;
			case 0x1C:
				return gpu_remain;
			default:								// unaligned long read
				break;
		}

		return 0;
	}

	return JaguarReadLong(offset, who);
}

// GPU byte access (write)
void GPUWriteByte(uint32_t offset, uint8_t data, uint32_t who/*=UNKNOWN*/)
{
   if ((offset >= GPU_WORK_RAM_BASE) && (offset <= GPU_WORK_RAM_BASE + 0x0FFF))
   {
      gpu_ram_8[offset & 0xFFF] = data;

      return;
   }
   else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset <= GPU_CONTROL_RAM_BASE + 0x1F))
   {
      uint32_t reg = offset & 0x1C;
      int bytenum = offset & 0x03;

      //This is definitely wrong!
      if ((reg >= 0x1C) && (reg <= 0x1F))
         gpu_div_control = (gpu_div_control & (~(0xFF << (bytenum << 3)))) | (data << (bytenum << 3));
      else
      {
         uint32_t old_data = GPUReadLong(offset & 0xFFFFFFC, who);
         bytenum = 3 - bytenum; // convention motorola !!!
         old_data = (old_data & (~(0xFF << (bytenum << 3)))) | (data << (bytenum << 3));
         GPUWriteLong(offset & 0xFFFFFFC, old_data, who);
      }
      return;
   }
   JaguarWriteByte(offset, data, who);
}

// GPU word access (write)
void GPUWriteWord(uint32_t offset, uint16_t data, uint32_t who/*=UNKNOWN*/)
{
   if ((offset >= GPU_WORK_RAM_BASE) && (offset <= GPU_WORK_RAM_BASE + 0x0FFE))
   {
      gpu_ram_8[offset & 0xFFF] = (data>>8) & 0xFF;
      gpu_ram_8[(offset+1) & 0xFFF] = data & 0xFF;//*/

      return;
   }
   else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset <= GPU_CONTROL_RAM_BASE + 0x1E))
   {
      if (offset & 0x01)		// This is supposed to weed out unaligned writes, but does nothing...
         return;
      //Dual locations in this range: $1C Divide unit remainder/Divide unit control (R/W)
      //This just literally sucks.
      if ((offset & 0x1C) == 0x1C)
      {
         //This doesn't look right either--handles cases 1, 2, & 3 all the same!
         if (offset & 0x02)
            gpu_div_control = (gpu_div_control & 0xFFFF0000) | (data & 0xFFFF);
         else
            gpu_div_control = (gpu_div_control & 0x0000FFFF) | ((data & 0xFFFF) << 16);
      }
      else
      {
         uint32_t old_data = GPUReadLong(offset & 0xFFFFFFC, who);

         if (offset & 0x02)
            old_data = (old_data & 0xFFFF0000) | (data & 0xFFFF);
         else
            old_data = (old_data & 0x0000FFFF) | ((data & 0xFFFF) << 16);

         GPUWriteLong(offset & 0xFFFFFFC, old_data, who);
      }

      return;
   }
   else if ((offset == GPU_WORK_RAM_BASE + 0x0FFF) || (offset == GPU_CONTROL_RAM_BASE + 0x1F))
      return;

   // Have to be careful here--this can cause an infinite loop!
   JaguarWriteWord(offset, data, who);
}

// GPU dword access (write)
void GPUWriteLong(uint32_t offset, uint32_t data, uint32_t who/*=UNKNOWN*/)
{
   if ((offset >= GPU_WORK_RAM_BASE) && (offset <= GPU_WORK_RAM_BASE + 0x0FFC))
   {
      offset &= 0xFFF;
      SET32(gpu_ram_8, offset, data);
      return;
   }
   else if ((offset >= GPU_CONTROL_RAM_BASE) && (offset <= GPU_CONTROL_RAM_BASE + 0x1C))
   {
      offset &= 0x1F;
      switch (offset)
      {
         case 0x00:
            {
               uint32_t oldFlags = gpu_flags;
               bool wasIMASK = (gpu_flags & IMASK) ? 1 : 0;
               bool IMASKCleared = wasIMASK && !(data & IMASK);
               /* any write sets the enables (word/byte writes come here
                * as a read-modify-write of the whole long) */
               gpuFlagsWritten = 1;
               gpu_flags = (data & ~IMASK) | ((data & IMASK) ? (gpu_flags & IMASK) : 0);
               /* virtualjaguar_hw_hazards: log only, changes nothing. */
               BusHazardFlagsWrite(GPU, oldFlags, gpu_flags, who);
               gpu_flag_z = gpu_flags & ZERO_FLAG;
               gpu_flag_c = (gpu_flags & CARRY_FLAG) >> 1;
               gpu_flag_n = (gpu_flags & NEGA_FLAG) >> 2;
               gpu_control &= ~((gpu_flags & CINT04FLAGS) >> 3);	// Interrupt latch clear bits
               /* A G_FLAGS store issued by the GPU itself does not retire
                * until the instruction behind it is already past Read
                * Operands.  JTRM v8 p.59: "writing a value to the flag
                * bits and making use of those flag bits in the following
                * instruction will not work properly due to pipe-lining
                * effects" -- at least one other instruction must lie
                * between (Software Reference v2.4 p.46 says two, four for
                * an indexed STORE; Hardware Bugs & Warnings p.3 #11 says
                * two NOPs after a STORE to G_FLAGS or D_FLAGS, naming the
                * register bank explicitly).  So the instruction already in
                * flight behind the store still runs with the OLD flags:
                *
                *  - Its register operands, sources AND destination, are in
                *    the PRE-store bank.  The REGPAGE / IMASK bank switch is
                *    deferred here and committed by GPUExec once the delay
                *    runs out (GPUFlagsRetire), so nothing per-operand is
                *    needed.
                *
                *  - An IMASK this store cleared is not really clear until
                *    the store retires, so that same slot still runs masked
                *    and cannot be preempted.  The interrupt re-check this
                *    case used to make inside the store moves to the retire
                *    point (gpuFlagsIRQPending), and GPUHandleIRQs holds
                *    off while it is outstanding.
                *
                * A taken jump/jr commits the bank switch before its inline
                * delay slot and re-checks interrupts only after applying
                * the branch target.  JTRM v8 p.39 is explicit here, unlike
                * the DSP derivation (#853): "Jump instructions are always
                * atomic with the instruction which succeeds them", and of
                * the example ISR epilogue `jump (r28); store r29,(r30)`
                * (the G_FLAGS restore in the delay slot) "Interrupts are
                * re-enabled on the instruction after the jump".
                *
                * WINDOW LENGTH: the store plus ONE instruction
                * (GPU_FLAGS_RETIRE_DELAY = 2), i.e. v8's "at least one
                * other instruction", the same length the DSP model uses
                * (d220aa2, #853).  The stricter SWR/HBW counts are read as
                * programmer margins; the indexed-STORE extra latency is
                * not modelled.  See docs/jtrm-errata.md B10.
                *
                * Host (68K/DSP/blitter) writes are not in the GPU pipeline
                * and switch the bank at once.  OR, not assign, for the
                * re-check: a host write must not drop the interrupt a
                * still-pending GPU store owes. */
               if (who == GPU)
               {
                  gpuFlagsRetireDelay = GPU_FLAGS_RETIRE_DELAY;
                  if (IMASKCleared)
                     gpuFlagsIRQPending = 1;
               }
               else
               {
                  IMASKCleared = IMASKCleared || gpuFlagsIRQPending;
                  gpuFlagsRetireDelay = 0;
                  gpuFlagsIRQPending  = 0;
                  GPUUpdateRegisterBanks();
                  if (IMASKCleared)					// If IMASK was cleared,
                     GPUHandleIRQs();				// see if any other interrupts need servicing!
               }
               break;
            }
         case 0x04:
            gpu_matrix_control = data;
            break;
         case 0x08:
            // This can only point to long aligned addresses
            gpu_pointer_to_matrix = 0xF03000 | (data & 0xFFC);
            break;
         case 0x0C:
            gpu_data_organization = data;
            break;
         case 0x10:
            /* Immediate retarget.  A write to G_PC while the GPU is
             * already running is a jump; record it so gpu_runaway does
             * not treat the new page as a data-buffer escape.  A write
             * while stopped is the start address for the next GO --
             * recording it here matches the GO-edge call below. */
            gpu_pc = data;
            CrashDetectNoteGPUGo(gpu_pc);
            break;
         case 0x14:
            {
               int wasRunning = GPU_RUNNING;

               data &= ~0xF7C0;		// Disable writes to INT_LAT0-4 & TOM version number

               // check for GPU -> CPU interrupt
               if (data & 0x02)
               {
                  if (TOMIRQEnabled(IRQ_GPU))
                  {
                     //This is the programmer's responsibility, to make sure the handler is valid, not ours!
                     //					if ((TOMIRQEnabled(IRQ_GPU))// && (JaguarInterruptHandlerIsValid(64)))
                     if (who == GPU && !m68k_is_stopped())
                     {
                        /* GPU-raised CPUINT while the 68K is RUNNING: never
                         * deliver synchronously -- the 68K may still be on
                         * its way to the `stop` of a command/stop/wait
                         * handshake, and consuming the one-shot wakeup
                         * before the halt deadlocks it.  See the
                         * gpuExecSliceBudget comment block.  (If the 68K is
                         * already stopped, immediate delivery just wakes it
                         * -- no race is possible -- so we keep the cheap
                         * path and avoid fragmenting the timeslice.) */
                        double riscUSec = (vjs.hardwareTypeNTSC
                           ? RISC_CYCLE_IN_USEC : RISC_CYCLE_PAL_IN_USEC);
                        double consumed = (double)(gpuExecSliceBudget - gpuExecSliceRemaining);
                        SetCallbackTime(GPUCPUINTCallback,
                           ((double)gpuExecSliceBudget + consumed) * riscUSec, EVENT_MAIN);
                        GPUReleaseTimeslice();
                     }
                     else
                     {
                        TOMSetPendingGPUInt();
                        m68k_set_irq(2);			// Set 68000 IPL 2
                        GPUReleaseTimeslice();
                     }
                  }
                  data &= ~0x02;
               }

               /* Apply GO and the other persistent control bits BEFORE
                * processing the CPU->GPU interrupt request below: a single
                * write may set GPUGO and INT0 together, and the interrupt
                * is only captured by a RUNNING GPU (see GPUSetIRQLine) —
                * so the GO bit must land first.  $06 (the two transient
                * interrupt-request bits) never persists in gpu_control. */
               gpu_control = (gpu_control & 0xF7C0) | (data & ~(0xF7C0 | 0x06));

               // GO/STOP transition trace: covers both host-issued G_CTRL
               // writes and GPU self-writes (STORE opcodes route through
               // this same GPUWriteLong path with who == GPU).
               if (!wasRunning && GPU_RUNNING)
               {
                  VJT_EMIT(VJT_EV_GPU_GO, GPU, 0, gpu_pc);
                  CrashDetectNoteGPUGo(gpu_pc);
                  /* Hazard check (#1309): started before anything wrote
                   * G_FLAGS, so its interrupt enables (bits 4-8, JTRM v8
                   * p.59) are whatever the boot left there.  The manual
                   * gives no reset value for them, so this is warned only
                   * (this core starts them at 0). */
                  if (hwHazards != HAZARDS_OFF && !gpuFlagsWritten)
                     gpu_hazard(gpu_pc, GPU_HZ_STALE_ENABLES, "GPU started with "
                                "the G_FLAGS interrupt enables (bits 4-8) never "
                                "written since reset: they hold whatever the boot "
                                "left there until the program writes G_FLAGS; "
                                "warned only");
                  /* A (re)started GPU has nothing in flight from before
                   * it stopped. */
                  gpu_hz_break();
               }
               else if (wasRunning && !GPU_RUNNING)
                  VJT_EMIT(VJT_EV_GPU_STOP, GPU, 0, gpu_pc);

               // check for CPU -> GPU interrupt #0
               if (data & 0x04)
               {
                  GPUSetIRQLine(0, ASSERT_LINE);
                  m68k_end_timeslice();
                  DSPReleaseTimeslice();
                  data &= ~0x04;
               }

               // if gpu wasn't running but is now running, execute a few cycles
#ifdef GPU_SINGLE_STEPPING
               if (gpu_control & 0x18)
                  GPUExec(1);
#endif
               // (?) If we're set running by the M68K (or DSP?) then end its timeslice to
               // allow the GPU a chance to run...
               // Yes! This partially fixed Trevor McFur...
               if (GPU_RUNNING)
                  m68k_end_timeslice();
               break;
            }
         case 0x18:
            gpu_hidata = data;
            break;
         case 0x1C:
            gpu_div_control = data;
            break;
            //		default:   // unaligned long write
            //exit(0);
            //__asm int 3
      }
      return;
   }

   //	JaguarWriteWord(offset, (data >> 16) & 0xFFFF, who);
   //	JaguarWriteWord(offset+2, data & 0xFFFF, who);
   // We're a 32-bit processor, we can do a long write...!
   JaguarWriteLong(offset, data, who);
}

// Change register banks if necessary
void GPUUpdateRegisterBanks(void)
{
   int bank = (gpu_flags & REGPAGE);		// REGPAGE bit
   uint32_t *was = gpu_reg;

   if (gpu_flags & IMASK)					// IMASK bit
      bank = 0;							// IMASK forces main bank to be bank 0

   if (bank)
      gpu_reg = gpu_reg_bank_1, gpu_alternate_reg = gpu_reg_bank_0;
   else
      gpu_reg = gpu_reg_bank_0, gpu_alternate_reg = gpu_reg_bank_1;

   /* Hazard checks (#1309): tag what the pipeline model still has pending
    * with the bank it was issued in.  Diagnostics only (nothing in
    * emulation reads the tags).  Done with the checks off too, under the
    * pipeline model only, so that turning them on later knows the bank of
    * every result still pending, also of one issued after the switch (32
    * compares a switch). */
   if (gpu_reg != was && vjs.gpuPipelineTiming)
      gpu_hz_bank_switch(was == gpu_reg_bank_1);
}

void GPUHandleIRQs(void)
{
   uint32_t bits, mask;
   uint32_t which = 0; //Isn't there a #pragma to disable this warning???

   /* A halted GPU (G_CTRL GPUGO=0) cannot service interrupts: the dispatch
    * sequence (push return address via r31, jump to vector) is executed by
    * the RISC core itself, and a stopped core executes nothing.  Dispatching
    * here while stopped pushes a return address through the STOPPED
    * context's r31 — if the 68K halted the GPU mid-handler (as Hover
    * Strike's CD driver does around seeks), that push lands inside GPU
    * code/variables and corrupts them.  A latch that was captured while the
    * GPU was still running is serviced by GPUExec() when it next runs.
    *
    * Note this is only about *servicing*.  A halted GPU does not capture new
    * interrupts at all — GPUSetIRQLine drops the assert rather than latching
    * it, so nothing accumulates across a stopped window.  The two rules are
    * pinned by tests/op/op_gpu_int_object{,_halted}.s in the acid suite.
    *
    * A single-step-paused GPU (G_CTRL SINGLE_STEP, bit 3) is the same case:
    * GPUGO is still set but the RISC core is not advancing (it is parked in a
    * coprocessor barrier — see GPUExec), so it likewise cannot run a dispatch
    * sequence.  Dispatching would retarget gpu_pc to a vector mid-barrier and
    * corrupt the handshake; defer until SINGLE_STEP clears and the core runs. */
   if (!GPU_RUNNING || (gpu_control & 0x08))
      return;

   // Bail out if we're already in an interrupt!
   if (gpu_flags & IMASK)
      return;

   /* IMASK reads clear the moment a GPU-issued G_FLAGS store is decoded,
    * but the store has not retired yet: the instruction behind it is
    * already in flight and still runs masked (see the G_FLAGS case in
    * GPUWriteLong).  Leave any latch standing in gpu_control; the retire
    * point (GPUFlagsRetire) re-checks, at most one instruction later.
    * This also covers GPUSetIRQLine arriving from an event callback while
    * a window straddles a slice boundary, and the slice-entry call in
    * GPUExec. */
   if (gpuFlagsRetireDelay && gpuFlagsIRQPending)
      return;

   // Get the interrupt latch & enable bits
   bits = (gpu_control >> 6) & 0x1F;
   mask = (gpu_flags >> 4) & 0x1F;

   // Bail out if latched interrupts aren't enabled
   bits &= mask;
   if (!bits)
      return;

   // Determine which interrupt to service
   if (bits & 0x01)
      which = 0;
   if (bits & 0x02)
      which = 1;
   if (bits & 0x04)
      which = 2;
   if (bits & 0x08)
      which = 3;
   if (bits & 0x10)
      which = 4;

   // set the interrupt flag
   gpu_flags |= IMASK;
   /* Hazard checks (#1309): the vector sequence runs between the
    * interrupted instruction and the handler's first, so nothing the
    * former left pending is "the previous instruction" any more. */
   gpu_hz_break();
   /* Taking an interrupt flushes the pipeline, so an un-retired G_FLAGS
    * store from before the vector fetch has no in-flight successor left to
    * shadow -- retire it rather than let it reach into the handler.  Its
    * owed re-check is this dispatch. */
   gpuFlagsRetireDelay = 0;
   gpuFlagsIRQPending  = 0;
   GPUUpdateRegisterBanks();

   /* Bank switch: the pipeline model's pending-load tracking is
    * per-register-number in the CURRENT bank; dispatching into the
    * other bank invalidates it.  Dropping the (tens of cycles of)
    * outstanding state is bounded and safe -- see the model header. */
   if (vjs.gpuPipelineTiming)
      GPUPipeTimingReset();

   // subqt  #4,r31		; pre-decrement stack pointer
   // move  pc,r30			; address of interrupted code
   // store  r30,(r31)     ; store return address
   /* That "store r30,(r31)" is an ordinary RISC LONG store, so hardware
    * ignores address bits 1-0 (see the alignment note on gpu_opcode_storep).
    * A game that takes a GPU interrupt while r31 still holds an unaligned
    * value pushes the return address into the longword containing r31 -- it
    * cannot straddle two longwords and corrupt the neighbour, which is what
    * an unmasked push here would do. */
   gpu_reg[31] -= 4;
   if (gpu_in_delay_slot)
   {
      /* Dispatch triggered by the delay-slot instruction itself (e.g. a
       * G_CTRL GPUINT0 self-interrupt; an IMASK-clearing G_FLAGS store in
       * the slot defers its re-check past the redirect instead, #865).
       * The delay slot has already executed, so the interrupted-code
       * address is the pending BRANCH TARGET, not gpu_pc (which still
       * points just past the delay slot).  Flag the in-flight jump opcode
       * so it does not overwrite gpu_pc (the vector) afterwards. */
      GPUWriteLong(gpu_reg[31] & 0xFFFFFFFC, gpu_ds_branch_target - 2, GPU);
      gpu_ds_irq_dispatched = 1;
   }
   else
      GPUWriteLong(gpu_reg[31] & 0xFFFFFFFC, gpu_pc - 2, GPU);

   // movei  #service_address,r30  ; pointer to ISR entry
   // jump  (r30)					; jump to ISR
   // nop
   gpu_pc = gpu_reg[30] = GPU_WORK_RAM_BASE + (which * 0x10);
}

/* Retire a GPU-issued G_FLAGS store (see the G_FLAGS case in
 * GPUWriteLong): commit the register-bank switch it selected and, if it
 * cleared IMASK, re-open interrupt recognition with the check the store
 * used to make itself.  Off the hot path -- reached only from GPUExec's
 * countdown and a taken jump/jr while a window or its re-check is owed. */
static void GPUFlagsRetire(void)
{
   gpuFlagsRetireDelay = 0;
   GPUUpdateRegisterBanks();
   if (gpuFlagsIRQPending)
   {
      gpuFlagsIRQPending = 0;
      GPUHandleIRQs();
   }
}

/* ---- hardware hazard checks (virtualjaguar_hw_hazards) ----
 * The GPU side of src/jerry/dsp.c's dsp_slot_check / dsp_flags_redirect:
 * each place logged once (warn, strict); strict also fails the way the
 * console can. */
/* kind: GPU_HZ_*; each (place, kind) logged once -- one line per rule,
 * so an instruction that breaks two rules (an mmult after a register
 * write with an external load also pending) logs both: each names a
 * different cause, and gpu_hazard_places counts per kind.  Stamped with the
 * system-clock cycle (JaguarClockCycles: emulated time at the GPU's place
 * in the slice) and the number of instructions the GPU has run, and once
 * the table is full one note that the rest are not */
static void gpu_hazard(uint32_t pc, unsigned kind, const char *fmt, ...)
{
   unsigned i;
   char what[256];
   va_list ap;
   uint64_t key = ((uint64_t)pc << 3) | (kind & 7);
   for (i = 0; i < gpuHazardSeenCount && i < 64; i++)
      if (gpuHazardSeen[i] == key)
         return;
   if (gpuHazardSeenCount > 64)
      return;
   if (gpuHazardSeenCount == 64)
   {
      gpuHazardSeenCount++;
      LOG_WRN("[hazard] GPU: 64 places logged; further ones are not\n");
      return;
   }
   gpuHazardSeen[gpuHazardSeenCount++] = key;
   gpu_hazard_places[kind & 7]++;
   va_start(ap, fmt);
   vsnprintf(what, sizeof(what), fmt, ap);
   va_end(ap);
   /* %.0f: a 64-bit count without %llu, which MSVC < 2015 lacks (exact
    * below 2^53 cycles, about ten years of emulated time). */
   LOG_WRN("[hazard] GPU $%06X (cycle %.0f, instruction %u): %s\n",
           (unsigned)pc, (double)JaguarClockCycles(GPU),
           (unsigned)(gpu_exec_opcode_count + gpu_ds_opcode_count), what);
}

/* ---- per-instruction checks (#1309) ----
 * Run from GPUExec around each instruction it dispatches when the option
 * is on, and from a taken jump/jr around its delay-slot instruction
 * (gpu_hz_slot_pre / gpu_hz_slot_post): the slot runs after the jump and
 * right before the target. */

/* A register write: the op writes its field-2 register (gpu_pipe_flags
 * bit 2: ALU ops, moves, loads, mmult, resmac...) or, for moveta, the
 * alternate bank's. */
#define GPU_HZ_WRITES_REG(index) \
   ((gpu_pipe_flags[(index)] & 4) || (index) == 36)
#define GPU_HZ_IS_LOAD(index) \
   (((index) >= 39 && (index) <= 44) || (index) == 58 || (index) == 59)

/* Tag "bank" of a result still pending when a savestate was loaded: it
 * was issued by the program that ran before the load, which is no bank
 * of the loaded state, so it is never the live bank's (gpu_hz_forget). */
#define GPU_HZ_TAG_PRELOAD 2

/* The pipeline model's pending result for register number `r` is the
 * live bank's: untagged, or tagged at a bank switch with the bank that is
 * live again now (see gpu_reg_ready_tag). */
static int gpu_hz_ready_live(uint32_t r)
{
   int live = (gpu_reg == gpu_reg_bank_1);
   if (gpu_reg_ready_tag[r] == gpu_reg_ready[r])
      return gpu_reg_ready_tag_bank[r] == live;
   return 1;
}

/* The pending result for register number `r` predates a savestate load. */
static int gpu_hz_ready_preload(uint32_t r)
{
   return gpu_reg_ready_tag[r] == gpu_reg_ready[r]
       && gpu_reg_ready_tag_bank[r] == GPU_HZ_TAG_PRELOAD;
}

/* GPUStateLoad: the pipeline model is not in the state, so what it still
 * has pending was issued before the load.  Retag it as such, and drop the
 * bank tags of the run before (a tag left over from there would otherwise
 * be read against the loaded state's bank).  Diagnostic state only: the
 * model's own gpu_reg_ready, which emulation reads, is left as it is. */
static void gpu_hz_forget(void)
{
   unsigned r;
   for (r = 0; r < 32; r++)
   {
      if (gpu_reg_ready[r] > gpu_pipe_clock)
      {
         gpu_reg_ready_tag[r]      = gpu_reg_ready[r];
         gpu_reg_ready_tag_bank[r] = GPU_HZ_TAG_PRELOAD;
      }
      else
      {
         gpu_reg_ready_tag[r]      = 0;
         gpu_reg_ready_tag_bank[r] = 0;
      }
   }
}

/* GPUUpdateRegisterBanks switched away from bank `oldBank`: what is still
 * pending and not yet tagged was issued there. */
static void gpu_hz_bank_switch(int oldBank)
{
   unsigned r;
   for (r = 0; r < 32; r++)
      if (gpu_reg_ready[r] > gpu_pipe_clock
          && gpu_reg_ready_tag[r] != gpu_reg_ready[r])
      {
         gpu_reg_ready_tag[r]      = gpu_reg_ready[r];
         gpu_reg_ready_tag_bank[r] = (uint8_t)(oldBank ? 1 : 0);
      }
}

/* Before instruction `index` at `pc` runs (operand fields decoded). */
static void gpu_hz_pre(uint32_t pc, uint32_t index)
{
   uint32_t p1 = gpu_opcode_first_parameter;
   uint32_t p2 = gpu_opcode_second_parameter;
   unsigned kind;
   int r, extPending;

   /* 1. TOM/JERRY bug 13, "Scoreboard failure on successive writes"
    * (JTRM v8 p.136, both Tom and Jerry), from p.35: "No score-board
    * protection applies to writes", so when two instructions write one
    * register and the first completes after the second, the writes land
    * out of order.  A move/moveq writes its destination without reading
    * it (gpu-timing-spec R2), so nothing holds it behind a load or divide
    * still writing that register; `move rN,rN` reads it and waits.
    * Only results that are written back late are a hazard, so the check
    * is deliberately narrower than "any write": an ALU op (moves, shifts,
    * sat...) or a mult/imult goes out in the stage after execute, ahead
    * of the next instruction's (R1, R2: "the write-write is resolved by
    * write-back priority, not a stall"); imacn/resmac are atomic with the
    * next instruction (R1); an mmult is one atomic sequence whose sum is
    * written like resmac's when it ends (R17).  None of them is held by
    * the scoreboard, so none can land after a later move: not reported.
    * The DSP check (dsp_hz_pre) is the same.  The previous instruction,
    * or -- with the pipeline timing model on -- any load/divide its
    * scoreboard still has pending. */
   if ((index == 34 && p1 != p2) || index == 35)
   {
      kind = 0;
      if (gpuHzPrevKind && gpuHzPrevSlot == &gpu_reg[p2])
         kind = gpuHzPrevKind;
      else if (vjs.gpuPipelineTiming && gpu_reg_ready[p2] > gpu_pipe_clock
               && gpu_hz_ready_live(p2))
         kind = 4;   /* not right after it: #811 does not cover it */
      else if (vjs.gpuPipelineTiming && gpuHzSlotDiv == &gpu_reg[p2]
               && gpuHzSlotDivDone > gpu_pipe_clock)
         kind = 4;   /* a delay slot's divide, see gpuHzSlotDiv */
      switch (kind)
      {
         case 1:
            gpu_hazard(pc, GPU_HZ_LATE_WRITE, "%s overwrites r%u while a local load "
                       "into it is still pending: the load can land after it "
                       "(TOM/JERRY bug 13, JTRM v8 p.136); warned only",
                       index == 35 ? "moveq" : "move", (unsigned)p2);
            break;
         case 2:
            gpu_hazard(pc, GPU_HZ_LATE_WRITE, "%s overwrites r%u while an external "
                       "load into it is still pending: the load data lands after "
                       "it (TOM/JERRY bug 13, JTRM v8 p.136), as this core already "
                       "runs it for the instruction right after the load",
                       index == 35 ? "moveq" : "move", (unsigned)p2);
            break;
         case 3:
            gpu_hazard(pc, GPU_HZ_LATE_WRITE, "%s overwrites r%u right after a divide "
                       "into it: the quotient is written back after it (no "
                       "scoreboard on writes, JTRM v8 p.35; TOM/JERRY bug 13, "
                       "p.136)%s", index == 35 ? "moveq" : "move", (unsigned)p2,
                       hwHazards == HAZARDS_STRICT ? " -- strict: the quotient wins" : "");
            /* Strict: the divide's result is what the register ends up
             * holding.  This core wrote the quotient at once, so it is in
             * the register now; put it back once the move has run. */
            if (hwHazards == HAZARDS_STRICT)
            {
               gpuHzRestore    = &gpu_reg[p2];
               gpuHzRestoreVal = gpu_reg[p2];
            }
            break;
         case 4:
            gpu_hazard(pc, GPU_HZ_LATE_WRITE, "%s overwrites r%u while a load or "
                       "divide into it is still pending (pipeline model): that "
                       "result can land after it (TOM/JERRY bug 13, JTRM v8 "
                       "p.136); warned only", index == 35 ? "moveq" : "move",
                       (unsigned)p2);
            break;
         default:
            break;
      }
   }

   /* An instruction that reads the slot divide's register waits for the
    * quotient (the scoreboard holds reads), so nothing is pending after
    * it. */
   if (gpuHzSlotDiv
       && (((gpu_pipe_flags[index] & 1) && gpuHzSlotDiv == &gpu_reg[p1])
           || ((gpu_pipe_flags[index] & 2) && gpuHzSlotDiv == &gpu_reg[p2])))
      gpuHzSlotDiv = NULL;

   if (index == 54)
   {
      /* 2. A register write between two mmults.  JTRM v8 p.140 ("Lies
       * and Damned Lies") only reports this as an allegation about MMULT
       * spacing (docs/jtrm-errata.md, section C), and the repo's docs do
       * not say how far apart the two may be, so this is warned only and
       * reads it narrowly: straight-line code (no jump/jr between) with a
       * register write after one mmult and before the next. */
      if (gpuHzMmultOpen && gpuHzMmultWrote)
         gpu_hazard(pc, GPU_HZ_MMULT_WRITE, "mmult after a register write "
                    "($%06X) since the previous mmult: reported to hang Tom "
                    "(JTRM v8 p.140, unconfirmed); warned only",
                    (unsigned)gpuHzMmultWritePc);
      /* 3. mmult while an external load is still pending: wrong result
       * some of the time (JTRM v8 p.140 MMULT allegations; the Software
       * Reference's "no LOAD/STORE before MMULT", docs/jtrm-errata.md).
       * The failure is not described, so warned only.  Pending = the
       * previous instruction was an external load (>= 7 sysclks, B2), or
       * the pipeline model still has an external load outstanding. */
      extPending = (gpuHzPrevKind == 2);
      if (!extPending && vjs.gpuPipelineTiming)
         for (r = 0; r < 32; r++)
            if (gpu_reg_ready_ext[r] && gpu_reg_ready[r] > gpu_pipe_clock
                && !gpu_hz_ready_preload((uint32_t)r))
            {
               extPending = 1;
               break;
            }
      if (extPending)
         gpu_hazard(pc, GPU_HZ_MMULT_EXTLOAD, "mmult while an external load is "
                    "still pending: the result can be wrong now and then "
                    "(JTRM v8 p.140, Software Reference: no LOAD before MMULT); "
                    "warned only");
      gpuHzMmultOpen  = 1;
      gpuHzMmultWrote = 0;
   }
   else if (gpuHzMmultOpen)
   {
      if (index == 52 || index == 53)
         gpuHzMmultOpen = 0;
      else if (!gpuHzMmultWrote && GPU_HZ_WRITES_REG(index))
      {
         gpuHzMmultWrote   = 1;
         gpuHzMmultWritePc = pc;
      }
   }
}

/* After instruction `index` ran (gpu_ldx_slot still says whether a load
 * went through the external gateway). */
static void gpu_hz_post(uint32_t index)
{
   if (gpuHzRestore)
   {
      *gpuHzRestore = gpuHzRestoreVal;
      gpuHzRestore  = NULL;
   }
   if (gpuHzSlotRan)
   {
      /* a taken jump/jr: its delay slot already left what the target
       * sees (gpu_hz_slot_post) */
      gpuHzSlotRan = 0;
      return;
   }
   if (GPU_HZ_IS_LOAD(index))
   {
      gpuHzPrevKind = gpu_ldx_slot ? 2 : 1;
      gpuHzPrevSlot = &gpu_reg[gpu_opcode_second_parameter];
   }
   else if (index == 21)
   {
      gpuHzPrevKind = 3;
      gpuHzPrevSlot = &gpu_reg[gpu_opcode_second_parameter];
   }
   else
   {
      gpuHzPrevKind = 0;
      gpuHzPrevSlot = NULL;
   }
}

/* Strict: is the instruction about to run (at gpu_pc) a move/moveq into
 * the register of the divide just run, so the divide's fix-up is owed?
 * Only then does GPUExec run it past the slice budget (hzDivArmed); an
 * unrelated instruction is left to the next slice.  The same test as
 * gpu_hz_pre's case 3.  Code outside local RAM is read without side
 * effects (JaguarPeekCodeWord); where that cannot be done (I/O space,
 * the CD registers) the next instruction is run anyway, whatever it is:
 * left to the next slice, a state saved in between would lose the
 * divide's history (it is not in the state) and the fix-up with it. */
static int gpu_hz_div_owed(void)
{
   uint32_t off, n, p1, p2;
   uint16_t op;

   if (gpuHzPrevKind != 3 || hwHazards != HAZARDS_STRICT)
      return 0;
   if (gpu_pc >= GPU_WORK_RAM_BASE && gpu_pc < GPU_WORK_RAM_BASE + 0x1000 - 1)
   {
      off = gpu_pc - GPU_WORK_RAM_BASE;
      op  = ((uint16_t)gpu_ram_8[off] << 8) | (uint16_t)gpu_ram_8[off + 1];
   }
   else if (!JaguarPeekCodeWord(gpu_pc, &op))
      return 1;
   n   = op >> 10;
   p1  = (op >> 5) & 0x1F;
   p2  = op & 0x1F;
   if (!((n == 34 && p1 != p2) || n == 35))
      return 0;
   return gpuHzPrevSlot == &gpu_reg[p2];
}

/* Forget the history: the next instruction does not follow the last one
 * (interrupt, GO, the option changed).  An instruction's own strict
 * fix-up (gpuHzRestore) is left to its gpu_hz_post. */
static void gpu_hz_break(void)
{
   gpuHzPrevSlot     = NULL;
   gpuHzPrevKind     = 0;
   gpuHzMmultOpen    = 0;
   gpuHzMmultWrote   = 0;
   gpuHzMmultWritePc = 0;
   gpuHzSlotRan      = 0;
   gpuHzSlotDiv      = NULL;
}

/* Clear the per-instruction state (reset, state load). */
static void gpu_hz_clear(void)
{
   gpu_hz_break();
   gpuHzRestore      = NULL;
   gpuHzRestoreVal   = 0;
}

/* A taken jump/jr is about to run its delay slot (`index` at `pc`,
 * decoded).  The jump is the slot's previous instruction: a jump leaves
 * nothing pending, so the history before it no longer counts. */
static void gpu_hz_slot_pre(uint32_t pc, uint32_t index)
{
   if (hwHazards == HAZARDS_OFF)
      return;
   gpuHzPrevKind = 0;
   gpuHzPrevSlot = NULL;
   gpu_hz_pre(pc, index);
}

/* ...and has run it: what the slot leaves pending is what the branch
 * target sees, so the jump's own gpu_hz_post keeps it. */
static void gpu_hz_slot_post(uint32_t index, uint32_t branch)
{
   if (hwHazards == HAZARDS_OFF)
      return;
   gpu_hz_post(index);
   gpuHzSlotRan = 1;
   if (index == 21 && vjs.gpuPipelineTiming)
   {
      /* The clock moves only once the branch is done: the branch's own
       * tick and the waits charged so far (the slot divide's own wait
       * for its operands included) come before the divide issues; the
       * refill after the slot does not. */
      gpuHzSlotDiv     = &gpu_reg[gpu_opcode_second_parameter];
      gpuHzSlotDivDone = gpu_pipe_clock + gpu_opcode_cycles[branch]
                       + gpu_opcode_cycles[index]
                       + (uint64_t)gpu_bus_stall + gpu_pipe_core_stall
                       + GPU_PIPE_DIV_TICKS;
   }
}

/* A taken branch's delay slot is about to run.  JTRM v8 p.140: "A jump
 * then an indexed store/load causes a crash when interrupts are enabled"
 * -- warned only, the failure is not described. */
static void gpu_slot_check(uint32_t index)
{
   gpu_slot_pc = gpu_pc;
   if (hwHazards == HAZARDS_OFF || (gpu_flags & IMASK))
      return;
   if (index == 43 || index == 44 || index == 49 || index == 50
       || (index >= 58 && index <= 61))
      gpu_hazard(gpu_slot_pc, GPU_HZ_SLOT_INDEXED, "indexed load/store in a jump's delay slot "
                 "with interrupts enabled (JTRM v8 p.140)");
}

/* After a taken branch: retire a G_FLAGS store the delay slot made (the
 * target then sees the new bank).  JTRM v8 p.140: with the IMASK clear in
 * the return jump's delay slot "the instruction that was interrupted may
 * not get the correct register bank" (TWI).  Strict: the target runs once
 * in the old bank, still masked, as it can on a console. */
static void gpu_flags_redirect(void)
{
   int now, after;

   if (!(gpuFlagsRetireDelay || gpuFlagsIRQPending))
      return;
   if (gpuFlagsRetireDelay && hwHazards != HAZARDS_OFF)
   {
      now = (gpu_reg == gpu_reg_bank_1);
      after = (gpu_flags & IMASK) ? 0 : ((gpu_flags & REGPAGE) ? 1 : 0);
      if (now != after)
      {
         gpu_hazard(gpu_slot_pc, GPU_HZ_SLOT_FLAGS, "G_FLAGS store in a taken jump's delay slot "
                    "switches the register bank: the target can run in the old "
                    "bank (JTRM v8 p.140)");
         if (hwHazards == HAZARDS_STRICT)
         {
            /* the branch itself is counted down after it returns: the
             * target is then the one instruction left in the window */
            gpuFlagsRetireDelay = 2;
            return;
         }
      }
   }
   GPUFlagsRetire();
}

void GPUSetIRQLine(int irqline, int state)
{
   uint32_t mask = 0x0040 << irqline;
   gpu_control &= ~mask;				// Clear the interrupt latch

   if (state)
   {
      /* A halted GPU (GPUGO=0) does not capture interrupts: the RISC
       * core's clock is stopped, so nothing samples the interrupt lines
       * and no latch accumulates.  Dropping the assert here is what real
       * silicon does — the source's LEVEL either still holds when the
       * GPU is restarted (and re-edges once software services it) or the
       * condition was consumed by the 68K in the meantime (e.g. a polled
       * DSA response) and no interrupt should be seen at all.  Latching
       * here instead meant every 68K stop/reprogram/restart of the GPU
       * could dispatch a stale interrupt into the new program before its
       * r31 stack init, pushing a return address into GPU code — Hover
       * Strike's B-skip lockup.  A single-step-paused GPU (SINGLE_STEP, bit 3)
       * is likewise not sampling — GPUGO is set but the core is parked in a
       * coprocessor barrier — so drop the assert the same way; the source
       * re-edges once the 68K clears SINGLE_STEP and the core resumes. */
      if (!GPU_RUNNING || (gpu_control & 0x08))
         return;
      /* Diagnostic counters — see gpu.h */
      if (irqline == 0) gpu_irq0_count++;
      else if (irqline == 3) gpu_irq3_count++;

      gpu_control |= mask;			// Assert the interrupt latch
      GPUHandleIRQs();				// And handle the interrupt...
   }
}

void GPUInit(void)
{
   build_branch_condition_table();

   GPUReset();
}

void GPUDone(void)
{
   /* Release the branch-condition LUT so process-lifetime ASAN runs
    * don't report it as a leak.  Unconditional: free(NULL) is a
    * no-op, and a subsequent GPUInit() re-allocates cleanly because
    * build_branch_condition_table() early-outs on non-NULL pointer. */
   free(branch_condition_table);
   branch_condition_table = NULL;
}

/* Drop the sub-cycle bus-stall remainder when the RISC clock scale
 * (possibly) changed, so a new scale starts from a clean accumulator.
 * Mirrors M68KClockScaleReset() for m68kScaleAccum. */
void GPUClockScaleReset(void)
{
   gpu_stall_scale_accum = 0;
}


void GPUReset(void)
{
   unsigned i;

   gpuHazardSeenCount = 0;
   memset(gpu_hazard_places, 0, sizeof(gpu_hazard_places));
   gpu_hz_clear();
   gpuFlagsWritten = 0;

   GPUPipeTimingReset();
   /* Machine reset is the diagnostics' epoch (see their declaration). */
   gpu_pipe_stall_total = 0;
   gpu_pipe_ext_total   = 0;
   gpu_pipe_stall_score = 0;
   gpu_pipe_stall_raw   = 0;
   gpu_pipe_stall_port  = 0;
   gpu_pipe_stall_flags = 0;
   gpu_pipe_stall_extra = 0;
   gpu_pipe_stall_score_ext = 0;
   gpu_pipe_issue_total = 0;
   gpu_pipe_ticks_total = 0;
   gpu_pipe_stall_wall  = 0;
   gpu_pipe_stall_score_wall = 0;
   {
      unsigned k;
      for (k = 0; k < 64; k++)
      {
         gpu_pipe_raw_by_op[k]   = 0;
         gpu_pipe_score_by_op[k] = 0;
      }
   }
   gpu_load_wb_fixups   = 0;
   gpu_ldx_slot         = NULL;

   // GPU registers (directly visible)
   gpu_flags			  = 0x00000000;
   gpu_matrix_control    = 0x00000000;
   gpu_pointer_to_matrix = 0x00000000;
   gpu_data_organization = 0xFFFFFFFF;
   gpu_pc				  = 0x00F03000;
   gpu_irq0_count       = 0;
   gpu_irq3_count       = 0;
   gpuExecSliceBudget   = 0;
   gpuExecSliceRemaining = 0;
   gpu_control			  = 0x00002800;			// Correctly sets this as TOM Rev. 2
   gpu_hidata			  = 0x00000000;
   gpu_remain			  = 0x00000000;			// These two registers are RO/WO
   gpu_div_control		  = 0x00000000;

   // GPU internal register
   gpu_acc				  = 0x00000000;

   // Delay-slot IRQ hazard state (transient; reset for iOS static-state hygiene)
   gpu_ds_branch_target  = 0x00000000;
   gpu_in_delay_slot     = 0;
   gpu_ds_irq_dispatched = 0;
   gpuFlagsRetireDelay   = 0;
   gpuFlagsIRQPending    = 0;

   /* Scheduler-slice sync state.  Like the delay-slot hazard flags above this
    * is transient inside one JaguarExecuteNew() slice and is never live at a
    * savestate boundary, so it is deliberately not serialized. */
   gpuSliceBudget        = 0;
   gpuSliceSpent         = 0;
   gpuEventSpent         = 0;
   gpuSliceOpen          = 0;

   gpu_reg = gpu_reg_bank_0;
   gpu_alternate_reg = gpu_reg_bank_1;

   for(i=0; i<32; i++)
      gpu_reg[i] = gpu_alternate_reg[i] = 0x00000000;

   CLR_ZNC;
   memset(gpu_ram_8, 0xFF, 0x1000);
   gpu_in_exec = 0;
   //not needed	GPUInterruptPending = false;
   GPUResetStats();

   // Contents of local RAM are quasi-stable; we simulate this by randomizing RAM contents
   for(i=0; i<4096; i+=4)
      *((uint32_t *)(&gpu_ram_8[i])) = JaguarRand();
}

uint32_t GPUReadPC(void)
{
   return gpu_pc;
}

void GPUResetStats(void)
{
}

int GPUIsRunning(void)
{
   return GPU_RUNNING ? 1 : 0;
}

/* See risc_pipe_counters.h.  A plain copy of the diagnostic counters
 * above; the emulation never reads them. */
void GPUGetPipeCounters(struct RiscPipeCounters *out)
{
   if (!out)
      return;
   out->opcodes     = gpu_exec_opcode_count + gpu_exec_delay_slots;
   out->delay_slots = gpu_exec_delay_slots;
   out->issue       = gpu_pipe_issue_total;
   out->ticks       = gpu_pipe_ticks_total;
   out->stall_total = gpu_pipe_stall_total;
   out->stall_score = gpu_pipe_stall_score;
   out->stall_raw   = gpu_pipe_stall_raw;
   out->stall_port  = gpu_pipe_stall_port;
   out->stall_flags = gpu_pipe_stall_flags;
   out->stall_extra = gpu_pipe_stall_extra;
   out->ext         = gpu_pipe_ext_total;
   out->stall_wall  = gpu_pipe_stall_wall;
   out->stall_score_wall = gpu_pipe_stall_score_wall;
   out->raw_by_op   = gpu_pipe_raw_by_op;
   out->score_by_op = gpu_pipe_score_by_op;
}

/* See gpu.h: matches the assert-drop condition in GPUSetIRQLine (a
 * stopped or single-step-parked core samples no interrupt lines). */
int GPUCanCaptureIRQ(void)
{
   return (GPU_RUNNING && !(gpu_control & 0x08)) ? 1 : 0;
}

/* Is the Object Processor interrupt (IRQ3) enabled in G_FLAGS?  Used by
 * OPProcessList to decide whether a GPU object's inline release-wait can
 * ever be serviced — if the game never enabled IRQ3, waiting is futile. */
int GPUOPInterruptEnabled(void)
{
   return (gpu_flags & 0x80) ? 1 : 0;
}

void GPUDumpState(const char *tag)
{
   LOG_INF("[GPU %s] PC=%08X ctrl=%08X flags=%08X running=%d\n",
      tag ? tag : "", gpu_pc, gpu_control, gpu_flags, GPU_RUNNING ? 1 : 0);
}

/* Called by JaguarExecuteNew() before the 68000 runs, with the RISC cycle
 * count the GPU will be given for this slice.  See the comment on
 * gpuSliceBudget. */
void GPUBeginSlice(uint32_t riscCycles)
{
   gpuSliceBudget = (int32_t)riscCycles;
   gpuSliceSpent  = 0;
   gpuSliceOpen   = 1;
}

/* Called by JaguarExecuteNew() after the slice's own GPUExec(): GPU runs
 * from here to the next GPUBeginSlice() are inline runs from events. */
void GPUEndSlice(void)
{
   gpuSliceOpen  = 0;
   gpuEventSpent = 0;
}

/* RISC cycles of the current slice that the scheduler still owes the GPU. */
int32_t GPUSliceRemaining(void)
{
   int32_t left = gpuSliceBudget - gpuSliceSpent;
   return (left > 0 ? left : 0);
}

/* How far the GPU has got into the current slice, for a counter read
 * (HC, PIT) made by the GPU itself.  Negative when it is not running.
 * gpuExecSliceBudget/Remaining are the running GPUExec()'s budget and
 * what is left of it at the current instruction (see their comment). */
static double GPUCyclesToUs(int32_t ran)
{
   double tick = vjs.hardwareTypeNTSC ? RISC_CYCLE_IN_USEC : RISC_CYCLE_PAL_IN_USEC;
   /* Executed cycles are scaled cycles; wall time is unscaled. */
   return (double)ran * 100.0 / (double)riscClockScalePct * tick;
}

double GPUSliceElapsedUs(void)
{
   if (!gpu_in_exec)
      return -1.0;
   return GPUCyclesToUs(gpuSliceSpent
                        + (gpuExecSliceBudget - gpuExecSliceRemaining));
}

/* How far the GPU has got since the scheduler's slice ended, without what
 * runs in the slice spent: for a GPU run outside any scheduler slice (the
 * Object Processor's inline runs from a halfline event), where gpuSliceSpent
 * still holds a finished slice's 68K syncs.  The running GPUExec() call's
 * progress plus the earlier inline calls' (gpuEventSpent).  Negative when it
 * is not running. */
double GPURunElapsedUs(void)
{
   if (!gpu_in_exec)
      return -1.0;
   return GPUCyclesToUs(gpuEventSpent
                        + (gpuExecSliceBudget - gpuExecSliceRemaining));
}

/* Advance the GPU to the 68000's position inside the current slice.  Called
 * once per 68000 write access into GPU local RAM, BEFORE the write lands (see
 * M68KGPURAMSync in jaguar.c for why not after -- Myst, issue #756).
 *
 * It has to be once for the *whole* 68000 access, not each bus half: a 68000
 * MOVE.L reaches TOM as two word writes, and running the GPU between them let
 * it sample a half-written mailbox -- Pitfall's poll loop read $00F00000 and
 * jumped into the TOM register file during boot.  Our 68000 core executes an
 * instruction atomically, so the closest available approximation to real
 * concurrency is to advance the GPU once, ahead of the access, and never
 * between its halves. */
void GPUSyncToM68K(void)
{
   int32_t target, run;

   /* A halted or single-step-paused GPU is not executing; nothing to sync.
    * gpu_in_exec guards against re-entering the exec loop (the OP runs the
    * GPU inline from inside a halfline callback -- see op.c). */
   if (!GPU_RUNNING || (gpu_control & 0x08) || gpu_in_exec)
      return;

   /* GPU is clocked at twice the 68000 (JTRM clock hierarchy).  With
    * clock scales (issue #314) both sides run in their own scaled cycle
    * domain, so map through wall time: 68K cycles run are divided by the
    * M68K scale to get wall position, then multiplied by 2 and the RISC
    * scale to get the GPU's scaled position.  At 100/100 this is
    * (run * 200) / 100 == run * 2, an exact identity. */
   target = (int32_t)(((int64_t)m68k_cycles_run() * 2 * riscClockScalePct)
                      / m68kClockScalePct);
   if (target > gpuSliceBudget)
      target = gpuSliceBudget;

   run = target - gpuSliceSpent;
   if (run <= 0)
      return;

   /* Bracketed here, not around GPUExec's body: this measures the GPU time
    * a 68K bus access pulled in, which is the term that makes vj_m68k_slice
    * interpretable (perf_iface.h).  It NESTS inside vj_gpu_exec on purpose. */
   VJP_ENTER(VJP_GPU_SYNC);
   GPUExec(run);
   VJP_LEAVE(VJP_GPU_SYNC);
   /* Counted after the run so GPUSliceElapsedUs() sees where it began. */
   gpuSliceSpent += run;
}

/* ==================================================================
 * Cycle-exact idle-loop fast-forward   (issue #569, GPU port)
 * ==================================================================
 *
 * Port of the DSP idle-loop fast-forward (src/jerry/dsp.c -- read the
 * theorem/proof block there first; this comment only records what is
 * DIFFERENT on the GPU).  Motivation and loop shapes:
 * docs/perf-audit/mc3d-stall-attribution.md -- Missile Command 3D
 * parks the GPU in a 3-instruction semaphore poll at $F03134 for 66.8%
 * of all interpreted GPU instructions, jagniccc's $F03042 mailbox poll
 * and yarc's $F03192 self-jr are ~100% of their GPU samples.  Same
 * contract as the DSP: NOT an approximation -- registers, flags, PC,
 * cycles charged and gpu_exec_opcode_count all end up exactly where
 * the interpreter would have left them.
 *
 * ---- SAFETY THEOREM, GPU DELTAS (verified against this tree) --------
 *
 * (1) Nothing else in the machine executes inside one GPUExec() call.
 *     Same scheduler argument as the DSP: JaguarExecuteNew() runs the
 *     68K, then GPUExec, then DSPExec; events (OP halfline, timers,
 *     I2S) are dispatched by HandleNextEvent AFTER the exec calls
 *     return.  GPUSyncToM68K() is a different, EARLIER GPUExec call
 *     with its own budget (it runs from 68K writes into GPU local RAM,
 *     i.e. during the 68K's slice, never nested inside GPUExec).
 *     MC3D's poll on main-RAM $9704 exits via a 68K write that can
 *     therefore only land BETWEEN GPUExec calls: within one call the
 *     polled word is constant, the loop is a fixed point for the rest
 *     of the call's budget, and skipping to one-iteration-before-
 *     budget-end is exact.  The probe state is reset at every GPUExec
 *     entry, so a probe never spans two calls.
 *
 * (2) No GPU interrupt can be dispatched mid-call for an admitted
 *     body.  GPUExec's dispatches are the GPUHandleIRQs() call at slice
 *     ENTRY, before the exec loop, and the re-check a GPU-issued G_FLAGS
 *     store owes at its retire point (GPUFlagsRetire, #865: GPUExec's
 *     countdown or a taken jump/jr's redirect).  Only a store to G_FLAGS
 *     (or a G_CTRL write, which raises GPUINT0 from a delay slot) opens
 *     such a window; the only stores admitted (see STORES below) are
 *     long stores whose EA the S2 check proves lies in GPU local RAM,
 *     where GPUWriteLong is a plain SET32 with no side effect, and the
 *     taken `jr` that enters the probe has already retired any window
 *     open ahead of it (gpuFlagsRetireDelay == gpuFlagsIRQPending == 0
 *     on return from gpu_opcode_jr).  GPUSetIRQLine's other callers
 *     (tom.c timers, op.c, cdrom.c) all run from event callbacks, i.e.
 *     between slices per (1).  So the probe needs no retire-delay reset
 *     check at all.
 *
 * (3) The register banks cannot move.  gpu_reg / gpu_alternate_reg are
 *     repointed only by GPUUpdateRegisterBanks(), reachable from a host
 *     G_FLAGS write (not inside GPUExec), from retiring a GPU-issued
 *     G_FLAGS store (no G_FLAGS store is admitted, see (2)) or from
 *     GPUHandleIRQs (excluded by (2)).  The probe still records and
 *     re-checks the bank pointer, same belt-and-braces as the DSP.
 *
 * (4) GPU-side reads of the admitted EA classes are pure.  GPU local
 *     RAM ($F03000-$F03FFF, 4K -- not the DSP's 8K) is served straight
 *     out of gpu_ram_8 by GPUReadLong with no side effect.  Main DRAM
 *     below 2 MB takes JaguarReadLong's `addr < 0x800000` fast path
 *     (src/core/jaguar.c), whose only side effects are VJT_WATCH_RD
 *     (a hard gate below) and BlitMemoNoteRead (gated on
 *     blitMemoRecording, a hard gate below); busArbiter is charged
 *     there only for `who == OP`.  Register space ($F02000-$F020FF,
 *     the MMIO view of the banks) and G_CTRL space are NOT admitted:
 *     bank values change per iteration and the control decode has
 *     side effects.
 *
 * ---- ADMISSION / PROOF DELTAS ---------------------------------------
 *
 * Identical to the DSP (three head snapshots S0/S1/S2 driven by
 * ordinary interpreted iterations, elementwise-equal deltas across
 * both banks, identical flags at all three heads, measured -- never
 * recomputed -- cycle and opcode costs, nonzero-delta registers
 * touched only by addqt/subqt onto themselves, EA checks deferred to
 * S2) except for:
 *
 *   - THE EXECUTED-PATH IDENTITY IS opcost == idleBodyCount, NOT
 *     idleBodyCount + 1.  gpu_exec_opcode_count is a liveness counter
 *     incremented ONLY in GPUExec's main loop (see its declaration):
 *     the delay slot inlined by gpu_opcode_jump/jr does NOT increment
 *     it, unlike dsp_opcode_jump/jr.  One straight-line traversal of
 *     the decoded body therefore charges (idleBodyCount - 1) body
 *     instructions plus the loop-closing jr = idleBodyCount, with the
 *     delay slot uncounted.  The soundness argument survives: any
 *     OTHER route from one head arrival to the next executes the whole
 *     body and the (not-taken) jr, then at least one further main-loop
 *     -counted instruction to get back -- inlined delay slots are the
 *     only uncounted instructions and they cannot BE the route (the
 *     branch owning them is itself counted) -- so any compound period
 *     costs strictly more than idleBodyCount and exact equality admits
 *     the straight-line traversal and nothing else.  This is pinned by
 *     test/tools/gpu_idle_probe_falsify.
 *
 *   - Load EA rules follow the GPU's own opcode semantics
 *     (gpu_opcode_load* above), which differ from the DSP's in the
 *     masking: loadb/loadw take the pure containing-long local read
 *     only when the RAW address is inside local RAM (outside, they
 *     divert to JaguarReadByte/Word, unaudited -- rejected); load
 *     masks ~3 unconditionally; the indexed and ri forms do NOT mask
 *     the base -- they test the RAW effective address for the local
 *     range and mask only in that branch, so the admission check here
 *     classifies the raw EA exactly as the opcode will.
 *
 *   - Delay-slot IRQ hazard (gpu_ds_irq_dispatched): the only stores an
 *     admitted body may contain are local-RAM long stores (STORES
 *     below), which cannot raise an interrupt, so its delay slot cannot
 *     dispatch one and the probe can never be reached with gpu_pc
 *     pointing at a vector from its own loop's delay slot.
 *
 *   - STORES (perf(gpu), issue #952).  Doom's frame-wait loop
 *     (`store r1,(r7) ; movei #$F03048,r2 ; load (r2),r1 ; or r1,r1 ;
 *     jr Z`) stores to a GPU-local flag on every pass, and a blanket
 *     "no stores" rule kept the skip from ever firing on it.  A store
 *     is admitted when ALL of the following hold, each one tested
 *     where noted:
 *       a. every register the store reads (address base, index, value)
 *          has per-iteration delta zero at the three head snapshots
 *          and is not a counter -- the generic rule in
 *          gpu_idle_check_body, which also forbids a counter feeding a
 *          store.  With the flags and the memory the body reads
 *          unchanged (c), the iteration is a pure function of a fixed
 *          head state, so the address AND the value stored are the
 *          same on every iteration.  (A register the body rewrites,
 *          such as the polled-flag register above, is fine: what
 *          matters is that its value at the head is the same on every
 *          pass, not that no instruction writes it.)
 *       b. the EA is long-aligned and inside GPU local RAM
 *          $F03000-$F03FFC (JTRM v8 p.36: "F03000 - F03FFF local RAM";
 *          registers sit at $F02000-$F021FF, the blitter at
 *          $F02200).  That is the branch in which every GPU store
 *          opcode reaches GPUWriteLong's plain SET32 of gpu_ram_8: no
 *          G_FLAGS / G_CTRL / G_DIVCTRL decode, no external bus, no
 *          bus-arbiter charge, no blitter/OP/DSP/TOM register.
 *          Alignment makes the written bytes exactly [ea, ea+3]
 *          independent of GPU_CORRECT_ALIGNMENT*.  storeb / storew
 *          (their local path writes a zero-extended long at an
 *          unmasked address) and storep (two longs) are not admitted.
 *       c. the written long is not a long any load in the body reads
 *          (no aliasing with the polled word or any table), and does
 *          not overlap [head, jr+3], the code that is being skipped.
 *     Skipping then needs NO store of its own: the probe's S0->S1 and
 *     S1->S2 iterations were interpreted, so the (identical) store has
 *     already landed twice, and nothing can write that long again
 *     before the next iteration that runs normally (the n-skipped
 *     iterations would rewrite the same bytes with the same value; see
 *     (1) for why no other agent runs inside this call).  Cycle and
 *     opcode accounting need no change: the store is a local-RAM
 *     access, costs gpu_opcode_cycles[] and nothing else (the idle
 *     skip is off whenever busArbiter or pipeline timing is on), and
 *     the per-iteration cost is MEASURED, not recomputed.
 *
 * Extrapolation, exit and savestate behavior are the DSP's: n =
 * (cycles / cost) - 1 iterations are applied as reg += n*delta,
 * cycles -= n*cost, gpu_exec_opcode_count += n*opcost (crash_detect's
 * gpu wedge predicate reads that counter), flags/PC already correct by
 * construction; the write that ends the wait lands between slices, the
 * next probe fails, interpretation resumes; no probe state survives a
 * slice, so savestates are untouched.
 */

/* Farthest back a taken jr can land, in bytes.  gpu_opcode_jr adds a
 * 5-bit signed WORD offset (-16..+15) to the address just past the jr,
 * so the head is at most 32 - 2 = 30 bytes before the jr.  This is the
 * architectural reach, not a tuning knob: it used to be 14 (7 words),
 * which cut off Doom's frame-wait loop (movei/moveq/store/movei/load/
 * or/jr, 20 bytes) before the probe ever saw it (#952). */
#define GPU_IDLE_MAX_JR_REACH	30
/* Longest body accepted, in 16-bit words: [head, jr) spans at most
 * GPU_IDLE_MAX_JR_REACH / 2 = 15 words, each at least one instruction. */
#define GPU_IDLE_MAX_BODY	15
/* Body instruction slots: <= 15 before the jr, plus the delay slot. */
#define GPU_IDLE_MAX_INSN	16
/* Per-slice reject memo: without it a loop that fails the fixed-point
 * test would be re-probed every three iterations for the whole slice. */
#define GPU_IDLE_MEMO		16

/* Effective addresses we will admit for a load: GPU local SRAM (the 4K
 * range GPUReadLong itself serves out of gpu_ram_8) or main DRAM below
 * the 2 MB aperture, where JaguarReadLong is a plain GET32 of
 * jaguarMainRAM.  Register space $F02000-$F020FF stays excluded. */
#define GPU_IDLE_EA_OK(ea) \
	(((ea) >= GPU_WORK_RAM_BASE && (ea) <= GPU_WORK_RAM_BASE + 0xFFF) \
	 || ((ea) < 0x200000))

#define GPU_IDLE_FETCH(a) \
	((uint16_t)(((uint16_t)gpu_ram_8[(a) - GPU_WORK_RAM_BASE] << 8) \
	            | (uint16_t)gpu_ram_8[(a) - GPU_WORK_RAM_BASE + 1]))

/* Option gate (libretro `virtualjaguar_risc_idle_skip`) lives in vjs. */
/* Diagnostics: counted only on the cold probe path, never per opcode. */
uint32_t gpu_idle_skip_fires   = 0;		/* successful extrapolations */
uint32_t gpu_idle_skip_rejects = 0;		/* candidate loops turned down */
uint32_t gpu_idle_skip_iters   = 0;		/* iterations actually skipped */
uint32_t gpu_idle_skip_opcodes = 0;		/* opcodes NOT interpreted -- the
										 * honest, host-independent measure:
										 * gpu_exec_opcode_count is advanced
										 * over a skip on purpose, so it does
										 * NOT show the saving. */

static int       idleProbeStage;		/* 0 = none, 1 = have S0, 2 = have S1 */
static uint32_t  idleProbeHead;
static uint32_t  idleProbeJr;
static uint32_t *idleProbeBank;			/* gpu_reg at S0 -- see theorem (3) */
static int32_t   idleProbeCyc0, idleProbeCyc1;
static uint32_t  idleProbeOpc0, idleProbeOpc1;
/* gpu_exec_delay_slots at S1.  Diagnostic only: a fast-forward advances
 * that counter by what the skipped iterations' delay slots would have
 * added, and nothing in the emulation reads it. */
static uint32_t  idleProbeDs1;
static uint32_t  idleProbeS0[64], idleProbeS1[64];
static uint64_t  idleProbeLdxFix;		/* gpu_load_wb_fixups at S0 */
static uint8_t   idleProbeFz0, idleProbeFn0, idleProbeFc0;
static uint8_t   idleProbeFz1, idleProbeFn1, idleProbeFc1;

static uint8_t   idleBodyIdx[GPU_IDLE_MAX_INSN];
static uint8_t   idleBodyP1[GPU_IDLE_MAX_INSN];
static uint8_t   idleBodyP2[GPU_IDLE_MAX_INSN];
static uint32_t  idleBodyImm[GPU_IDLE_MAX_INSN];
static int       idleBodyCount;

static uint32_t  idleMemoHead[GPU_IDLE_MEMO];
static uint32_t  idleMemoJr[GPU_IDLE_MEMO];
static int       idleMemoCount;
static int       idleMemoNext;

/* Opcode whitelist -- the DSP's list transposed to the GPU dispatch
 * table.  Indices 0-31 and 34-44/57-59 name the same operations on
 * both processors; the divergent slots are 32/33 (GPU sat8/sat16 vs
 * DSP subqmod/sat16s -- 33 is a pure RN->RN saturate on both and stays
 * admitted, 32 differs and stays out), 42 (GPU loadp reads AND writes
 * gpu_hidata, which the snapshot does not model -- rejected, where the
 * DSP's 42 was sat32s rejected for reading the accumulator), 48 (GPU
 * storep -- two longs, stays out) and 62/63 (GPU sat24/pack
 * -- pure, but left out to keep the whitelist to opcodes wait loops
 * actually use, same policy as the DSP's mirror/move_pc).  Both
 * branches (52/53) are deliberately absent: excluding every
 * PC-modifying opcode but the loop-closing jr itself is load-bearing
 * for the executed-path check. */
static int gpu_idle_op_admitted(uint32_t idx)
{
	switch (idx)
	{
	case  0: case  1: case  2: case  3:		/* add addc addq addqt */
	case  4: case  5: case  6: case  7:		/* sub subc subq subqt */
	case  8: case  9: case 10: case 11:		/* neg and or xor */
	case 12: case 13: case 14: case 15:		/* not btst bset bclr */
	case 22:								/* abs */
	case 24: case 25: case 27:				/* shlq shrq sharq */
	case 28: case 29:						/* ror rorq */
	case 30: case 31:						/* cmp cmpq */
	case 33:								/* sat16 */
	case 34: case 35: case 36: case 37:		/* move moveq moveta movefa */
	case 38:								/* movei */
	case 39: case 40: case 41:				/* loadb loadw load */
	case 43: case 44:						/* load_r14/15_indexed */
	case 47:								/* store (long) */
	case 49: case 50:						/* store_r14/15_indexed */
	case 57:								/* nop */
	case 58: case 59:						/* load_r14/15_ri */
	case 60: case 61:						/* store_r14/15_ri */
		return 1;
	default:
		return 0;
	}
}

/* Register operands of an admitted opcode, as indices into the 64-entry
 * snapshot (0..31 = gpu_reg_bank_0, 32..63 = gpu_reg_bank_1).  `cur` is
 * the base of the bank gpu_reg points at, `alt` the other one.  *dst is
 * -1 when the instruction writes no register. */
static int gpu_idle_operands(uint32_t idx, uint32_t p1, uint32_t p2,
                             int cur, int alt, int *src, int *nsrc, int *dst)
{
	*nsrc = 0;
	*dst  = -1;

	switch (idx)
	{
	case  0: case  1: case  4: case  5:		/* add addc sub subc */
	case  9: case 10: case 11:				/* and or xor */
	case 28:								/* ror  (RM = count) */
		src[(*nsrc)++] = cur + (int)p1;
		src[(*nsrc)++] = cur + (int)p2;
		*dst = cur + (int)p2;
		return 1;
	case 30:								/* cmp -- flags only */
		src[(*nsrc)++] = cur + (int)p1;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case  2: case  3: case  6: case  7:		/* addq addqt subq subqt */
	case  8: case 12: case 14: case 15:		/* neg not bset bclr */
	case 22: case 24: case 25: case 27:		/* abs shlq shrq sharq */
	case 29: case 33:						/* rorq sat16 */
		src[(*nsrc)++] = cur + (int)p2;
		*dst = cur + (int)p2;
		return 1;
	case 13: case 31:						/* btst cmpq -- flags only */
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 34:								/* move   RN = RM */
	case 39: case 40: case 41:				/* loadb loadw load: RM = base */
		src[(*nsrc)++] = cur + (int)p1;
		*dst = cur + (int)p2;
		return 1;
	case 35: case 38:						/* moveq / movei -- immediate */
		*dst = cur + (int)p2;
		return 1;
	case 36:								/* moveta  ALT_RN = RM */
		src[(*nsrc)++] = cur + (int)p1;
		*dst = alt + (int)p2;
		return 1;
	case 37:								/* movefa  RN = ALT_RM */
		src[(*nsrc)++] = alt + (int)p1;
		*dst = cur + (int)p2;
		return 1;
	case 43:								/* load_r14_indexed */
		src[(*nsrc)++] = cur + 14;
		*dst = cur + (int)p2;
		return 1;
	case 44:								/* load_r15_indexed */
		src[(*nsrc)++] = cur + 15;
		*dst = cur + (int)p2;
		return 1;
	case 58:								/* load_r14_ri */
		src[(*nsrc)++] = cur + 14;
		src[(*nsrc)++] = cur + (int)p1;
		*dst = cur + (int)p2;
		return 1;
	case 59:								/* load_r15_ri */
		src[(*nsrc)++] = cur + 15;
		src[(*nsrc)++] = cur + (int)p1;
		*dst = cur + (int)p2;
		return 1;
	case 47:								/* store RN,(RM) -- no register dest */
		src[(*nsrc)++] = cur + (int)p1;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 49:								/* store_r14_indexed */
		src[(*nsrc)++] = cur + 14;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 50:								/* store_r15_indexed */
		src[(*nsrc)++] = cur + 15;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 60:								/* store_r14_ri */
		src[(*nsrc)++] = cur + 14;
		src[(*nsrc)++] = cur + (int)p1;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 61:								/* store_r15_ri */
		src[(*nsrc)++] = cur + 15;
		src[(*nsrc)++] = cur + (int)p1;
		src[(*nsrc)++] = cur + (int)p2;
		return 1;
	case 57:								/* nop */
		return 1;
	default:
		return 0;
	}
}

static int gpu_idle_memo_hit(uint32_t head, uint32_t jr)
{
	int i;

	for (i = 0; i < idleMemoCount; i++)
		if (idleMemoHead[i] == head && idleMemoJr[i] == jr)
			return 1;
	return 0;
}

static void gpu_idle_memo_reject(uint32_t head, uint32_t jr)
{
	if (gpu_idle_memo_hit(head, jr))
		return;
	idleMemoHead[idleMemoNext] = head;
	idleMemoJr[idleMemoNext]   = jr;
	idleMemoNext = (idleMemoNext + 1) % GPU_IDLE_MEMO;
	if (idleMemoCount < GPU_IDLE_MEMO)
		idleMemoCount++;
	gpu_idle_skip_rejects++;
}

/* Register-independent decode of target..jr plus the delay slot. */
static int gpu_idle_decode(uint32_t head, uint32_t jrAddr)
{
	uint32_t pc = head;
	uint16_t op;
	uint32_t idx;
	int n = 0;

	idleBodyCount = 0;

	while (pc < jrAddr)
	{
		if (n >= GPU_IDLE_MAX_BODY)
			return 0;
		op  = GPU_IDLE_FETCH(pc);
		idx = (uint32_t)(op >> 10);
		if (!gpu_idle_op_admitted(idx))
			return 0;
		idleBodyIdx[n] = (uint8_t)idx;
		idleBodyP1[n]  = (uint8_t)((op >> 5) & 0x1F);
		idleBodyP2[n]  = (uint8_t)(op & 0x1F);
		idleBodyImm[n] = 0;
		if (idx == 38)						/* movei: opcode + LSW + MSW */
		{
			if (pc + 6 > jrAddr)			/* immediate would overrun the jr */
				return 0;
			idleBodyImm[n] = (uint32_t)GPU_IDLE_FETCH(pc + 2)
			               | ((uint32_t)GPU_IDLE_FETCH(pc + 4) << 16);
			pc += 6;
		}
		else
			pc += 2;
		n++;
	}

	if (pc != jrAddr)						/* decode fell out of step */
		return 0;

	/* The inlined delay slot at jr+2 runs on every iteration too.  A
	 * movei there would fetch its immediate from past the branch, so
	 * reject it rather than model it. */
	op  = GPU_IDLE_FETCH(jrAddr + 2);
	idx = (uint32_t)(op >> 10);
	if (idx == 38 || !gpu_idle_op_admitted(idx))
		return 0;
	idleBodyIdx[n] = (uint8_t)idx;
	idleBodyP1[n]  = (uint8_t)((op >> 5) & 0x1F);
	idleBodyP2[n]  = (uint8_t)(op & 0x1F);
	idleBodyImm[n] = 0;
	n++;

	idleBodyCount = n;
	return 1;
}

/* Register-dependent half of the admission rule, run at S2 where the
 * head state is provably steady.  Walks the body tracking each
 * register's known value so a load base written earlier in the same
 * body (`movei #addr,r2 ; load (r2),r1`) resolves to the address the
 * load will really use, not to whatever the head snapshot held. */
static int gpu_idle_check_body(const uint32_t *delta, int cur, int alt)
{
	uint32_t kval[64];
	uint8_t  kok[64];
	int src[3];
	int nsrc, dst, s, j, i;
	uint32_t idx, p1, p2, ea;
	uint32_t ldAddr[GPU_IDLE_MAX_INSN];		/* local-RAM longs the body reads */
	uint32_t stAddr[GPU_IDLE_MAX_INSN];		/* local-RAM longs the body writes */
	int nld = 0, nst = 0;

	for (i = 0; i < 32; i++)
	{
		kval[i]      = gpu_reg_bank_0[i];
		kval[32 + i] = gpu_reg_bank_1[i];
		kok[i]       = 1;
		kok[32 + i]  = 1;
	}

	for (j = 0; j < idleBodyCount; j++)
	{
		idx = idleBodyIdx[j];
		p1  = idleBodyP1[j];
		p2  = idleBodyP2[j];

		if (!gpu_idle_operands(idx, p1, p2, cur, alt, src, &nsrc, &dst))
			return 0;

		/* A register whose per-iteration delta is nonzero is a pure
		 * counter: it may only be read, and only be written, by an
		 * addqt/subqt targeting itself.  Those two are the only
		 * admitted opcodes that touch no flag, so this forbids a
		 * growing value from reaching a compare, a load address, a
		 * shift count or anything else. */
		for (s = 0; s < nsrc; s++)
			if (delta[src[s]] != 0
			    && !((idx == 3 || idx == 7) && src[s] == dst))
				return 0;
		if (dst >= 0 && delta[dst] != 0 && !(idx == 3 || idx == 7))
			return 0;

		/* Loads: the effective address must be provably plain RAM.
		 * The EA classification mirrors each gpu_opcode_* body above
		 * exactly -- see the admission-delta comment in the header
		 * block for why the masking differs from the DSP's. */
		switch (idx)
		{
		case 39:							/* loadb */
		case 40:							/* loadw */
			/* Pure containing-long local read only when the RAW
			 * address is inside GPU local RAM; anywhere else these
			 * divert to JaguarReadByte / JaguarReadWord, whose full
			 * TOM/JERRY decode is not audited here. */
			if (!kok[cur + (int)p1])
				return 0;
			ea = kval[cur + (int)p1];
			if (!(ea >= GPU_WORK_RAM_BASE && ea <= GPU_WORK_RAM_BASE + 0xFFF))
				return 0;
			break;
		case 41:							/* load -- masks ~3 always */
			if (!kok[cur + (int)p1])
				return 0;
			ea = kval[cur + (int)p1] & 0xFFFFFFFC;
			if (!GPU_IDLE_EA_OK(ea))
				return 0;
			break;
		case 43:							/* load_r14_indexed -- raw base */
			if (!kok[cur + 14])
				return 0;
			ea = kval[cur + 14] + (gpu_convert_zero[p1] << 2);
			if (!GPU_IDLE_EA_OK(ea))
				return 0;
			break;
		case 44:							/* load_r15_indexed */
			if (!kok[cur + 15])
				return 0;
			ea = kval[cur + 15] + (gpu_convert_zero[p1] << 2);
			if (!GPU_IDLE_EA_OK(ea))
				return 0;
			break;
		case 58:							/* load_r14_ri -- raw sum */
			if (!kok[cur + 14] || !kok[cur + (int)p1])
				return 0;
			ea = kval[cur + 14] + kval[cur + (int)p1];
			if (!GPU_IDLE_EA_OK(ea))
				return 0;
			break;
		case 59:							/* load_r15_ri */
			if (!kok[cur + 15] || !kok[cur + (int)p1])
				return 0;
			ea = kval[cur + 15] + kval[cur + (int)p1];
			if (!GPU_IDLE_EA_OK(ea))
				return 0;
			break;
		case 47:							/* store (long) */
		case 49: case 50:					/* store_r14/15_indexed */
		case 60: case 61:					/* store_r14/15_ri */
			/* Admitted store -- see the "STORES" paragraph of the
			 * header block.  The EA is rebuilt from the same raw
			 * operands the opcode uses; every source register has
			 * already passed the delta-zero test above (a counter
			 * may not feed a store), so the EA and the value are
			 * identical on every iteration.  Only GPU local RAM
			 * ($F03000-$F03FFF, JTRM v8 p.36) is accepted, long-
			 * aligned so the four bytes written are exactly
			 * [ea, ea+3] whatever GPU_CORRECT_ALIGNMENT does to the
			 * address, and so GPUWriteLong takes its plain SET32
			 * branch: no G_FLAGS / G_CTRL / G_DIVCTRL decode, no
			 * external bus, no interrupt, no register-bank switch. */
			if (idx == 47)
			{
				if (!kok[cur + (int)p1])
					return 0;
				ea = kval[cur + (int)p1];
			}
			else if (idx == 49)
			{
				if (!kok[cur + 14])
					return 0;
				ea = kval[cur + 14] + (gpu_convert_zero[p1] << 2);
			}
			else if (idx == 50)
			{
				if (!kok[cur + 15])
					return 0;
				ea = kval[cur + 15] + (gpu_convert_zero[p1] << 2);
			}
			else if (idx == 60)
			{
				if (!kok[cur + 14] || !kok[cur + (int)p1])
					return 0;
				ea = kval[cur + 14] + kval[cur + (int)p1];
			}
			else
			{
				if (!kok[cur + 15] || !kok[cur + (int)p1])
					return 0;
				ea = kval[cur + 15] + kval[cur + (int)p1];
			}
			if ((ea & 3) != 0
			    || ea < GPU_WORK_RAM_BASE || ea > GPU_WORK_RAM_BASE + 0xFFC)
				return 0;
			/* The body is fetched from this same SRAM: a store that
			 * lands on any byte of [head, jr+3] (body, immediates,
			 * delay slot) rewrites the code being skipped. */
			if (ea + 3 >= idleProbeHead && ea <= idleProbeJr + 3)
				return 0;
			stAddr[nst++] = ea;
			break;
		default:
			break;
		}

		/* Every load that reads GPU local RAM reads the whole long
		 * containing its EA (loadb/loadw/load and the indexed forms all
		 * mask, see gpu_opcode_load*).  Record it for the store-alias
		 * test below; loads from main DRAM cannot overlap local RAM. */
		if (idx == 39 || idx == 40 || idx == 41 || idx == 43 || idx == 44
		    || idx == 58 || idx == 59)
		{
			if (ea >= GPU_WORK_RAM_BASE && ea <= GPU_WORK_RAM_BASE + 0xFFF)
				ldAddr[nld++] = ea & 0xFFFFFFFC;
		}

		/* Propagate what we can still prove about the destination. */
		if (dst >= 0)
		{
			switch (idx)
			{
			case 38:						/* movei -- 32-bit immediate */
				kval[dst] = idleBodyImm[j];
				kok[dst]  = 1;
				break;
			case 35:						/* moveq -- RN = IMM_1 */
				kval[dst] = p1;
				kok[dst]  = 1;
				break;
			case 34: case 36: case 37:		/* move / moveta / movefa */
				kval[dst] = kval[src[0]];
				kok[dst]  = kok[src[0]];
				break;
			default:
				kok[dst] = 0;
				break;
			}
		}
	}

	/* No-alias rule: the loop only stays a fixed point if nothing it
	 * reads can be changed by what it writes.  Any store long that
	 * coincides with a local-RAM long some load in the body reads (the
	 * polled flag itself, a table entry, ...) is turned down; so is a
	 * load that precedes the store in program order, since the next
	 * iteration would see the new value. */
	for (s = 0; s < nst; s++)
		for (j = 0; j < nld; j++)
			if (stAddr[s] == ldAddr[j])
				return 0;

	return 1;
}

static void gpu_idle_snapshot(uint32_t *s)
{
	memcpy(s,      gpu_reg_bank_0, 32 * sizeof(uint32_t));
	memcpy(s + 32, gpu_reg_bank_1, 32 * sizeof(uint32_t));
}

/* Give up on an in-flight probe.  When the loop that displaced it is a
 * different one, memo the abandoned loop: otherwise two interleaved
 * loops could restart each other forever without either reaching S2. */
static void gpu_idle_probe_abandon(uint32_t head, uint32_t jr)
{
	if (idleProbeStage != 0
	    && (idleProbeHead != head || idleProbeJr != jr))
		gpu_idle_memo_reject(idleProbeHead, idleProbeJr);
	idleProbeStage = 0;
}

/* Called from GPUExec immediately after a taken backward/self `jr`, with
 * gpu_pc already at the loop head and the delay slot already executed.
 * Returns the (possibly advanced) cycle budget. */
static int32_t GPUIdleLoopProbe(int32_t cycles, uint32_t head, uint32_t jrAddr)
{
	uint32_t delta[64];
	int32_t  cost, n;
	uint32_t opcost, dscost;
	int      cur, alt, i;

	/* Whole body -- including the delay slot and its trailing byte --
	 * must sit in GPU local SRAM, so every fetch is a pure gpu_ram_8
	 * read (GPUExec's own fast path for this range). */
	if (head < GPU_WORK_RAM_BASE
	    || jrAddr + 3 > GPU_WORK_RAM_BASE + 0xFFF)
	{
		gpu_idle_probe_abandon(head, jrAddr);
		return cycles;
	}

	/* No retire-delay reset here, deliberately: only a G_FLAGS store
	 * opens a retire window, no G_FLAGS store is admitted (only
	 * local-RAM long stores are), and the taken jr that got us here
	 * retired any window ahead of it -- see theorem (2). */

	/* A different loop showed up mid-probe.  Only then -- calling this
	 * unconditionally would reset the probe of the loop we are actually
	 * in the middle of measuring, and nothing would ever reach S2. */
	if (idleProbeStage != 0
	    && (idleProbeHead != head || idleProbeJr != jrAddr))
		gpu_idle_probe_abandon(head, jrAddr);

	if (gpu_idle_memo_hit(head, jrAddr))
		return cycles;

	if (idleProbeStage == 0)
	{
		if (!gpu_idle_decode(head, jrAddr))
		{
			gpu_idle_memo_reject(head, jrAddr);
			return cycles;
		}
		gpu_idle_snapshot(idleProbeS0);
		idleProbeFz0   = gpu_flag_z;
		idleProbeFn0   = gpu_flag_n;
		idleProbeFc0   = gpu_flag_c;
		idleProbeCyc0  = cycles;
		idleProbeOpc0  = gpu_exec_opcode_count;
		idleProbeHead  = head;
		idleProbeJr    = jrAddr;
		idleProbeBank  = gpu_reg;
		idleProbeLdxFix = gpu_load_wb_fixups;
		idleProbeStage = 1;
		return cycles;
	}

	if (idleProbeStage == 1)
	{
		gpu_idle_snapshot(idleProbeS1);
		idleProbeFz1   = gpu_flag_z;
		idleProbeFn1   = gpu_flag_n;
		idleProbeFc1   = gpu_flag_c;
		idleProbeCyc1  = cycles;
		idleProbeOpc1  = gpu_exec_opcode_count;
		idleProbeDs1   = gpu_exec_delay_slots;
		idleProbeStage = 2;
		return cycles;
	}

	/* Stage 2: the live machine state is S2. */
	idleProbeStage = 0;

	/* Flags must have been identical at all THREE loop heads.  Comparing
	 * only S0 against S2 would admit a two-iteration oscillation whose
	 * third iteration behaves like neither probe. */
	if (idleProbeFz1 != idleProbeFz0 || idleProbeFn1 != idleProbeFn0
	    || idleProbeFc1 != idleProbeFc0
	    || gpu_flag_z != idleProbeFz0 || gpu_flag_n != idleProbeFn0
	    || gpu_flag_c != idleProbeFc0)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* Issue #811: gpu_idle_check_body models a load followed by an
	 * overwrite of its target in program order (the overwrite wins), but
	 * the interpreter now lets the external load data land last (JTRM
	 * Rev 8 p.136, TOM bug 13).  A loop in which that fired is not the
	 * loop the dataflow proof describes: reject it.  Cold path, once per
	 * probe -- nothing is added to the per-instruction loop. */
	if (gpu_load_wb_fixups != idleProbeLdxFix)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* Theorem (3): the bank pointers must not have moved. */
	if (gpu_reg != idleProbeBank)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* Cost and opcode count measured, never recomputed: the inlined
	 * delay slot is not charged by GPUExec's own `cycles -=`. */
	cost = idleProbeCyc0 - idleProbeCyc1;
	if (cost <= 0 || (idleProbeCyc1 - cycles) != cost)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}
	opcost = idleProbeOpc1 - idleProbeOpc0;
	if (opcost == 0 || (gpu_exec_opcode_count - idleProbeOpc1) != opcost)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* EXECUTED-PATH CHECK -- see the header block for the full argument
	 * and for why the GPU identity is idleBodyCount, NOT the DSP's
	 * idleBodyCount + 1: gpu_exec_opcode_count is incremented only in
	 * GPUExec's main loop, never for the delay slot gpu_opcode_jr/jump
	 * inline.  One straight-line traversal charges the (idleBodyCount-1)
	 * decoded body instructions plus the loop-closing jr; any other
	 * route from head back to head must additionally execute at least
	 * one more counted instruction, so exact equality admits the
	 * straight-line traversal and nothing else.  Without this, a
	 * compound period hiding an undecoded store behind a not-taken jr
	 * would pass every other check -- pinned by
	 * test/tools/gpu_idle_probe_falsify. */
	if (opcost != (uint32_t)idleBodyCount)
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* Per-iteration register delta must be constant across both probes. */
	for (i = 0; i < 32; i++)
	{
		delta[i]      = idleProbeS1[i] - idleProbeS0[i];
		delta[32 + i] = idleProbeS1[32 + i] - idleProbeS0[32 + i];
		if (gpu_reg_bank_0[i] - idleProbeS1[i] != delta[i])
		{
			gpu_idle_memo_reject(head, jrAddr);
			return cycles;
		}
		if (gpu_reg_bank_1[i] - idleProbeS1[32 + i] != delta[32 + i])
		{
			gpu_idle_memo_reject(head, jrAddr);
			return cycles;
		}
	}

	cur = (gpu_reg == gpu_reg_bank_0) ? 0 : 32;
	alt = 32 - cur;

	if (!gpu_idle_check_body(delta, cur, alt))
	{
		gpu_idle_memo_reject(head, jrAddr);
		return cycles;
	}

	/* Always leave one full iteration to execute normally. */
	n = (cycles / cost) - 1;
	if (n <= 0)
		return cycles;

	for (i = 0; i < 32; i++)
	{
		if (delta[i])
			gpu_reg_bank_0[i] += (uint32_t)n * delta[i];
		if (delta[32 + i])
			gpu_reg_bank_1[i] += (uint32_t)n * delta[32 + i];
	}
	cycles -= n * cost;
	gpu_exec_opcode_count += (uint32_t)n * opcost;
	/* Diagnostic only (GPUGetPipeCounters): the delay slots the skipped
	 * iterations would have run inline, measured over the S1..S2
	 * iteration like opcost.  gpu_exec_opcode_count's meaning (delay
	 * slots left out) is unchanged. */
	dscost = gpu_exec_delay_slots - idleProbeDs1;
	gpu_exec_delay_slots += (uint32_t)n * dscost;
#ifdef VJ_TRACE
	if (gpu_busy_armed)	/* cold path: once per fast-forward */
		gpu_busy_account(head, (uint32_t)(n * cost), (uint32_t)n * opcost);
#endif

	gpu_idle_skip_fires++;
	gpu_idle_skip_iters   += (uint32_t)n;
	gpu_idle_skip_opcodes += (uint32_t)n * opcost;

	return cycles;
}

/* Instruction trace (instr_trace.h): the 32-bit immediate the movei at
 * `pc` executed, for the row's disassembly.  Rn after the instruction is
 * not always that value: an external load's late write-back (issue #811,
 * see gpu_ldx_slot) can land on the same register.  A movei whose
 * immediate is in local RAM read it straight from gpu_ram_8 (its fast
 * path), so it is read back from there the same way; any other one went
 * through GPUReadWord, which may have side effects, so its slow path keeps
 * the value it read in gpu_movei_imm_slow.  Called only while tracing,
 * right after the movei ran. */
static uint32_t gpu_movei_imm_slow = 0;

static uint32_t GPUTraceMoveiImm(uint32_t pc)
{
   uint32_t a = pc + 2;

   if (a >= GPU_WORK_RAM_BASE && a <= GPU_WORK_RAM_BASE + 0x0FFC)
   {
      a -= GPU_WORK_RAM_BASE;
      return ((uint32_t)gpu_ram_8[a] << 8) | (uint32_t)gpu_ram_8[a + 1]
           | ((uint32_t)gpu_ram_8[a + 2] << 24) | ((uint32_t)gpu_ram_8[a + 3] << 16);
   }
   return gpu_movei_imm_slow;
}

// Main GPU execution core

void GPUExec(int32_t cycles)
{
   /* Slice-invariant settings, cached in locals for the exec loop (issue
    * #532).  Both are written ONLY by check_variables() in libretro.c --
    * never by emulation code -- so they cannot change while this loop runs.
    * executeOpcode() is an opaque call, so without these locals the compiler
    * must assume the call clobbers both globals and reloads them on every
    * emulated instruction (two `ldrb` of vjs.gpuPipelineTiming plus a
    * GOT-indirect reload of riscClockScalePct per opcode on arm64).
    *
    * Cached at slice ENTRY, not once at init: a mid-run option change goes
    * through check_variables() between retro_run() calls, so the next slice
    * picks the new value up.  Re-entrant runs (the OP executes the GPU
    * inline from a halfline callback, see op.c) re-read on each entry for
    * the same reason. */
   int      pipeTiming;
   int      hazOn;            /* virtualjaguar_hw_hazards, per slice */
   int      hzDivArmed = 0;   /* strict: a divide's quotient is still owed */
   uint32_t riscScale;
   int      idleSkipActive;
   int      gdbArmedSlice;
#ifdef VJ_TRACE
   int      busyArmedSlice;   /* gpu_busy_* census, cached like gdbArmedSlice */
#endif
   /* Issue #811 late load write-back, armed for exactly the next
    * instruction (see gpu_ldx_slot). */
   uint32_t *ldxArmed = NULL;
   uint32_t ldxVal = 0, ldxPc = 0;
   /* Instruction trace (instr_trace.h), cached like gdbArmedSlice: it
    * only changes at frame boundaries. */
   int      traceSlice;

   if (!GPU_RUNNING)
      return;

   /* Paused in single-step mode: a running GPU that has set G_CTRL
    * SINGLE_STEP (bit 3) does not free-run and does not service interrupts
    * until software clears SINGLE_STEP (or steps it via SINGLE_GO).  See the
    * barrier note in the exec loop below — this is the resting state of Iron
    * Soldier 2's match-load coprocessor handshake between 68K acknowledgements. */
   if (gpu_control & 0x08)
      return;

#ifdef GPU_SINGLE_STEPPING
   if (gpu_control & 0x18)
   {
      cycles = 1;
      gpu_control &= ~0x10;
   }
#endif
   /* After the two guards above, deliberately: a halted or single-stepped
    * GPU does no work, and counting those calls would dilute the average
    * with no-ops.  No return between here and VJP_LEAVE (perf_iface.h). */
   VJP_ENTER(VJP_GPU);

   GPUHandleIRQs();
   gpu_releaseTimeSlice_flag = 0;
   gpu_in_exec++;
   gpuExecSliceBudget = cycles;

   pipeTiming = vjs.gpuPipelineTiming ? 1 : 0;
   riscScale  = riscClockScalePct;
   hazOn      = (hwHazards != HAZARDS_OFF);
   /* Hazard history from before an off period or from the other mode is
    * stale (see gpuHzMode).  Once per slice, so it costs the default path
    * one compare. */
   if (gpuHzMode != (uint8_t)hwHazards)
   {
      gpu_hz_clear();
      gpuHzMode = (uint8_t)hwHazards;
   }

   /* Idle-loop fast-forward gates (issue #569, GPU port).  Same
    * suppression list as DSPExec's -- every entry adds per-instruction
    * state the affine extrapolation does not model, so any of them
    * turns the whole thing off; see the rationale on each item there.
    * The vjtrace/gdb checks are RUNTIME checks for the same reason as
    * the DSP's: the test ABI is built with -DVJ_TRACE, and a compile-
    * time gate would make every headless harness silently measure a
    * disabled feature.
    *
    * riscClockScalePct is deliberately NOT a gate (#378): the scaled
    * budget is handed out by JaguarExecuteNew, and the probe measures
    * cost/opcost from live `cycles` deltas, so everything it skips is
    * already in the scaled domain.  The one scale-dependent term in the
    * loop below is gpu_stall_scale_accum, which only moves when
    * gpu_bus_stall != 0, and that is structurally 0 in an admitted body:
    * GPU_EXT_ACCESS charges only under busArbiter.enabled, pipeline
    * stalls only under pipeTiming (both gated here), and
    * GPUChargeBusStall is reached only by a blitter-register access,
    * which GPU_IDLE_EA_OK (RAM / local SRAM only) never admits. */
   idleSkipActive = vjs.riscIdleSkip
                 && !blitMemoRecording
                 && !busArbiter.enabled
                 && !busTraceActive
                 && !vjs.gpuPipelineTiming
                 && !(gpu_control & 0x18);
#ifdef VJ_TRACE
   if (vjtrace_armed || vjtrace_nwatch)
      idleSkipActive = 0;
#endif
   /* The instruction trace records every instruction; the fast-forward
    * skips them (bit-exact, so turning it off changes nothing else). */
   traceSlice = instrTraceGPU;
   if (traceSlice)
      idleSkipActive = 0;
#if !defined(VJ_GDB_STUB_DISABLE_HOOKS) && !defined(VJ_GDB_STUB_DISABLE_IDLE_GATE)
   /* GDB stub (issue #652): a GPU breakpoint or pending step inside the
    * loop would be stepped clean over -- same reasoning as DSPExec. */
   if (gdbArmedGPU)
      idleSkipActive = 0;
#endif
   /* Probe + reject memo are re-derived from scratch every call, so
    * nothing here reaches a savestate and nothing survives a slice. */
   idleProbeStage = 0;
   idleMemoCount  = 0;
   idleMemoNext   = 0;

   /* Same reason as pipeTiming/riscScale above (issue #532): a hot
    * global read once per emulated instruction with executeOpcode()
    * opaque in between, so without a local the compiler reloads it
    * GOT-indirect every opcode.  Measured (issue #652): this alone
    * takes the GPU's share of the GDB hook cost to zero.  Only
    * GDBHalt() can change the arming inside a slice -- the GDB service
    * loop runs between retro_run() calls -- so refreshing after it is
    * sufficient. */
   gdbArmedSlice = gdbArmedGPU;
   gpu_ldx_slot  = NULL;
#ifdef VJ_TRACE
   busyArmedSlice = gpu_busy_armed;
#endif

   /* An armed late write-back runs one instruction past the budget so a
    * load/overwrite pair never straddles a slice (see gpu_ldx_slot); so
    * does a strict divide/move pair (#1309, see gpuHzPrevSlot), which
    * keeps that fix-up out of every savestate. */
   while ((cycles > 0 || ldxArmed || hzDivArmed) && GPU_RUNNING)
   {
      uint16_t opcode;
      uint32_t index;
      uint32_t pcThis;
#ifdef VJ_TRACE
      int32_t  busyCyc0 = cycles;
#endif
      gpuExecSliceRemaining = cycles;
#ifdef VJ_TRACE
      VJT_PCHIST_GPU(gpu_pc);
#endif
#ifndef VJ_GDB_STUB_DISABLE_HOOKS
      /* GDB stub (issue #652): one load of a hot global, one never-taken
       * branch when no GPU breakpoint/step is armed -- see
       * docs/gdb-stub-design.md "Breakpoint detection". GDBHalt() blocks
       * in place (does not unwind this loop) until the client continues,
       * steps, or disconnects. VJ_GDB_STUB_DISABLE_HOOKS exists only for
       * the Phase 2 A/B perf measurement -- see the comment in
       * src/core/jaguar.c's M68KInstructionHook(). */
      if (gdbArmedSlice && GDBCheckPC(GDB_TGT_GPU, gpu_pc))
      {
         GDBHalt(GDB_TGT_GPU, GDB_STOP_BREAKPOINT, gpu_pc);
         gdbArmedSlice = gdbArmedGPU;
      }
#endif

      pcThis = gpu_pc;

      if (gpu_pc >= GPU_WORK_RAM_BASE && gpu_pc < GPU_WORK_RAM_BASE + 0x1000)
      {
         uint32_t off = gpu_pc - GPU_WORK_RAM_BASE;
         opcode = ((uint16_t)gpu_ram_8[off] << 8) | (uint16_t)gpu_ram_8[off + 1];
      }
      else
         opcode = GPUReadWord(gpu_pc, GPU);
      index = opcode >> 10;
      gpu_instruction = opcode;	// Added for GPU #3...
      gpu_opcode_first_parameter  = (opcode >> 5) & 0x1F;
      gpu_opcode_second_parameter = opcode & 0x1F;

      //$E400 -> 1110 01 -> $39 -> 57
      gpu_pc += 2;
      gpu_bus_stall = 0;
      gpu_pipe_core_stall = 0;
      gpu_exec_opcode_count++;
      /* Pipeline model: stall for pending load results / RAW interlock
       * BEFORE the opcode runs (results are unchanged; only time is
       * charged, via the same gpu_bus_stall channel as DRAM costs). */
      if (pipeTiming)
         GPUPipeCheckUse(index);
      /* Hardware hazard checks (#1309): log only, except the strict
       * divide fix-up gpu_hz_post applies. */
      if (hazOn)
         gpu_hz_pre(pcThis, index);
#ifdef __GNUC__
      /* Direct-threaded dispatch (perf pass 2026-11): the handler runs as a
       * label inside this function, not through executeOpcode().  That call
       * was a call and a return per emulated instruction plus the spills
       * either side of it, and executeOpcode() could never be inlined here
       * because it holds label addresses and is recursive (jump/jr run their
       * delay slot through it -- they still do, see gpu_opcode_jump).  The
       * same GPU_OPCODE_LIST builds both tables, so the two copies of the
       * handlers always agree. */
      {
         static const void *const gpu_exec_dispatch[64] = {
#define GPU_X(name) &&gpu_exec_op_##name,
            GPU_OPCODE_LIST(GPU_X)
#undef GPU_X
         };
         goto *gpu_exec_dispatch[index];
#define GPU_X(name) gpu_exec_op_##name: gpu_opcode_##name(); goto gpu_exec_dispatched;
         GPU_OPCODE_LIST(GPU_X)
#undef GPU_X
      }
      gpu_exec_dispatched: ;
#else
      executeOpcode(index);
#endif
      if (hazOn)
      {
         gpu_hz_post(index);
         hzDivArmed = gpu_hz_div_owed();
      }
      /* Issue #811: the previous instruction was an external load and
       * this one overwrote its target -- the load data lands last. */
      if (ldxArmed)
      {
         if (pcThis == ldxPc
               && &gpu_reg[gpu_opcode_second_parameter] == ldxArmed)
         {
            *ldxArmed = ldxVal;
            gpu_load_wb_fixups++;
         }
         ldxArmed = NULL;
      }
      if (gpu_ldx_slot)
      {
         ldxArmed = GPULoadOverwritePeek(&ldxVal, &ldxPc);
         gpu_ldx_slot = NULL;
      }
      if (pipeTiming)
      {
         gpu_pipe_clock += (uint64_t)gpu_opcode_cycles[index] + gpu_bus_stall
                         + gpu_pipe_core_stall;
         /* Diagnostics (test ABI): what the RISC actually spent.
          * `issue` counts instructions, `ticks` counts ticks (the
          * instruction's own cost plus the stalls charged to it). */
         gpu_pipe_issue_total++;
         gpu_pipe_ticks_total += (uint64_t)gpu_opcode_cycles[index]
                               + gpu_bus_stall + gpu_pipe_core_stall;
         gpu_pipe_prev_dest =
            (gpu_pipe_flags[index] & 4) ? (uint8_t)gpu_opcode_second_parameter
                                        : (uint8_t)0xFF;
         gpu_pipe_prev_flags = gpu_pipe_sets_flags[index];
         /* DIV runs 16 background ticks (2 bits/tick); only USE of the
          * quotient blocks (R15). */
         if (index == 21)
         {
            gpu_reg_ready[gpu_opcode_second_parameter] =
               gpu_pipe_clock + GPU_PIPE_DIV_TICKS;
            gpu_reg_ready_ext[gpu_opcode_second_parameter] = 0;
         }
      }

      /* Bus stalls are wall time (sysclks); the slice budget is in the
       * GPU's scaled cycle domain.  Convert so a DRAM wait costs the
       * same wall time at any RISC clock scale (bus_arbiter.h contract):
       * at 2x the budget holds twice the cycles per wall second, so the
       * same stall must consume twice the cycles.  Stock scale takes
       * the identity -- bit-exact pre-#318 behavior. */
      /* gpu_pipe_core_stall is already in the GPU's own cycle domain
       * (see the domain note at its declaration): deduct it unscaled.
       * Only gpu_bus_stall -- wall-time memory latency -- goes through
       * the scale conversion. */
      {
         uint32_t stallCharged = gpu_bus_stall;
         if (riscScale != 100u && gpu_bus_stall != 0)
         {
            gpu_stall_scale_accum += gpu_bus_stall * riscScale;
            stallCharged = gpu_stall_scale_accum / 100u;
            gpu_stall_scale_accum %= 100u;
         }

         /* Instruction trace: one never-taken branch when off.  It is
          * given the stall as charged here, so its cycles match the
          * slice deduction at any clock scale. */
         if (traceSlice)
            instr_trace_record(ITRACE_CPU_GPU, pcThis, gpu_pc, opcode,
                               gpu_reg[opcode & 0x1F],
                               index == 38 ? GPUTraceMoveiImm(pcThis) : 0u,
                               (uint32_t)gpu_opcode_cycles[index],
                               gpu_bus_stall, stallCharged,
                               gpu_pipe_core_stall);

         cycles -= gpu_opcode_cycles[index] + (int32_t)stallCharged
                 + (int32_t)gpu_pipe_core_stall;
      }
      /* Hot-spot profiler (hotspot.h): one never-taken branch when off. */
      HOTSPOT_RISC_PC(HOTSPOT_GPU, pcThis, gpu_bus_stall + gpu_pipe_core_stall);

#ifdef VJ_TRACE
      if (busyArmedSlice)
         gpu_busy_account(pcThis, (uint32_t)(busyCyc0 - cycles), 1);
#endif

      /* Age out a G_FLAGS store once the instruction that was already
       * behind it in the pipeline has run (see GPUWriteLong, G_FLAGS
       * case).  Retiring commits the register-bank switch the store
       * selected and re-opens interrupt recognition.  Ahead of the idle
       * probe and the SINGLE_STEP break below, so neither can skip it. */
      if (gpuFlagsRetireDelay)
      {
         gpuFlagsRetireDelay--;
         if (gpuFlagsRetireDelay == 0)
            GPUFlagsRetire();
         /* An interrupt it vectored dropped the history: the move the
          * divide was waiting for is no longer next (#1309). */
         if (hzDivArmed)
            hzDivArmed = gpu_hz_div_owed();
      }

      /* Idle-loop fast-forward (issue #569, GPU port).  A taken `jr`
       * that landed on or behind its own address, at most 15 words back
       * (the jr's full reach), is the only candidate; the unsigned
       * difference rejects a not-taken jr (pc = pcThis + 2) and every
       * forward branch in one compare. */
      if (idleSkipActive && index == 53
          && (uint32_t)(pcThis - gpu_pc) <= GPU_IDLE_MAX_JR_REACH)
         cycles = GPUIdleLoopProbe(cycles, gpu_pc, pcThis);

      /* Single-step barrier (G_CTRL SINGLE_STEP, bit 3): a running RISC core
       * that has just set SINGLE_STEP has entered single-step mode and stops
       * free-running — it now advances only when software clears SINGLE_STEP
       * or writes SINGLE_GO.  Iron Soldier 2's match-load geometry coprocessor
       * job (GPU $F03024) uses this as a producer/consumer barrier: after
       * posting each object's result to a main-RAM mailbox it writes G_CTRL=9
       * (GPUGO|SINGLE_STEP) to pause, and the 68K consumer resumes it by
       * writing G_CTRL=$11 (GPUGO|SINGLE_GO, SINGLE_STEP clear) once it has
       * drained the result.  Without honoring SINGLE_STEP the GPU free-runs the
       * whole job to its self-halt before the 68K reads a single result, then
       * the 68K re-kicks the parked GPU and both wedge (JTRM: bit 3 enables
       * single-step mode). */
      if (gpu_control & 0x08)
         break;
   }

   /* A strict divide still owed here (the loop left early: stopped,
    * single-step barrier) is dropped, so none outlives the slice. */
   if (hzDivArmed)
      gpu_hz_break();

   /* An inline run from an event: the next one's log stamps go on from
    * here (GPURunElapsedUs). */
   if (!gpuSliceOpen && gpu_in_exec == 1 && gpuExecSliceBudget > cycles)
      gpuEventSpent += gpuExecSliceBudget - cycles;

   gpu_in_exec--;

   VJP_LEAVE(VJP_GPU);
}

INLINE static void executeOpcode(uint32_t index) {
#ifdef __GNUC__
	/* Computed-goto dispatch table -- one label per RISC opcode.
	 * GCC/Clang extension: &&label yields the address of a label;
	 * goto *ptr jumps through an arbitrary code address.  This
	 * eliminates the single indirect-branch bottleneck of switch
	 * dispatch and lets the branch predictor track each opcode
	 * independently. */
	static const void *gpu_dispatch[64] = {
#define GPU_X(name) &&gpu_op_##name,
		GPU_OPCODE_LIST(GPU_X)
#undef GPU_X
	};

	goto *gpu_dispatch[index];

#define GPU_X(name) gpu_op_##name: gpu_opcode_##name(); return;
	GPU_OPCODE_LIST(GPU_X)
#undef GPU_X
#else
	/* Switch fallback for MSVC and other non-GNU compilers */
	switch (index) {
	case 0:  gpu_opcode_add();             break;
	case 1:  gpu_opcode_addc();            break;
	case 2:  gpu_opcode_addq();            break;
	case 3:  gpu_opcode_addqt();           break;
	case 4:  gpu_opcode_sub();             break;
	case 5:  gpu_opcode_subc();            break;
	case 6:  gpu_opcode_subq();            break;
	case 7:  gpu_opcode_subqt();           break;
	case 8:  gpu_opcode_neg();             break;
	case 9:  gpu_opcode_and();             break;
	case 10: gpu_opcode_or();              break;
	case 11: gpu_opcode_xor();             break;
	case 12: gpu_opcode_not();             break;
	case 13: gpu_opcode_btst();            break;
	case 14: gpu_opcode_bset();            break;
	case 15: gpu_opcode_bclr();            break;
	case 16: gpu_opcode_mult();            break;
	case 17: gpu_opcode_imult();           break;
	case 18: gpu_opcode_imultn();          break;
	case 19: gpu_opcode_resmac();          break;
	case 20: gpu_opcode_imacn();           break;
	case 21: gpu_opcode_div();             break;
	case 22: gpu_opcode_abs();             break;
	case 23: gpu_opcode_sh();              break;
	case 24: gpu_opcode_shlq();            break;
	case 25: gpu_opcode_shrq();            break;
	case 26: gpu_opcode_sha();             break;
	case 27: gpu_opcode_sharq();           break;
	case 28: gpu_opcode_ror();             break;
	case 29: gpu_opcode_rorq();            break;
	case 30: gpu_opcode_cmp();             break;
	case 31: gpu_opcode_cmpq();            break;
	case 32: gpu_opcode_sat8();            break;
	case 33: gpu_opcode_sat16();           break;
	case 34: gpu_opcode_move();            break;
	case 35: gpu_opcode_moveq();           break;
	case 36: gpu_opcode_moveta();          break;
	case 37: gpu_opcode_movefa();          break;
	case 38: gpu_opcode_movei();           break;
	case 39: gpu_opcode_loadb();           break;
	case 40: gpu_opcode_loadw();           break;
	case 41: gpu_opcode_load();            break;
	case 42: gpu_opcode_loadp();           break;
	case 43: gpu_opcode_load_r14_indexed(); break;
	case 44: gpu_opcode_load_r15_indexed(); break;
	case 45: gpu_opcode_storeb();          break;
	case 46: gpu_opcode_storew();          break;
	case 47: gpu_opcode_store();           break;
	case 48: gpu_opcode_storep();          break;
	case 49: gpu_opcode_store_r14_indexed(); break;
	case 50: gpu_opcode_store_r15_indexed(); break;
	case 51: gpu_opcode_move_pc();         break;
	case 52: gpu_opcode_jump();            break;
	case 53: gpu_opcode_jr();              break;
	case 54: gpu_opcode_mmult();           break;
	case 55: gpu_opcode_mtoi();            break;
	case 56: gpu_opcode_normi();           break;
	case 57: gpu_opcode_nop();             break;
	case 58: gpu_opcode_load_r14_ri();     break;
	case 59: gpu_opcode_load_r15_ri();     break;
	case 60: gpu_opcode_store_r14_ri();    break;
	case 61: gpu_opcode_store_r15_ri();    break;
	case 62: gpu_opcode_sat24();           break;
	case 63: gpu_opcode_pack();            break;
	default: break;
	}
#endif
}

// GPU opcodes

/*
   GPU opcodes use (offset punch--vertically below bad guy):
   add 18686
   addq 32621
   sub 7483
   subq 10252
   and 21229
   or 15003
   btst 1822
   bset 2072
   mult 141
   div 2392
   shlq 13449
   shrq 10297
   sharq 11104
   cmp 6775
   cmpq 5944
   move 31259
   moveq 4473
   movei 23277
   loadb 46
   loadw 4201
   load 28580
   load_r14_indexed 1183
   load_r15_indexed 1125
   storew 178
   store 10144
   store_r14_indexed 320
   store_r15_indexed 1
   move_pc 1742
   jump 24467
   jr 18090
   nop 41362
   */


/* A taken jump/jr's delay slot while the hot-spot profiler counts: the
 * interlock check and the slot itself, as the handlers below run them,
 * then the slot counted at its own PC with the stall ticks charged while
 * it ran (hotspot_risc_slot() takes them, and the issue ticks the
 * handler charges for it, off the branch).  Out of line, so the handlers
 * keep their shape with the profiler off. */
#if defined(__GNUC__) || defined(__clang__)
#define GPU_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER) && _MSC_VER >= 1400
#define GPU_NOINLINE __declspec(noinline)
#else
#define GPU_NOINLINE
#endif
static GPU_NOINLINE void gpu_delay_slot_counted(uint32_t ds_index)
{
   uint32_t ds_pc  = gpu_pc - 2;
   uint32_t stall0 = gpu_bus_stall + gpu_pipe_core_stall;

   if (vjs.gpuPipelineTiming)
      GPUPipeCheckUse(ds_index);
   executeOpcode(ds_index);
   hotspot_risc_slot(HOTSPOT_GPU, ds_pc,
                     gpu_bus_stall + gpu_pipe_core_stall - stall0,
                     vjs.gpuPipelineTiming ? gpu_opcode_cycles[ds_index] : 0u);
}

INLINE static void gpu_opcode_jump(void)
{
   /* normalize flags */
   /* KLUDGE: Used by BRANCH_CONDITION */
   uint32_t jaguar_flags = (gpu_flag_n << 2) | (gpu_flag_c << 1) | gpu_flag_z;

   if (BRANCH_CONDITION(IMM_2))
   {
      /* The target register is latched a pipeline stage before a
       * G_FLAGS store in the slot ahead of us can retire, so RM still
       * reads the bank that was live when that store issued -- the
       * switch is deferred until it retires.  See the G_FLAGS case in
       * GPUWriteLong. */
      uint32_t delayed_pc = RM;
      uint16_t ds_opcode;
      uint32_t ds_index;
      uint32_t ds_pc;
      /* The delay slot is the second instruction behind such a store,
       * past the retire window: commit the bank switch before it runs.
       * Interrupt recognition waits until after the redirect below --
       * JTRM v8 p.39: a jump is atomic with the instruction after it. */
      if (gpuFlagsRetireDelay)
      {
         gpuFlagsRetireDelay = 0;
         GPUUpdateRegisterBanks();
      }
      /* Inline delay-slot: fetch-decode-execute one instruction at current
       * PC before applying the branch target.  This replaces the old
       * recursive GPUExec(1) call, avoiding full function-call overhead,
       * redundant IRQ checks, and pipeline-state save/restore. */
      if (gpu_pc >= GPU_WORK_RAM_BASE && gpu_pc < GPU_WORK_RAM_BASE + 0x1000)
      {
         uint32_t off = gpu_pc - GPU_WORK_RAM_BASE;
         ds_opcode = ((uint16_t)gpu_ram_8[off] << 8) | (uint16_t)gpu_ram_8[off + 1];
      }
      else
         ds_opcode = GPUReadWord(gpu_pc, GPU);
      ds_index = ds_opcode >> 10;
      gpu_ds_opcode_count++;
      gpu_slot_check(ds_index);
      gpu_opcode_first_parameter  = (ds_opcode >> 5) & 0x1F;
      gpu_opcode_second_parameter = ds_opcode & 0x1F;
      ds_pc = gpu_pc;
      gpu_pc += 2;
      gpu_in_delay_slot = 1;
      gpu_ds_branch_target = delayed_pc;
      gpu_ds_irq_dispatched = 0;
      gpu_hz_slot_pre(ds_pc, ds_index);    /* hazard checks (#1309) */
      /* Hot-spot profiler (hotspot.h): the exec loop never sees the
       * slot, so it is counted here.  One never-taken branch when off. */
      if (hotspotActive)
         gpu_delay_slot_counted(ds_index);
      else
      {
         if (vjs.gpuPipelineTiming)
            GPUPipeCheckUse(ds_index);
         executeOpcode(ds_index);
      }
      gpu_hz_slot_post(ds_index, 52);   /* JUMP */
      gpu_exec_delay_slots++;
      if (vjs.gpuPipelineTiming)
      {
         /* The inlined delay slot is never charged by the outer exec
          * loop, and a taken JUMP costs ~2 dead refill ticks on top
          * (INS_EXEC.NET, R12).  Both only under the option so the
          * default path stays byte-identical. */
         gpu_pipe_core_stall += (uint32_t)gpu_opcode_cycles[ds_index] + 2u;
         gpu_pipe_stall_total += (uint64_t)gpu_opcode_cycles[ds_index] + 2u;
      }
      gpu_in_delay_slot = 0;
      /* If the delay-slot instruction dispatched an interrupt, gpu_pc is
       * the ISR vector and the branch target is on the ISR stack as the
       * return address -- do not clobber the vector. */
      if (!gpu_ds_irq_dispatched)
         gpu_pc = delayed_pc;
      /* AFTER the redirect, never before: a G_FLAGS store the delay slot
       * just issued (the canonical `jump (Rret); store Rflags,(G_FLAGS)`
       * ISR epilogue) retires as the pipeline refills from the target, so
       * the target sees the new bank; and the interrupt re-check it owes
       * -- or the one a store just ahead of this jump still owes -- now
       * pushes the target as the return address.  Dispatching before the
       * gpu_pc assignment would have it overwrite the vector. */
      gpu_flags_redirect();
   }
}


INLINE static void gpu_opcode_jr(void)
{
   uint32_t jaguar_flags = (gpu_flag_n << 2) | (gpu_flag_c << 1) | gpu_flag_z;

   if (BRANCH_CONDITION(IMM_2))
   {
      int32_t offset     = ((IMM_1 & 0x10) ? 0xFFFFFFF0 | IMM_1 : IMM_1);		/* Sign extend IMM_1 */
      int32_t delayed_pc = gpu_pc + (offset * 2);
      uint16_t ds_opcode;
      uint32_t ds_index;
      uint32_t ds_pc;
      /* Same retire-window commits as gpu_opcode_jump. */
      if (gpuFlagsRetireDelay)
      {
         gpuFlagsRetireDelay = 0;
         GPUUpdateRegisterBanks();
      }
      /* Inline delay-slot: fetch-decode-execute one instruction at current
       * PC before applying the branch target.  Same rationale as in
       * gpu_opcode_jump above. */
      if (gpu_pc >= GPU_WORK_RAM_BASE && gpu_pc < GPU_WORK_RAM_BASE + 0x1000)
      {
         uint32_t off = gpu_pc - GPU_WORK_RAM_BASE;
         ds_opcode = ((uint16_t)gpu_ram_8[off] << 8) | (uint16_t)gpu_ram_8[off + 1];
      }
      else
         ds_opcode = GPUReadWord(gpu_pc, GPU);
      ds_index = ds_opcode >> 10;
      gpu_ds_opcode_count++;
      gpu_slot_check(ds_index);
      gpu_opcode_first_parameter  = (ds_opcode >> 5) & 0x1F;
      gpu_opcode_second_parameter = ds_opcode & 0x1F;
      ds_pc = gpu_pc;
      gpu_pc += 2;
      gpu_in_delay_slot = 1;
      gpu_ds_branch_target = (uint32_t)delayed_pc;
      gpu_ds_irq_dispatched = 0;
      gpu_hz_slot_pre(ds_pc, ds_index);    /* hazard checks (#1309) */
      /* Hot-spot profiler (hotspot.h): the exec loop never sees the
       * slot, so it is counted here.  One never-taken branch when off. */
      if (hotspotActive)
         gpu_delay_slot_counted(ds_index);
      else
      {
         if (vjs.gpuPipelineTiming)
            GPUPipeCheckUse(ds_index);
         executeOpcode(ds_index);
      }
      gpu_hz_slot_post(ds_index, 53);   /* JR */
      gpu_exec_delay_slots++;
      if (vjs.gpuPipelineTiming)
      {
         /* Delay-slot charge + taken-JR refill (~3 dead ticks, R13):
          * the JR target is computed a tick later than JUMP's. */
         gpu_pipe_core_stall += (uint32_t)gpu_opcode_cycles[ds_index] + 3u;
         gpu_pipe_stall_total += (uint64_t)gpu_opcode_cycles[ds_index] + 3u;
      }
      gpu_in_delay_slot = 0;
      /* See gpu_opcode_jump: don't clobber a vector jump dispatched by
       * the delay-slot instruction. */
      if (!gpu_ds_irq_dispatched)
         gpu_pc = delayed_pc;
      /* Same post-redirect retire as gpu_opcode_jump. */
      gpu_flags_redirect();
   }
}


GPU_OP_HOT void gpu_opcode_add(void)
{
   uint32_t res = RN + RM;
   CLR_ZNC; SET_ZNC_ADD(RN, RM, res);
   RN = res;
}


GPU_OP_HOT void gpu_opcode_addc(void)
{
   uint64_t res = (uint64_t)RN + (uint64_t)RM + (uint64_t)gpu_flag_c;
   gpu_flag_c = (uint8_t)((res >> 32) & 0x01);
   RN = (uint32_t)(res & 0xFFFFFFFF);
   SET_ZN(RN);
}


GPU_OP_HOT void gpu_opcode_addq(void)
{
   uint32_t r1 = gpu_convert_zero[IMM_1];
   uint32_t res = RN + r1;
   CLR_ZNC; SET_ZNC_ADD(RN, r1, res);
   RN = res;
}


INLINE static void gpu_opcode_addqt(void)
{
   RN += gpu_convert_zero[IMM_1];
}


GPU_OP_HOT void gpu_opcode_sub(void)
{
   uint32_t res = RN - RM;
   SET_ZNC_SUB(RN, RM, res);
   RN = res;
}


GPU_OP_HOT void gpu_opcode_subc(void)
{
   // This is how the GPU ALU does it--Two's complement with inverted carry
   uint64_t res = (uint64_t)RN + (uint64_t)(RM ^ 0xFFFFFFFF) + (gpu_flag_c ^ 1);
   // Carry out of the result is inverted too
   gpu_flag_c = ((res >> 32) & 0x01) ^ 1;
   RN = (res & 0xFFFFFFFF);
   SET_ZN(RN);
}


GPU_OP_HOT void gpu_opcode_subq(void)
{
   uint32_t r1 = gpu_convert_zero[IMM_1];
   uint32_t res = RN - r1;
   SET_ZNC_SUB(RN, r1, res);
   RN = res;
}


INLINE static void gpu_opcode_subqt(void)
{
   RN -= gpu_convert_zero[IMM_1];
}


INLINE static void gpu_opcode_cmp(void)
{
   uint32_t res = RN - RM;
   SET_ZNC_SUB(RN, RM, res);
}


GPU_OP_HOT void gpu_opcode_cmpq(void)
{
   static int32_t sqtable[32] =
   { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,-16,-15,-14,-13,-12,-11,-10,-9,-8,-7,-6,-5,-4,-3,-2,-1 };
   uint32_t r1 = sqtable[IMM_1 & 0x1F]; // I like this better -> (INT8)(jaguar.op >> 2) >> 3;
   uint32_t res = RN - r1;
   SET_ZNC_SUB(RN, r1, res);
}


INLINE static void gpu_opcode_and(void)
{
   RN = RN & RM;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_or(void)
{
   RN = RN | RM;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_xor(void)
{
   RN = RN ^ RM;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_not(void)
{
   RN = ~RN;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_move_pc(void)
{
   // Should be previous PC--this might not always be previous instruction!
   // Then again, this will point right at the *current* instruction, i.e., MOVE PC,R!
   RN = gpu_pc - 2;
}


INLINE static void gpu_opcode_sat8(void)
{
   RN = ((int32_t)RN < 0 ? 0 : (RN > 0xFF ? 0xFF : RN));
   SET_ZN(RN);
}


INLINE static void gpu_opcode_sat16(void)
{
   RN = ((int32_t)RN < 0 ? 0 : (RN > 0xFFFF ? 0xFFFF : RN));
   SET_ZN(RN);
}

INLINE static void gpu_opcode_sat24(void)
{
   RN = ((int32_t)RN < 0 ? 0 : (RN > 0xFFFFFF ? 0xFFFFFF : RN));
   SET_ZN(RN);
}


GPU_OP_HOT void gpu_opcode_store_r14_indexed(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[14] + (gpu_convert_zero[IMM_1] << 2);

   GPU_PIPE_STORE(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      GPUWriteLong(address & 0xFFFFFFFC, RN, GPU);
   else
      GPUWriteLong(address, RN, GPU);
#else
   {
      uint32_t address = gpu_reg[14] + (gpu_convert_zero[IMM_1] << 2);
      GPU_PIPE_STORE(address);
      GPUWriteLong(address, RN, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_store_r15_indexed(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[15] + (gpu_convert_zero[IMM_1] << 2);

   GPU_PIPE_STORE(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      GPUWriteLong(address & 0xFFFFFFFC, RN, GPU);
   else
      GPUWriteLong(address, RN, GPU);
#else
   {
      uint32_t address = gpu_reg[15] + (gpu_convert_zero[IMM_1] << 2);
      GPU_PIPE_STORE(address);
      GPUWriteLong(address, RN, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_load_r14_ri(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[14] + RM;

   GPU_PIPE_LOAD(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      RN = GPUReadLong(address & 0xFFFFFFFC, GPU);
   else
      RN = GPUReadLong(address, GPU);
#else
   {
      uint32_t address = gpu_reg[14] + RM;
      GPU_PIPE_LOAD(address);
      RN = GPUReadLong(address, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_load_r15_ri(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[15] + RM;

   GPU_PIPE_LOAD(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      RN = GPUReadLong(address & 0xFFFFFFFC, GPU);
   else
      RN = GPUReadLong(address, GPU);
#else
   {
      uint32_t address = gpu_reg[15] + RM;
      GPU_PIPE_LOAD(address);
      RN = GPUReadLong(address, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_store_r14_ri(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[14] + RM;

   GPU_PIPE_STORE(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      GPUWriteLong(address & 0xFFFFFFFC, RN, GPU);
   else
      GPUWriteLong(address, RN, GPU);
#else
   {
      uint32_t address = gpu_reg[14] + RM;
      GPU_PIPE_STORE(address);
      GPUWriteLong(address, RN, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_store_r15_ri(void)
{
#ifdef GPU_CORRECT_ALIGNMENT_STORE
   uint32_t address = gpu_reg[15] + RM;

   GPU_PIPE_STORE(address);
   if (address >= 0xF03000 && address <= 0xF03FFF)
      GPUWriteLong(address & 0xFFFFFFFC, RN, GPU);
   else
      GPUWriteLong(address, RN, GPU);
#else
   {
      uint32_t address = gpu_reg[15] + RM;
      GPU_PIPE_STORE(address);
      GPUWriteLong(address, RN, GPU);
   }
#endif
}


INLINE static void gpu_opcode_nop(void)
{
}


INLINE static void gpu_opcode_pack(void)
{
   uint32_t val = RN;

   if (IMM_1 == 0)				// Pack
      RN = ((val >> 10) & 0x0000F000) | ((val >> 5) & 0x00000F00) | (val & 0x000000FF);
   else						// Unpack
      RN = ((val & 0x0000F000) << 10) | ((val & 0x00000F00) << 5) | (val & 0x000000FF);
}


GPU_OP_HOT void gpu_opcode_storeb(void)
{
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
      GPUWriteLong(RM, RN & 0xFF, GPU);
   else
   {
      GPU_PIPE_STORE(RM);
      JaguarWriteByte(RM, RN, GPU);
   }
}


GPU_OP_HOT void gpu_opcode_storew(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
      GPUWriteLong(RM & 0xFFFFFFFE, RN & 0xFFFF, GPU);
   else
   {
      GPU_PIPE_STORE(RM);
      JaguarWriteWord(RM, RN, GPU);
   }
#else
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
      GPUWriteLong(RM, RN & 0xFFFF, GPU);
   else
   {
      GPU_PIPE_STORE(RM);
      JaguarWriteWord(RM, RN, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_store(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
      GPUWriteLong(RM & 0xFFFFFFFC, RN, GPU);
   else
   {
      GPU_PIPE_STORE(RM);
      GPUWriteLong(RM, RN, GPU);
   }
#else
   GPU_PIPE_STORE(RM);
   GPUWriteLong(RM, RN, GPU);
#endif
}


/* STOREP moves a whole phrase, so the memory controller sees a phrase
 * address: bits 2-0 carry no meaning for a 64-bit transfer and hardware
 * rounds them away.  The Jaguar bus has no cycle that writes eight bytes
 * starting at an arbitrary byte offset, so an unaligned STOREP can never
 * smear the transfer forward into the following phrase.  The address was
 * already masked for GPU local RAM; external addresses were passed through
 * raw, which is the bug.
 *
 * Pitfall: The Mayan Adventure depends on this.  Its GPU code keeps a
 * two-longword mailbox at main RAM $0-$7 and reaches it with STOREP through a
 * register that sometimes holds $7 rather than $0 (the low bits are junk the
 * hardware discards).  Unmasked, that wrote longwords at $7 and $B; the
 * second landed on $C-$E and replaced the 68K address-error vector.  The game
 * installs a deliberate "ADDQ.L #8,A7 ; RTE" address-error recovery stub at
 * $400 and takes real address errors during play, so a few frames later it
 * vectored into garbage and the 68K never came back (issue #138).
 *
 * The same argument applies to the plain LONG stores (bits 1-0), which still
 * only mask GPU local RAM.  Masking those too is left alone deliberately: it
 * is not needed for #138 and it does perturb Ruiner Pinball and Super Burnout,
 * which needs its own before/after evidence rather than riding along here. */
GPU_OP_HOT void gpu_opcode_storep(void)
{
   /* One 64-bit phrase = one bus transaction (JTRM: "the memory
    * controller makes it all look 64 bits wide"), not two 32-bit ones. */
   GPU_PIPE_STORE(RM);
   GPUWriteLong((RM & 0xFFFFFFF8) + 0, gpu_hidata, GPU);
   GPUWriteLong((RM & 0xFFFFFFF8) + 4, RN, GPU);
}

GPU_OP_HOT void gpu_opcode_loadb(void)
{
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
   {
      /* JTRM (Technical Reference v8, "Load Byte"): "The destination
       * register will have the byte loaded into bits 0-7 ... This applies
       * to external memory only, internal memory will perform a 32-bit
       * read."  Internal RAM is one long per row; a byte load returns the
       * ENTIRE long containing the address -- no byte extraction at all.
       * Atari's own Cinepak decompressor (JTRM vol. 12) depends on this:
       * its CRY/RGB clamp tables in GPU local RAM store one entry per
       * 32-bit long (value in the low byte, upper bytes zero) and index
       * them with LOADB at arbitrary byte offsets.  The old code returned
       * `GPUReadLong(RM) & 0xFF` (= the byte at RM+3): every decoded FMV
       * frame came out as structured garbage (BrainDead 13 / Dragon's
       * Lair / Space Ace). */
      RN = GPUReadLong(RM & 0xFFFFFFFC, GPU);
   }
   else
   {
      GPU_PIPE_LOAD(RM);
      RN = JaguarReadByte(RM, GPU);
   }
}


GPU_OP_HOT void gpu_opcode_loadw(void)
{
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
   {
      /* Same JTRM rule as LOADB: word loads from internal RAM perform a
       * full 32-bit read of the long containing the address. */
      RN = GPUReadLong(RM & 0xFFFFFFFC, GPU);
   }
   else
   {
      GPU_PIPE_LOAD(RM);
      RN = JaguarReadWord(RM, GPU);
   }
}


// According to the docs, & "Do The Same", this address is long aligned...
// So let's try it:
// And it works!!! Need to fix all instances...
// Also, Power Drive Rally seems to contradict the idea that only LOADs in
// the $F03000-$F03FFF range are aligned...
// #warning "!!! Alignment issues, need to find definitive final word on this !!!"
/*
   Preliminary testing on real hardware seems to confirm that something strange goes on
   with unaligned reads in main memory. When the address is off by 1, the result is the
   same as the long address with the top byte replaced by something. So if the read is
   from $401, and $400 has 12 34 56 78, the value read will be $nn345678, where nn is a currently unknown vlaue.
   When the address is off by 2, the result would be $nnnn5678, where nnnn is unknown.
   When the address is off by 3, the result would be $nnnnnn78, where nnnnnn is unknown.
   It may be that the "unknown" values come from the prefetch queue, but not sure how
   to test that. They seem to be stable, though, which would indicate such a mechanism.
   Sometimes, however, the off by 2 case returns $12345678!
   */
GPU_OP_HOT void gpu_opcode_load(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   GPU_PIPE_LOAD(RM);
   RN = GPUReadLong(RM & 0xFFFFFFFC, GPU);
#else
   GPU_PIPE_LOAD(RM);
   RN = GPUReadLong(RM, GPU);
#endif
}


GPU_OP_HOT void gpu_opcode_loadp(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   if ((RM >= 0xF03000) && (RM <= 0xF03FFF))
   {
      gpu_hidata = GPUReadLong((RM & 0xFFFFFFF8) + 0, GPU);
      RN		   = GPUReadLong((RM & 0xFFFFFFF8) + 4, GPU);
   }
   else
   {
      /* One 64-bit phrase = one bus transaction, not two. */
      GPU_PIPE_LOAD(RM);
      gpu_hidata = GPUReadLong(RM + 0, GPU);
      RN		   = GPUReadLong(RM + 4, GPU);
   }
#else
   /* One 64-bit phrase = one bus transaction, not two. */
   GPU_PIPE_LOAD(RM);
   gpu_hidata = GPUReadLong(RM + 0, GPU);
   RN		   = GPUReadLong(RM + 4, GPU);
#endif
}


GPU_OP_HOT void gpu_opcode_load_r14_indexed(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[14] + (gpu_convert_zero[IMM_1] << 2);

   GPU_PIPE_LOAD(address);
   if ((address >= 0xF03000) && (address <= 0xF03FFF))
      RN = GPUReadLong(address & 0xFFFFFFFC, GPU);
   else
      RN = GPUReadLong(address, GPU);
#else
   {
      uint32_t address = gpu_reg[14] + (gpu_convert_zero[IMM_1] << 2);
      GPU_PIPE_LOAD(address);
      RN = GPUReadLong(address, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_load_r15_indexed(void)
{
#ifdef GPU_CORRECT_ALIGNMENT
   uint32_t address = gpu_reg[15] + (gpu_convert_zero[IMM_1] << 2);

   GPU_PIPE_LOAD(address);
   if ((address >= 0xF03000) && (address <= 0xF03FFF))
      RN = GPUReadLong(address & 0xFFFFFFFC, GPU);
   else
      RN = GPUReadLong(address, GPU);
#else
   {
      uint32_t address = gpu_reg[15] + (gpu_convert_zero[IMM_1] << 2);
      GPU_PIPE_LOAD(address);
      RN = GPUReadLong(address, GPU);
   }
#endif
}


GPU_OP_HOT void gpu_opcode_movei(void)
{
   // This instruction is followed by 32-bit value in LSW / MSW format...
   /* The immediate is almost always in local RAM, right behind the opcode
    * the exec loop just fetched from gpu_ram_8: read it the same way instead
    * of through two GPUReadWord calls (each a range-check chain and a call
    * the compiler cannot see through).  movei is the most frequent GPU
    * opcode in a 3D renderer (every constant, address and table base), and
    * those two calls were ~7% of a GPU-bound frame (perf pass 2026-11).
    * Both words must lie inside the 4 KB: an immediate straddling the end
    * of local RAM takes the general path, exactly as before.  The upper
    * bound is written without adding to gpu_pc, so a pc near 0xFFFFFFFF
    * (a wild jump) cannot wrap into the fast path and index outside
    * gpu_ram_8 (review of #1137). */
   if (gpu_pc >= GPU_WORK_RAM_BASE && gpu_pc <= GPU_WORK_RAM_BASE + 0x0FFC)
   {
      uint32_t off = gpu_pc - GPU_WORK_RAM_BASE;
      RN = ((uint32_t)gpu_ram_8[off] << 8) | (uint32_t)gpu_ram_8[off + 1]
         | ((uint32_t)gpu_ram_8[off + 2] << 24) | ((uint32_t)gpu_ram_8[off + 3] << 16);
   }
   else
   {
      /* Kept for the instruction trace (GPUTraceMoveiImm): this path is
       * the one it cannot read back without the reads' side effects. */
      gpu_movei_imm_slow = (uint32_t)GPUReadWord(gpu_pc, GPU)
                         | ((uint32_t)GPUReadWord(gpu_pc + 2, GPU) << 16);
      RN = gpu_movei_imm_slow;
   }
   gpu_pc += 4;
}


INLINE static void gpu_opcode_moveta(void)
{
   ALTERNATE_RN = RM;
}


INLINE static void gpu_opcode_movefa(void)
{
   RN = ALTERNATE_RM;
}


INLINE static void gpu_opcode_move(void)
{
   RN = RM;
}


INLINE static void gpu_opcode_moveq(void)
{
   RN = IMM_1;
}


INLINE static void gpu_opcode_resmac(void)
{
   RN = gpu_acc;
}


GPU_OP_HOT void gpu_opcode_imult(void)
{
   RN = (int16_t)RN * (int16_t)RM;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_mult(void)
{
   RN = (uint16_t)RM * (uint16_t)RN;
   SET_ZN(RN);
}


INLINE static void gpu_opcode_bclr(void)
{
   uint32_t res = RN & ~(1 << IMM_1);
   RN = res;
   SET_ZN(res);
}


INLINE static void gpu_opcode_btst(void)
{
   gpu_flag_z = (~RN >> IMM_1) & 1;
}


INLINE static void gpu_opcode_bset(void)
{
   uint32_t res = RN | (1 << IMM_1);
   RN = res;
   SET_ZN(res);
}


INLINE static void gpu_opcode_imacn(void)
{
   uint32_t res = (int16_t)RM * (int16_t)(RN);
   gpu_acc += res;
}


INLINE static void gpu_opcode_mtoi(void)
{
   uint32_t _RM = RM;
   uint32_t res = RN = (((int32_t)_RM >> 8) & 0xFF800000) | (_RM & 0x007FFFFF);
   SET_ZN(res);
}


/* NORMI: the right shift that normalises an unsigned integer "as an IEEE
 * 32-bit floating point value" (JTRM v8 p.52), i.e. that puts the top set
 * bit at bit 23, the hidden-bit position.  So the result is (index of the
 * top set bit) - 23: NORMI 1 = -23, NORMI $800000 = 0, NORMI $80000000 = 8.
 * The TOM netlist (ARITH.NET "normalisation integer generator") encodes
 * exactly that, and gives -32 for a zero source (normi[5] set because no
 * bit at 23 or above is set, normi[4..0] clear).
 *
 * The old code normalised to bit 22 and returned one too many everywhere
 * (0 for a zero source).  Club Drive indexes its four-entry screen-corner
 * clip table with (NORMI(outcode) << 3) & $1F, so every clip corner came
 * out rotated by one; a polygon that crossed two screen edges got the wrong
 * corner, the edge walker bailed on the non-monotonic result with its
 * return stack (r10) still borrowed as scratch, and the GPU jumped into
 * main RAM (#611). */
INLINE static void gpu_opcode_normi(void)
{
   uint32_t _RM = RM;
   uint32_t res = (uint32_t)-32;

   if (_RM)
   {
      res = (uint32_t)-23;
      while ((_RM >>= 1) != 0)
         res++;
   }
   RN = res;
   SET_ZN(res);
}

INLINE static void gpu_opcode_mmult(void)
{
   unsigned i;
   int count	= gpu_matrix_control & 0x0F;	// Matrix width
   uint32_t addr = 0xF03000 | (gpu_pointer_to_matrix & 0xFFC);		// In the GPU's RAM
   int64_t accum = 0;
   uint32_t res;

   /* Per JTRM ("Systolic Matrix Multiplies"), the packed vector operand
    * lives in the SECONDARY register bank (bank 1) — an absolute bank
    * reference, not "the bank not currently selected".  See the DSP's
    * dsp_opcode_mmult for the full story (Baldies clipped-music bug). */
   if (gpu_matrix_control & 0x10)				// Column stepping
   {
      for(i=0; i<count; i++)
      {
         int16_t a;
         int16_t b;
         if (i & 0x01)
            a = (int16_t)((gpu_reg_bank_1[IMM_1 + (i >> 1)] >> 16) & 0xFFFF);
         else
            a = (int16_t)(gpu_reg_bank_1[IMM_1 + (i >> 1)] & 0xFFFF);

         b = ((int16_t)GPUReadWord(addr + 2, GPU));
         accum += a * b;
         addr = 0xF03000 | ((addr + 4 * count) & 0xFFC);
      }
   }
   else										// Row stepping
   {
      for(i=0; i<count; i++)
      {
         int16_t a;
         int16_t b;
         if (i & 0x01)
            a = (int16_t)((gpu_reg_bank_1[IMM_1 + (i >> 1)] >> 16) & 0xFFFF);
         else
            a = (int16_t)(gpu_reg_bank_1[IMM_1 + (i >> 1)] & 0xFFFF);

         b = ((int16_t)GPUReadWord(addr + 2, GPU));
         accum += a * b;
         addr = 0xF03000 | ((addr + 4) & 0xFFC);
      }
   }
   /* SYSTOLIC.NET MACOUNT is the live ten-bit address counter,
    * not a temporary copy: later MMULTs continue where it stopped. */
   gpu_pointer_to_matrix = addr;
   RN = res = (int32_t)accum;
   // carry flag to do (out of the last add)
   SET_ZN(res);
}


GPU_OP_HOT void gpu_opcode_abs(void)
{
   gpu_flag_c = RN >> 31;
   if (RN == 0x80000000)
      //Is 0x80000000 a positive number? If so, then we need to set C to 0 as well!
      gpu_flag_n = 1, gpu_flag_z = 0;
   else
   {
      if (gpu_flag_c)
         RN = -RN;
      gpu_flag_n = 0; SET_FLAG_Z(RN);
   }
}


INLINE static void gpu_opcode_div(void)	// RN / RM
{
   /* 33-bit non-restoring divide, netlist-exact (risc_div.h): correct
    * for divisors above $80000000. */
   RN = risc_divide(RN, RM, gpu_div_control & 0x01, &gpu_remain);
}


GPU_OP_HOT void gpu_opcode_imultn(void)
{
   uint32_t res = (int32_t)((int16_t)RN * (int16_t)RM);
   gpu_acc = (int32_t)res;
   SET_FLAG_Z(res);
   SET_FLAG_N(res);
}


INLINE static void gpu_opcode_neg(void)
{
   uint32_t res = -RN;
   SET_ZNC_SUB(0, RN, res);
   RN = res;
}


INLINE static void gpu_opcode_shlq(void)
{
   int32_t r1 = 32 - IMM_1;
   uint32_t res = RN << r1;
   SET_ZN(res); gpu_flag_c = (RN >> 31) & 1;
   RN = res;
}


GPU_OP_HOT void gpu_opcode_shrq(void)
{
   int32_t r1 = gpu_convert_zero[IMM_1];
   uint32_t res = RN >> r1;
   SET_ZN(res); gpu_flag_c = RN & 1;
   RN = res;
}


INLINE static void gpu_opcode_ror(void)
{
   uint32_t r1 = RM & 0x1F;
   uint32_t res = (RN >> r1) | (RN << ((-r1) & 31));
   SET_ZN(res); gpu_flag_c = (RN >> 31) & 1;
   RN = res;
}


GPU_OP_HOT void gpu_opcode_rorq(void)
{
   /* gpu_convert_zero[0] returns 32 (rotate-by-0 means rotate-by-full-word
    * which is a no-op).  Masking to 0x1F maps 32 -> 0, preserving that
    * semantic and avoiding `RN >> 32` UB in the rotate idiom below. */
   uint32_t r1 = gpu_convert_zero[IMM_1 & 0x1F] & 0x1F;
   uint32_t r2 = RN;
   uint32_t res = (r2 >> r1) | (r2 << ((-r1) & 31));
   RN = res;
   SET_ZN(res); gpu_flag_c = (r2 >> 31) & 0x01;
}


GPU_OP_HOT void gpu_opcode_sha(void)
{
   uint32_t res;

   if ((int32_t)RM < 0)
   {
      res = ((int32_t)RM <= -32) ? 0 : (RN << -(int32_t)RM);
      gpu_flag_c = RN >> 31;
   }
   else
   {
      res = ((int32_t)RM >= 32) ? ((int32_t)RN >> 31) : ((int32_t)RN >> (int32_t)RM);
      gpu_flag_c = RN & 0x01;
   }
   RN = res;
   SET_ZN(res);
}


GPU_OP_HOT void gpu_opcode_sharq(void)
{
   uint32_t res = (int32_t)RN >> gpu_convert_zero[IMM_1];
   SET_ZN(res); gpu_flag_c = RN & 0x01;
   RN = res;
}


GPU_OP_HOT void gpu_opcode_sh(void)
{
   if (RM & 0x80000000)		// Shift left
   {
      gpu_flag_c = RN >> 31;
      RN = ((int32_t)RM <= -32 ? 0 : RN << -(int32_t)RM);
   }
   else						// Shift right
   {
      gpu_flag_c = RN & 0x01;
      RN = (RM >= 32 ? 0 : RN >> RM);
   }
   SET_ZN(RN);
}


/* Save state serialization for GPU */

#include "state.h"

size_t GPUStateSave(uint8_t *buf)
{
   uint8_t *start = buf;
   uint8_t active_bank;

   STATE_SAVE_BUF(buf, gpu_ram_8, sizeof(gpu_ram_8));
   STATE_SAVE_VAR(buf, gpu_pc);
   STATE_SAVE_VAR(buf, gpu_acc);
   STATE_SAVE_VAR(buf, gpu_remain);
   STATE_SAVE_VAR(buf, gpu_hidata);
   STATE_SAVE_VAR(buf, gpu_flags);
   STATE_SAVE_VAR(buf, gpu_matrix_control);
   STATE_SAVE_VAR(buf, gpu_pointer_to_matrix);
   STATE_SAVE_VAR(buf, gpu_data_organization);
   STATE_SAVE_VAR(buf, gpu_control);
   STATE_SAVE_VAR(buf, gpu_div_control);
   STATE_SAVE_VAR(buf, gpu_flag_z);
   STATE_SAVE_VAR(buf, gpu_flag_n);
   STATE_SAVE_VAR(buf, gpu_flag_c);
   STATE_SAVE_BUF(buf, gpu_reg_bank_0, sizeof(gpu_reg_bank_0));
   STATE_SAVE_BUF(buf, gpu_reg_bank_1, sizeof(gpu_reg_bank_1));

   /* Bit 0: the live bank.  Bits 1-2: an un-retired G_FLAGS store's
    * remaining delay (GPU_FLAGS_RETIRE_DELAY).  Bit 3: the interrupt
    * re-check that store owes (gpuFlagsIRQPending).  While a window is
    * outstanding the live bank is the PRE-store bank and the switch is
    * still owed, so a state captured between the store and the
    * instruction behind it must carry both or that instruction runs in the
    * wrong bank after a load (run-ahead / netplay, #400 class).  States
    * written before #865 hold 0 or 1 here, i.e. no window -- no layout
    * change (v17 extended in place, see state.h). */
   active_bank = (uint8_t)(((gpu_reg == gpu_reg_bank_0) ? 0 : 1)
                           | ((gpuFlagsRetireDelay & 3) << 1)
                           | ((gpuFlagsIRQPending & 1) << 3));
   STATE_SAVE_VAR(buf, active_bank);

   STATE_SAVE_VAR(buf, gpu_instruction);
   STATE_SAVE_VAR(buf, gpu_opcode_first_parameter);
   STATE_SAVE_VAR(buf, gpu_opcode_second_parameter);
   STATE_SAVE_VAR(buf, gpu_in_exec);
   STATE_SAVE_VAR(buf, gpu_releaseTimeSlice_flag);

   return (size_t)(buf - start);
}


size_t GPUStateLoad(const uint8_t *buf)
{
   const uint8_t *start = buf;
   uint8_t active_bank;

   STATE_LOAD_BUF(buf, gpu_ram_8, sizeof(gpu_ram_8));
   STATE_LOAD_VAR(buf, gpu_pc);
   STATE_LOAD_VAR(buf, gpu_acc);
   STATE_LOAD_VAR(buf, gpu_remain);
   STATE_LOAD_VAR(buf, gpu_hidata);
   STATE_LOAD_VAR(buf, gpu_flags);
   STATE_LOAD_VAR(buf, gpu_matrix_control);
   STATE_LOAD_VAR(buf, gpu_pointer_to_matrix);
   STATE_LOAD_VAR(buf, gpu_data_organization);
   STATE_LOAD_VAR(buf, gpu_control);
   STATE_LOAD_VAR(buf, gpu_div_control);
   STATE_LOAD_VAR(buf, gpu_flag_z);
   STATE_LOAD_VAR(buf, gpu_flag_n);
   STATE_LOAD_VAR(buf, gpu_flag_c);
   STATE_LOAD_BUF(buf, gpu_reg_bank_0, sizeof(gpu_reg_bank_0));
   STATE_LOAD_BUF(buf, gpu_reg_bank_1, sizeof(gpu_reg_bank_1));

   /* Restore register bank pointers */
   STATE_LOAD_VAR(buf, active_bank);
   if ((active_bank & 1) == 0)
   {
      gpu_reg = gpu_reg_bank_0;
      gpu_alternate_reg = gpu_reg_bank_1;
   }
   else
   {
      gpu_reg = gpu_reg_bank_1;
      gpu_alternate_reg = gpu_reg_bank_0;
   }
   /* An un-retired G_FLAGS store rides in bits 1-3 (see GPUStateSave). */
   gpuFlagsRetireDelay = (active_bank >> 1) & 3;
   if (gpuFlagsRetireDelay > GPU_FLAGS_RETIRE_DELAY)
      gpuFlagsRetireDelay = GPU_FLAGS_RETIRE_DELAY;
   gpuFlagsIRQPending = (gpuFlagsRetireDelay && (active_bank & 8)) ? 1 : 0;

   STATE_LOAD_VAR(buf, gpu_instruction);
   STATE_LOAD_VAR(buf, gpu_opcode_first_parameter);
   STATE_LOAD_VAR(buf, gpu_opcode_second_parameter);
   STATE_LOAD_VAR(buf, gpu_in_exec);
   STATE_LOAD_VAR(buf, gpu_releaseTimeSlice_flag);

   /* Hazard checks (#1309): not in the state, and nothing that changes
    * emulation is lost by that -- a strict divide/move pair never
    * straddles a slice, so no state is saved between the two (see
    * gpuHzPrevSlot); the rest only decides what is logged.  A loaded
    * state counts as having set G_FLAGS, so the stale-enables check does
    * not fire on it.  What the pipeline model still has pending came from
    * the run before the load and is not reported against the loaded
    * program (gpu_hz_forget). */
   gpu_hz_clear();
   gpu_hz_forget();
   gpuFlagsWritten = 1;

   return (size_t)(buf - start);
}
