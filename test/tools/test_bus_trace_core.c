/*
 * test_bus_trace_core.c -- the bus trace in the running core (#1311,
 * #1319 review).  test/test_bus_trace.c drives bus_trace.c alone with a
 * fake clock; this loads the core with a trace set up through the
 * environment (VJ_BUS_TRACE / VJ_BUS_TRACE_SPEC, as vjbench does) and
 * checks two things only the core can show:
 *
 *   1. load_records_nothing: retro_load_game() configures the trace
 *      before JaguarInit() and the 68000 reset.  None of that is frame 1:
 *      after the load nothing is recorded and the trace is not yet on;
 *      the first retro_run() turns it on.
 *   2. peek_unobserved: the renderer's shadow-only peek reads
 *      (JaguarRead{Byte,Word}Unobserved, used by op.c's hi-res scale
 *      peeks) add no trace line and leave the DRAM page observer's open
 *      row alone, while the same JaguarReadWord(..., OP) is recorded and
 *      moves the row.
 *
 * Usage: test_bus_trace_core <core> <rom> [--quiet]
 */
#define _DEFAULT_SOURCE 1   /* glibc: setenv and getpid under -std=c99 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include "../harness/harness.h"
#include "../../src/core/vjag_memory.h"   /* `who`: OP */

typedef uint32_t (*u32_void_fn)(void);
typedef uint16_t (*rd16_fn)(uint32_t, uint32_t);
typedef uint8_t (*rd8_fn)(uint32_t, uint32_t);

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    harness_result res[4];
    unsigned nres = 0;
    char path[256];
    int *active;
    u32_void_fn lines, open_row;
    rd16_fn rd16, rd16_quiet;
    rd8_fn rd8_quiet;
    uint32_t n0, row0, addr;
    int ok, all = 1;

    snprintf(path, sizeof(path), "/tmp/vj_bus_trace_core_%ld.txt",
             (long)getpid());
    setenv("VJ_BUS_TRACE", path, 1);
    setenv("VJ_BUS_TRACE_SPEC", "10000000", 1);

    cfg.frames = 1;
    if (!harness_init_from_args(&cfg, argc, argv))
        return 1;
    active     = (int *)harness_dlsym(&cfg, "busTraceActive");
    lines      = (u32_void_fn)harness_dlsym(&cfg, "bus_trace_lines");
    open_row   = (u32_void_fn)harness_dlsym(&cfg, "bus_trace_open_row");
    rd16       = (rd16_fn)harness_dlsym(&cfg, "JaguarReadWord");
    rd16_quiet = (rd16_fn)harness_dlsym(&cfg, "JaguarReadWordUnobserved");
    rd8_quiet  = (rd8_fn)harness_dlsym(&cfg, "JaguarReadByteUnobserved");
    if (!active || !lines || !open_row || !rd16 || !rd16_quiet || !rd8_quiet)
    {
        fprintf(stderr, "test_bus_trace_core: core lacks the test symbols\n");
        return 1;
    }
    if (!harness_load_rom(&cfg))
        return 1;

    /* 1. The load and the reset are not frame 1. */
    ok = *active == 0 && lines() == 0;
    res[nres].status = ok ? "PASS" : "FAIL";
    res[nres].name = "load_records_nothing";
    res[nres].detail = ok ? "no line and not recording until the first frame"
                          : "the load's or the reset's accesses were recorded";
    nres++;
    all &= ok;

    harness_step(&cfg);
    ok = *active == 1 && lines() > 0;
    res[nres].status = ok ? "PASS" : "FAIL";
    res[nres].name = "first_frame_records";
    res[nres].detail = ok ? "the first retro_run records"
                          : "the trace did not start with the first frame";
    nres++;
    all &= ok;

    /* 2. A row other than the open one, in main RAM. */
    row0 = open_row();
    addr = (((row0 == 0xFFFFFFFFu ? 0u : row0) + 7u) & 0x1FFu) << 12;
    n0 = lines();
    (void)rd16_quiet(addr, OP);
    (void)rd8_quiet(addr + 1u, OP);
    ok = lines() == n0 && open_row() == row0;
    (void)rd16(addr, OP);
    ok = ok && lines() == n0 + 1u && open_row() == (addr >> 12);
    res[nres].status = ok ? "PASS" : "FAIL";
    res[nres].name = "peek_unobserved";
    res[nres].detail = ok ? "peeks leave the trace and the open row alone; "
                            "the OP word read is recorded"
                          : "a peek was observed, or the OP read was not";
    nres++;
    all &= ok;

    harness_report(&cfg, res, nres);
    harness_shutdown(&cfg);
    remove(path);
    return all ? 0 : 1;
}
