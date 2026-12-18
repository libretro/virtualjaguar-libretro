/*
 * risc_pipe_counters.h -- one read of a RISC core's diagnostic counters.
 *
 * The GPU and the DSP keep the same set of monotonic counters
 * (docs/risc-pipeline-counters.md).  GPUGetPipeCounters() and
 * DSPGetPipeCounters() copy them into this struct so code inside the core
 * (the performance adviser, src/core/perf_advisor.c) can read them in a
 * normal build, not only through the TEST_EXPORTS ABI.  A read changes
 * nothing.
 *
 * Epochs: every field is monotonic since the core's last machine reset
 * (GPUReset / DSPReset), except `opcodes`, a wrapping 32-bit liveness count
 * that only ever goes up.  Consumers take differences.
 *
 * C89-clean.
 */
#ifndef VJ_RISC_PIPE_COUNTERS_H
#define VJ_RISC_PIPE_COUNTERS_H

#include <stdint.h>

struct RiscPipeCounters
{
   /* Always counted. */
   uint32_t opcodes;        /* instructions executed (incl. delay slots and
                             * idle-loop fast-forwarded iterations); wraps */
   uint32_t delay_slots;    /* GPU: the part of `opcodes` that ran as an
                             * inline jump/jr delay slot.  With Pipeline
                             * Timing off the core charges these no cycle,
                             * so a tight jr loop can run more instructions
                             * than clocks.  An idle-loop fast-forward
                             * adds the delay slots of the iterations it
                             * skips.  DSP: 0 (its count holds its delay
                             * slots without splitting them out).
                             * Wraps. */
   /* Counted only while GPU/DSP Pipeline Timing is on. */
   uint64_t issue;          /* instructions issued by the main loop        */
   uint64_t ticks;          /* ticks consumed: issue + stalls              */
   uint64_t stall_total;    /* every stall tick, classified or not         */
   uint64_t stall_score;    /* scoreboard: waiting on a load/div result    */
   uint64_t stall_raw;      /* ALU result-use interlock                    */
   uint64_t stall_port;     /* write-back port conflict                    */
   uint64_t stall_flags;    /* flags interlock                             */
   uint64_t stall_extra;    /* movei / indexed load-store issue extras     */
   uint64_t ext;            /* external transfers through the gateway      */
   /* The part of the stalls above that is WALL time, in system clocks:
    * waits on the gateway and on pending external loads.  Memory does not
    * speed up with the RISC Clock Scale, so these are not RISC ticks and
    * must not be divided by the scale.  The rest of stall_total is
    * internal RISC time (ticks). */
   uint64_t stall_wall;       /* every wall-time stall                     */
   uint64_t stall_score_wall; /* of stall_score: waits on external loads   */
   /* Per opcode (0..63): which instruction paid a RAW / scoreboard stall.
    * Point into the core's own arrays; read only. */
   const uint64_t *raw_by_op;
   const uint64_t *score_by_op;
};

#endif /* VJ_RISC_PIPE_COUNTERS_H */
