/*
 * instr_trace.h -- per-instruction trace of the GPU and DSP, with the
 * "gap" each instruction paid (issue #1323).
 *
 * For every instruction a RISC executes inside the trace window it
 * records where it ran (frame, TOM halfline, the processor's own cycle
 * count), what it was (PC, opcode, disassembly, the value of its Rn
 * register afterwards), what it cost (cycles) and why it cost more than
 * its base issue time: the score-board, the ALU result-use interlock,
 * the register write-back port, the flags interlock, the fixed MOVEI /
 * indexed issue extras, external bus/memory, and the rest.
 *
 * It adds no timing model of its own.  The "why" is read off the
 * pipeline model's own stall counters (gpu_pipe_stall_* in gpu.c,
 * dsp_pipe_stall_* in dsp.c, docs/risc-pipeline-counters.md) as the
 * difference across each instruction, and the "how much" is the
 * per-instruction stall the exec loop already charges.  So the trace
 * always agrees with the timing the core ran, and with GPU/DSP Pipeline
 * Timing off it shows only DRAM Timing's memory charges (or none).
 *
 * Observation only: no emulated state depends on it and it is not in
 * savestates.  While a processor is recorded its idle-loop fast-forward
 * is off (that skips instructions, and is bit-exact, so the emulation is
 * unchanged).  With the trace off the GPU loop pays one never-taken
 * branch per instruction on a slice-cached local, and the DSP's default
 * loop pays nothing (DSPExec routes a traced slice to its armed loop).
 *
 * Output: CSV, one row per instruction, columns in
 * docs/instruction-trace.md.  Records go to a fixed-size buffer that is
 * formatted and written out when it fills and at the end of each frame,
 * so memory is bounded; the number of rows is capped too.  The rows are
 * written to PATH.part and renamed to PATH only once the file has been
 * written and closed without an error, so a file at PATH is always a
 * whole trace; one that stopped taking data is left at PATH.part.  A
 * PATH that exists and is not a plain file (/dev/null, a FIFO, a
 * symlink) is written in place instead and never removed or renamed,
 * unless instr_trace_set_plain_only() asks for a plain file only.
 *
 * C89-clean.
 */
#ifndef VJ_INSTR_TRACE_H
#define VJ_INSTR_TRACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum
{
   ITRACE_CPU_GPU = 0,
   ITRACE_CPU_DSP = 1,
   ITRACE_CPU_COUNT
};

#define ITRACE_MASK_GPU (1u << ITRACE_CPU_GPU)
#define ITRACE_MASK_DSP (1u << ITRACE_CPU_DSP)

/* Longest trace path the core takes, in bytes with the terminating NUL
 * (instr_trace_configure, VJ_INSTR_TRACE; vjbench checks it up front). */
#define ITRACE_PATH_MAX 1024

/* Appended to the path while the trace is being written. */
#define ITRACE_PART_SUFFIX ".part"

/* instr_trace_status() */
enum
{
   ITRACE_STATUS_NONE = 0,   /* no trace started since the module loaded */
   ITRACE_STATUS_RECORDING,  /* the file is open                          */
   ITRACE_STATUS_COMPLETE,   /* written, closed and renamed to its path   */
   ITRACE_STATUS_FAILED,     /* could not open, or a write, flush, close
                              * or the rename failed: no file at the path */
   ITRACE_STATUS_STOPPED     /* stopped before its window ended (option
                              * changed, game unloaded): the rows so far
                              * are at path.part (a special path: in
                              * place), no file at the path            */
};

/* Rows written before the trace stops by itself, when the caller gives
 * no cap.  About 100 bytes a row. */
#define ITRACE_DEFAULT_MAX_ROWS 1000000u

/* Nonzero while that processor is being recorded.  Read by the exec
 * loops once per slice; written only by instr_trace.c, at frame
 * boundaries. */
extern int instrTraceGPU;
extern int instrTraceDSP;

typedef void (*instr_trace_log_t)(const char *line);

/* Start, change or (cpu_mask == 0 or path empty) stop tracing.
 *   cpu_mask     ITRACE_MASK_GPU | ITRACE_MASK_DSP
 *   path         CSV file; removed when the trace (re)starts, written
 *                as path.part, renamed to path when complete (a path
 *                that is not a plain file is written in place)
 *   start_frame  first frame recorded, counted like instr_trace_frame()
 *                (the first retro_run after the last instr_trace_shutdown
 *                is frame 1); 0 = the next frame
 *   frames       frames recorded (>= 1)
 *   max_rows     row cap; 0 = ITRACE_DEFAULT_MAX_ROWS
 *   log_fn       receives the start/end/cap lines; NULL drops them
 * Calling again with the same settings changes nothing, so it is safe
 * from an option callback.  Returns 0 if the file cannot be opened. */
int instr_trace_configure(unsigned cpu_mask, const char *path,
                          uint32_t start_frame, uint32_t frames,
                          uint32_t max_rows, instr_trace_log_t log_fn);

/* Plain-file-only mode (vjbench), for the next instr_trace_configure().
 * With it on, a path that exists and is not a plain file (a link, a
 * device, a FIFO) is refused instead of written in place, so the path
 * itself is never opened: the rows go to a new PATH.part (created with
 * O_EXCL, which no link at that name can redirect) that is renamed over
 * PATH, and a link swapped in at PATH after the caller checked it is
 * replaced as a name, never written through.  Off by default; cleared by
 * instr_trace_shutdown(). */
void instr_trace_set_plain_only(int on);

/* Frame boundaries, around the emulation of one frame (retro_run). */
void instr_trace_frame_begin(void);
void instr_trace_frame_end(void);

/* The frame being run (0 before the first instr_trace_frame_begin). */
uint32_t instr_trace_frame(void);

/* Close the file and forget the configuration and the frame count. */
void instr_trace_shutdown(void);

/* One executed instruction (the exec loops' hook).
 *   pc, next_pc  its address and the PC after it (a taken branch: the
 *                target; its delay-slot instruction is folded into it)
 *   opcode       the instruction word
 *   rn           the field-2 register after it ran
 *   imm          movei only: the immediate it executed, which the
 *                disassembly shows (rn is not always it: an external
 *                load's late write-back can land on the same register);
 *                ignored for every other opcode
 *   base         its issue cycles without any stall
 *   bus          the model's wall-time stall in system clocks (external
 *                bus/memory, and a score-board wait on an external
 *                load's data)
 *   bus_charged  that stall as the exec loop charged it against the
 *                slice, in the processor's own cycles (equal to bus at
 *                the stock RISC clock scale; otherwise rescaled through
 *                the loop's fractional accumulator)
 *   core         stall charged in the processor's own cycles
 * Every cycle column of the row (cycles, wait, clock and the parts) is
 * in the processor's own cycles as charged: wait = bus_charged + core. */
void instr_trace_record(unsigned cpu, uint32_t pc, uint32_t next_pc,
                        uint16_t opcode, uint32_t rn, uint32_t imm,
                        uint32_t base, uint32_t bus, uint32_t bus_charged,
                        uint32_t core);

/* "gpu", "dsp", "both" -> mask; 0 for anything else. */
unsigned instr_trace_parse_cpu(const char *s);

/* "START:COUNT" or "COUNT" (START 0 = next frame); 1 when valid. */
int instr_trace_parse_window(const char *s, uint32_t *start,
                             uint32_t *count);

/* Since the trace last started: instructions recorded (buffered ones
 * included; what the row cap counts), rows the file is known to hold
 * (those of every flush that succeeded; none of a failed flush counts,
 * and none after it), and instructions not recorded because the cap was
 * hit -- a lower bound: only those of the exec slice that hit the cap
 * reach the hook (the loops stop calling it at their next slice).  For
 * tests and tools. */
uint64_t instr_trace_rows(void);
uint64_t instr_trace_rows_written(void);
uint64_t instr_trace_dropped(void);

/* ITRACE_STATUS_* of the last trace started.  Kept across
 * instr_trace_shutdown() (unloading the game), so a tool can ask after
 * the run; the next instr_trace_configure() that starts a trace resets
 * it. */
int instr_trace_status(void);

#ifdef __cplusplus
}
#endif

#endif /* VJ_INSTR_TRACE_H */
