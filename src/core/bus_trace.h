/*
 * bus_trace.h -- per-access bus trace and DRAM page observer, for homebrew
 * developers.  Companion of the bus profiler (bus_profile.h); see
 * docs/bus-profiler.md.
 *
 * Two jobs, both observation only:
 *
 *   1. The DRAM page observer.  Every 68000, GPU, DSP and Object Processor
 *      access is shown to bus_trace_access(), which follows ONE open 4 KB
 *      DRAM row for the whole bus and calls the access a row hit or a page
 *      miss.  The bus profiler's dram_row_hits / dram_page_misses come from
 *      here.  It charges nothing: the timing model keeps its own costs.
 *
 *   2. The bus trace.  From a start frame (and clock), or from the first
 *      time the GPU and the DSP touch DRAM within a few clocks of each
 *      other, it writes N accesses to a text file, one line each: master,
 *      read/write, address, data, size, the clocks the model charged, when
 *      the model has the access issued, started and done, and the page
 *      flag from the observer.
 *
 * Nothing here changes emulated state.  The hooks are one never-taken
 * branch each while both the trace and the profiler are off.
 *
 * Order: lines come in the order the emulator makes the accesses, which is
 * slice by slice (the 68000's slice, then the GPU's, then the DSP's for
 * the same stretch of time), not time order.  Sort on (frame, ready) for a
 * time line.  The page observer sees that same order, which is why its
 * hit/miss split is an approximation: see docs/bus-profiler.md.
 *
 * C89-clean.
 */
#ifndef VJ_BUS_TRACE_H
#define VJ_BUS_TRACE_H

#include <stdint.h>
#include "bus_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bus masters as the trace names them (68K GPU DSP OP BLT REF). */
enum BusTraceMaster
{
   BT_M68K = 0,
   BT_GPU,
   BT_DSP,
   BT_OP,
   BT_BLITTER,
   BT_REFRESH,
   BT_MASTER_COUNT
};

/* Kind of access: R, W, F (68000 instruction fetch), B (a blit), - . */
enum
{
   BT_READ = 0,
   BT_WRITE,
   BT_FETCH,
   BT_BLIT,
   BT_NONE
};

/* What a trace records and when it starts (bus_trace_parse_spec). */
struct BusTraceSpec
{
   uint32_t count;    /* accesses to write                               */
   uint32_t frame;    /* first frame: 1 = the first frame after turning on */
   uint32_t clk;      /* ...and system clocks into that frame              */
   uint32_t window;   /* 0, or wait for GPU+DSP DRAM within this many clks */
};

#define BUSTRACE_MAX_COUNT   10000000u
#define BUSTRACE_MAX_WINDOW  100000u
#define BUSTRACE_DEF_WINDOW  16u
#define BUSTRACE_PREROLL     256u      /* lines kept before a trigger  */

/* Non-zero while the trace hooks must call in: recording, or watching for
 * the start.  Written only by bus_trace.c. */
extern int busTraceActive;
/* Non-zero from configuration until the trace is written: frames are
 * counted.  Written only by bus_trace.c. */
extern int busTraceArmed;

/* Accesses are shown to the observer while the trace or the profiler is
 * on. */
#define BUSOBS_ON() (busTraceActive | busProfileActive)

/* System clocks since power-on at `master`'s place in the running slice.
 * The core installs one (jaguar.c); without it every time reads 0. */
typedef uint64_t (*bus_trace_clock_t)(int master);
void bus_trace_set_clock(bus_trace_clock_t fn);

typedef void (*bus_trace_log_t)(const char *line);

/* Parse "N[@[FRAME][+CLK][,gpudsp[:WINDOW]]]" (also "N@gpudsp[:W]").
 * Returns 1 and fills `out`, or 0 when the text is not a spec. */
int bus_trace_parse_spec(const char *text, struct BusTraceSpec *out);

/* Start, reconfigure or (spec NULL or "") stop the trace.  The file is
 * truncated and its header written when a new request starts; the same
 * request again changes nothing, also once the trace is written, so it is
 * safe from an option callback.  Returns 0 when the spec does not parse
 * or the file cannot be opened (said through `log_fn`).  A request that
 * failed is not kept: made again, it is tried again and returns 0 again
 * while it still fails, but its error is said only the first time. */
int bus_trace_configure(const char *spec, const char *path,
                        bus_trace_log_t log_fn);

/* Stop: close the file, marking it incomplete if it is. */
void bus_trace_shutdown(void);

/* 1 when paths `a` and `b` name the same file: the same text, or (on
 * hosts with POSIX stat) two names, links included, of one existing
 * file. */
int bus_trace_same_file(const char *a, const char *b);

/* 1 when `path` is the file the trace is writing or has written (the
 * request in force).  The profiler checks it before it truncates its own
 * file, and the trace checks the profiler's file the same way, so the two
 * never share one file. */
int bus_trace_owns_file(const char *path);

/* Out-of-line bodies behind the macros below. */
void bus_trace_begin_frame(void);
void bus_trace_access(int master, int rw, uint32_t addr, uint32_t data,
                      int size);
void bus_trace_note(int master, uint32_t charge_x100);
void bus_trace_note_pipe(int master, uint32_t start_off, uint32_t done_off);
/* `by`: the master whose B_CMD write started the blit (BT_GPU, BT_DSP;
 * anything else is the 68000), for the time the line carries. */
void bus_trace_blit(int by, uint32_t dst_base, uint32_t cmd, uint32_t clks);
void bus_trace_refresh(uint32_t cycles, uint32_t clks);

/* Forget the open DRAM row, so the next access counts as a miss.  The
 * profiler calls it when a new run starts while no trace records: the
 * row left by an earlier run is stale, as nothing followed the accesses
 * in between. */
void bus_trace_observer_reset(void);

/* For tests: access lines written so far, and the open DRAM row
 * (0xFFFFFFFF when none is known). */
uint32_t bus_trace_lines(void);
uint32_t bus_trace_open_row(void);

/* A frame starts to run (count frames, start a waiting trace).  Called
 * just before the machine runs the frame, so a trace configured during
 * content load starts with the first frame run, not with the boot. */
#define BUSTRACE_BEGIN_FRAME() \
   do { if (busTraceArmed) bus_trace_begin_frame(); } while (0)
/* What the model charged the access `master` makes next, in hundredths of
 * a system clock; notes add up until that access is recorded. */
#define BUSTRACE_NOTE(m, x100) \
   do { if (busTraceActive) bus_trace_note((m), (uint32_t)(x100)); } while (0)
/* A queued (pipeline-model) access: clocks from issue to bus start and to
 * done. */
#define BUSTRACE_NOTE_PIPE(m, s, d) \
   do { if (busTraceActive) bus_trace_note_pipe((m), (uint32_t)(s), (uint32_t)(d)); } while (0)
#define BUSTRACE_BLIT(by, dst, cmd, clks) \
   do { if (BUSOBS_ON()) bus_trace_blit((by), (dst), (cmd), (clks)); } while (0)
#define BUSTRACE_REFRESH(n, clks) \
   do { if (BUSOBS_ON()) bus_trace_refresh((n), (clks)); } while (0)

#ifdef __cplusplus
}
#endif

#endif /* VJ_BUS_TRACE_H */
