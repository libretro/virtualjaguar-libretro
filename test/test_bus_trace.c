/* test_bus_trace.c -- unit test for the bus trace and the DRAM page
 * observer (src/core/bus_trace.c, #1311).
 *
 * Drives the trace hooks directly with a fake clock and checks: the spec
 * grammar; that nothing is recorded or counted while both the trace and
 * the profiler are off; the observer's row hits and page misses, and the
 * refresh and handover counters, as the profiler's frame sees them; that
 * a trace set up during the load starts with the first frame run; the
 * trace file's header, line format, start frame and clock, count and end
 * line; the GPU+DSP trigger and its pre-roll; and the file errors.
 *
 * Links bus_arbiter.c, bus_profile.c and bus_trace.c (like
 * test_bus_profile).
 */
#define _POSIX_C_SOURCE 200112L   /* symlink */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../src/core/bus_arbiter.h"
#include "../src/core/bus_profile.h"
#include "../src/core/bus_trace.h"

static int fails = 0;
static uint64_t now = 0;
static uint64_t gpu_ahead = 0;   /* the GPU's place past the 68000's */
static int trace_errors = 0;

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

static uint64_t fake_clock(int master)
{
    return master == BT_GPU ? now + gpu_ahead : now;
}

static char last_said[512];

static void count_errors(const char *line)
{
    strncpy(last_said, line, sizeof(last_said) - 1);
    last_said[sizeof(last_said) - 1] = '\0';
    if (strstr(line, "could not open") || strstr(line, "failed")
        || strstr(line, "not N["))
        trace_errors++;
}

static int spec_is(const char *text, uint32_t count, uint32_t frame,
                   uint32_t clk, uint32_t window)
{
    struct BusTraceSpec sp;

    if (!bus_trace_parse_spec(text, &sp))
        return 0;
    return sp.count == count && sp.frame == frame && sp.clk == clk
        && sp.window == window;
}

static int spec_bad(const char *text)
{
    struct BusTraceSpec sp;
    return !bus_trace_parse_spec(text, &sp);
}

/* Read the whole file; returns the number of bytes, 0 when unreadable. */
static size_t slurp(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    size_t n;

    if (!f)
        return 0;
    n = fread(buf, 1, cap - 1, f);
    buf[n] = '\0';
    fclose(f);
    return n;
}

/* Lines that are not # comments. */
static int access_lines(const char *text)
{
    int n = 0, at_start = 1;

    for (; *text; text++)
    {
        if (at_start && *text != '#')
            n++;
        at_start = *text == '\n';
    }
    return n;
}

int main(void)
{
    const struct BusProfFrame *f;
    const char *path = "test_bus_trace.tmp.txt";
    char buf[65536];
    uint32_t clks;
    int i;

    /* ---- spec grammar ---- */
    check(spec_is("100", 100, 1, 0, 0), "spec N: from frame 1");
    check(spec_is("5@30", 5, 30, 0, 0), "spec N@FRAME");
    check(spec_is("5@30+1000", 5, 30, 1000, 0), "spec N@FRAME+CLK");
    check(spec_is("5@+7", 5, 1, 7, 0), "spec N@+CLK: frame 1");
    check(spec_is("5@gpudsp", 5, 1, 0, BUSTRACE_DEF_WINDOW),
          "spec N@gpudsp: default window");
    check(spec_is("5@gpudsp:4", 5, 1, 0, 4), "spec N@gpudsp:W");
    check(spec_is("5@2+9,gpudsp:8", 5, 2, 9, 8), "spec N@FRAME+CLK,gpudsp:W");
    check(spec_bad("") && spec_bad("0") && spec_bad("x") && spec_bad("5@")
          && spec_bad("5@0") && spec_bad("5@1+") && spec_bad("5@gpu")
          && spec_bad("5@gpudsp:0") && spec_bad("5@1,gpudsp:100001")
          && spec_bad("10000001") && spec_bad("5 ") && spec_bad("-5")
          && spec_bad("5@1,") && spec_bad("1234567890"),
          "spec: malformed and out-of-range forms are refused");

    bus_arbiter_init();
    bus_arbiter_update_memcon(0x1861);
    bus_arbiter_update_memcon2(0x35CC);
    busArbiter.enabled = 1;
    busArbiter.contention_scale = 1;
    bus_trace_set_clock(fake_clock);

    /* ---- off: nothing observed, nothing counted ---- */
    check(busTraceActive == 0 && busTraceArmed == 0 && BUSOBS_ON() == 0,
          "off by default");
    if (BUSOBS_ON())
        bus_trace_access(BT_GPU, BT_READ, 0x1000, 0, 4);
    check(bus_trace_open_row() == 0xFFFFFFFFu,
          "off: the hooks' guard keeps the observer idle");

    /* ---- counters, as the profiler's frame sees them ---- */
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    check(BUSOBS_ON() != 0, "profiling turns the observer on");
    bus_trace_access(BT_GPU, BT_READ, 0x001000, 0, 4);   /* miss: no row  */
    bus_trace_access(BT_GPU, BT_READ, 0x001ffc, 0, 4);   /* hit           */
    bus_trace_access(BT_DSP, BT_WRITE, 0x002000, 0, 4);  /* miss          */
    bus_trace_access(BT_M68K, BT_READ, 0x202000, 0, 2);  /* unpopulated   */
    bus_trace_access(BT_DSP, BT_WRITE, 0x7ff000, 0, 4);  /* unpopulated   */
    check(bus_trace_open_row() == 2,
          "$200000-$7FFFFF is not DRAM: no row opened there");
    bus_trace_access(BT_M68K, BT_FETCH, 0x802000, 0, 2); /* ROM: no page  */
    bus_trace_access(BT_OP, BT_READ, 0x002004, 0, 4);    /* hit           */
    bus_trace_refresh(1, 6);                             /* closes the row */
    bus_trace_access(BT_OP, BT_READ, 0x002008, 0, 4);    /* miss          */
    bus_trace_blit(BT_M68K, 0x100000, 0, 50);            /* closes it too */
    bus_trace_access(BT_OP, BT_READ, 0x00200c, 0, 4);    /* miss          */
    clks = bus_arbiter_refresh_clocks(64u * 6u * 10u);   /* 10 refreshes  */
    bus_arbiter_set_measured(1);
    (void)bus_arbiter_charge_access(BM_GPU, 0x00080000); /* billed to 68K */
    (void)bus_arbiter_dsp_access(0x00080000, 1);         /* billed to 68K */
    (void)bus_arbiter_charge_access(BM_GPU, 0x00F03000); /* local: none   */
    bus_arbiter_set_measured(0);
    (void)bus_arbiter_charge_access(BM_GPU, 0x00080000); /* not billed    */
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL, "a frame closed");
    if (f)
    {
        check(f->ev[BUSPROF_EV_DRAM_ROW_HIT] == 2,
              "row hits: same 4 KB row, unpopulated space not counted, "
              "refresh and blit reopen");
        check(f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 4,
              "page misses: first access, row change, after refresh, after blit");
        check(clks > 0 && f->ev[BUSPROF_EV_REFRESH] == 10,
              "refresh cycles counted from the arbiter's batch");
        check(f->ev[BUSPROF_EV_M68K_HANDOVER] == 12,
              "handovers: 10 refreshes + 2 measured RISC DRAM accesses");
    }
    check(strcmp(bus_profile_event_name(BUSPROF_EV_DRAM_PAGE_MISS),
                 "dram_page_misses") == 0
          && bus_profile_event_name(BUSPROF_EV_COUNT) == NULL,
          "event names cover the enum and nothing past it");

    /* Off DRAM timing the counters read zero, like the rest of the
     * profile, but the observer still follows the row for the trace. */
    busArbiter.enabled = 0;
    bus_trace_access(BT_GPU, BT_READ, 0x003000, 0, 4);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 0
          && bus_trace_open_row() == 3,
          "DRAM Timing off: no counts, the row still followed");
    busArbiter.enabled = 1;
    bus_profile_shutdown();

    /* A new profile starts from no open row: the row left by the last
     * run is stale, as accesses were not followed in between (#1319
     * review). */
    check(bus_trace_open_row() == 3, "the last run left row 3 open");
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    bus_trace_access(BT_GPU, BT_READ, 0x003004, 0, 4);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 1
          && f->ev[BUSPROF_EV_DRAM_ROW_HIT] == 0,
          "a new profile's first DRAM access is a miss, also in the old row");
    /* The same request again keeps the run, and its row. */
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    bus_trace_access(BT_GPU, BT_READ, 0x003008, 0, 4);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->ev[BUSPROF_EV_DRAM_ROW_HIT] == 1
          && f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 0,
          "the same profile request again keeps the open row");
    /* A 68000 long two bytes before a 4 KB boundary: its second word
     * cycle opens the next row (#1319 review). */
    bus_trace_access(BT_M68K, BT_READ, 0x003ffe, 0, 4);  /* hit, then row 4 */
    bus_trace_access(BT_M68K, BT_READ, 0x004000, 0, 2);  /* hit: row 4 open  */
    bus_trace_access(BT_M68K, BT_WRITE, 0x004ffc, 0, 4); /* in one row: hit  */
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 1
          && f->ev[BUSPROF_EV_DRAM_ROW_HIT] == 3
          && bus_trace_open_row() == 4,
          "a long across a 4 KB boundary opens the next row");
    bus_profile_shutdown();

    /* ---- the trace file ---- */
    now = 1000;
    check(bus_trace_configure("3@2", path, count_errors) == 1
          && busTraceArmed == 1 && busTraceActive == 0,
          "configure 3@2: armed, not yet recording");
    BUSTRACE_BEGIN_FRAME();                                  /* frame 1 at 1000 */
    check(busTraceActive == 0, "frame 1 of 3@2 does not record");
    bus_trace_access(BT_GPU, BT_READ, 0x001000, 0x11111111, 4);  /* frame 1 */
    now = 5000;
    BUSTRACE_BEGIN_FRAME();                                  /* frame 2 at 5000 */
    check(busTraceActive == 1, "frame 2 starts recording");
    now = 5010;
    BUSTRACE_NOTE(BT_GPU, 500u);
    bus_trace_access(BT_GPU, BT_READ, 0x001004, 0x12345678, 4);
    now = 5020;
    BUSTRACE_NOTE(BT_M68K, 284u);
    bus_trace_access(BT_M68K, BT_WRITE, 0x001008, 0xbeef, 2);
    now = 5030;
    BUSTRACE_BLIT(BT_M68K, 0x00100000, 0x01800001u, 40);
    now = 5040;
    bus_trace_access(BT_DSP, BT_READ, 0x00100c, 0, 4);       /* past N */
    check(busTraceActive == 0 && bus_trace_lines() == 3,
          "the trace stops itself at the count");
    if (slurp(path, buf, sizeof(buf)))
    {
        check(strncmp(buf, "# Virtual Jaguar bus trace 1", 28) == 0
              && strstr(buf, "# spec 3@2: 3 accesses from frame 2") != NULL
              && strstr(buf, "# dram_timing enabled\n") != NULL
              && strstr(buf, "# seq frame ready master rw addr data size "
                             "charge start done page\n") != NULL,
              "header: version, spec, timing mode, columns");
        check(strstr(buf, "\n0 2 10 GPU R 001004 12345678 4 5.00 10 15 hit\n")
              != NULL, "GPU line: charge from the arbiter's note, same row as frame 1");
        check(strstr(buf, "\n1 2 20 68K W 001008 beef 2 2.84 20 31 hit\n")
              != NULL, "68K line: bus cycle plus wait, page hit");
        check(strstr(buf, "\n2 2 30 BLT B 100000 01800001 0 40.00 30 70 -\n")
              != NULL, "blit line: destination base, command, clocks");
        check(strstr(buf, "\n# end: 3 accesses, frames 2 to 2\n") != NULL,
              "end line names the count and the frames");
        check(access_lines(buf) == 3, "exactly N access lines");
    }
    else
        check(0, "the trace file was written");

    /* The same request again (every option change makes one) keeps the
     * finished file instead of starting over. */
    check(bus_trace_configure("3@2", path, count_errors) == 1
          && busTraceArmed == 0, "the same request again is a no-op");
    bus_trace_shutdown();

    /* ---- the load: nothing before the first frame (#1319 review) ----
     * The core configures the trace while content loads, before the
     * hardware reset and the boot: those accesses are not frame 1. */
    now = 500;
    check(bus_trace_configure("2", path, count_errors) == 1
          && busTraceArmed == 1 && busTraceActive == 0 && BUSOBS_ON() == 0,
          "configured during the load: armed, not recording, not observing");
    bus_trace_access(BT_M68K, BT_READ, 0x000000, 0x00004000, 4); /* reset SSP */
    bus_trace_access(BT_M68K, BT_READ, 0x000004, 0x00802000, 4); /* reset PC  */
    check(bus_trace_lines() == 0, "the reset's reads are not recorded");
    now = 900;
    BUSTRACE_BEGIN_FRAME();
    check(busTraceActive == 1, "the first frame run is frame 1, and records");
    now = 910;
    bus_trace_access(BT_GPU, BT_READ, 0x001000, 1, 4);
    now = 920;
    bus_trace_access(BT_GPU, BT_READ, 0x001004, 2, 4);       /* the 2nd: end */
    if (slurp(path, buf, sizeof(buf)))
        check(strstr(buf, "\n0 1 10 GPU R 001000 00000001 4 0.00 10 10 ")
              != NULL && access_lines(buf) == 2
              && strstr(buf, "\n# end: 2 accesses, frames 1 to 1\n") != NULL,
              "frame 1's clock starts when the frame does, not at the load");
    else
        check(0, "the load trace file was written");

    /* ---- start clock and the pipelined RISC note ---- */
    now = 0;
    bus_trace_configure("2@1+100", path, count_errors);
    check(busTraceActive == 0, "frame 1 waits for the frame to begin");
    BUSTRACE_BEGIN_FRAME();
    check(busTraceActive == 1, "frame 1 records from its start");
    now = 50;
    bus_trace_access(BT_GPU, BT_READ, 0x5000, 0, 4);         /* before +100 */
    now = 120;
    BUSTRACE_NOTE(BT_GPU, 1000u);
    BUSTRACE_NOTE_PIPE(BT_GPU, 3u, 14u);
    bus_trace_access(BT_GPU, BT_WRITE, 0x5004, 7, 4);
    now = 130;
    bus_trace_access(BT_GPU, BT_READ, 0x6000, 9, 1);
    if (slurp(path, buf, sizeof(buf)))
    {
        check(strstr(buf, "\n0 1 120 GPU W 005004 00000007 4 10.00 123 134 hit\n")
              != NULL,
              "+CLK skips earlier accesses; a pipeline note sets start/done");
        check(strstr(buf, "\n1 1 130 GPU R 006000 09 1 0.00 130 130 miss\n")
              != NULL, "a note is used once; bytes print as two digits");
    }
    else
        check(0, "the +CLK trace file was written");

    /* A long that crosses into the next row is one line, and a miss. */
    now = 0;
    bus_trace_configure("2", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    bus_trace_access(BT_M68K, BT_READ, 0x004000, 0x1234, 2);  /* row 4    */
    bus_trace_access(BT_M68K, BT_READ, 0x004ffe, 0xdeadbeef, 4);
    if (slurp(path, buf, sizeof(buf)))
        check(strstr(buf, "\n1 1 0 68K R 004ffe deadbeef 4 0.00 0 16 miss\n")
              != NULL && access_lines(buf) == 2
              && bus_trace_open_row() == 5,
              "a long across a row boundary: one line, page miss");
    else
        check(0, "the row-crossing trace file was written");

    /* A blit takes the time of the write that started it: the GPU's own
     * place in its slice, not the 68000's (#1319 review). */
    now = 0;
    bus_trace_configure("3@1", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    now = 200;
    gpu_ahead = 37;
    BUSTRACE_BLIT(BT_GPU, 0x00100000, 0x01800001u, 40);
    BUSTRACE_BLIT(BT_M68K, 0x00100000, 0x01800001u, 40);
    BUSTRACE_BLIT(BT_DSP, 0x00100000, 0x01800001u, 40);
    gpu_ahead = 0;
    if (slurp(path, buf, sizeof(buf)))
        check(strstr(buf, "\n0 1 237 BLT B 100000 01800001 0 40.00 237 277 -\n")
              != NULL
              && strstr(buf, "\n1 1 200 BLT B 100000 01800001 0 40.00 200 240 -\n")
              != NULL
              && strstr(buf, "\n2 1 200 BLT B ") != NULL,
              "a blit is stamped at its starter's time, shown as BLT");
    else
        check(0, "the blit-time trace file was written");

    /* An access in unpopulated space is not DRAM for the trigger. */
    now = 0;
    bus_trace_configure("1@gpudsp:10", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    now = 100;
    bus_trace_access(BT_GPU, BT_READ, 0x010000, 1, 4);
    bus_trace_access(BT_DSP, BT_WRITE, 0x300000, 2, 4);
    check(bus_trace_lines() == 0 && busTraceActive == 1,
          "a DSP write to $300000 does not trigger");
    bus_trace_shutdown();

    /* ---- the GPU+DSP trigger ---- */
    now = 0;
    bus_trace_configure("3@gpudsp:10", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    now = 100;
    bus_trace_access(BT_GPU, BT_READ, 0x010000, 1, 4);       /* GPU at 100 */
    now = 105;
    bus_trace_access(BT_M68K, BT_FETCH, 0x802000, 2, 2);
    now = 150;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 3, 4);       /* 50 apart   */
    now = 160;
    bus_trace_access(BT_DSP, BT_READ, 0xF1B000, 4, 4);       /* not DRAM   */
    now = 104;
    bus_trace_access(BT_DSP, BT_WRITE, 0x020004, 5, 4);      /* 4 apart    */
    now = 170;
    bus_trace_access(BT_OP, BT_READ, 0x030000, 6, 4);
    bus_trace_access(BT_OP, BT_READ, 0x030004, 7, 4);
    check(bus_trace_lines() == 3 && busTraceActive == 0,
          "after the trigger, N accesses from the triggering one");
    if (slurp(path, buf, sizeof(buf)))
    {
        check(strstr(buf, "# trigger: DSP 020004 and GPU DRAM 4 clks apart; "
                          "4 earlier accesses follow (negative seq)\n") != NULL,
              "the trigger line names the pair and the pre-roll");
        check(strstr(buf, "\n-4 1 100 GPU R 010000") != NULL
              && strstr(buf, "\n-1 1 160 DSP R f1b000") != NULL
              && strstr(buf, "\n0 1 104 DSP W 020004") != NULL
              && strstr(buf, "\n2 1 170 OP R 030004") != NULL,
              "pre-roll lines count up to -1, then 0 is the trigger");
        check(access_lines(buf) == 7, "4 pre-roll + 3 access lines");
    }
    else
        check(0, "the trigger trace file was written");

    /* Pre-roll from an earlier frame keeps that frame's times (#1319
     * review): ready counts from the start of the record's own frame. */
    now = 1000;
    bus_trace_configure("2@gpudsp:10", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    now = 1100;
    bus_trace_access(BT_GPU, BT_READ, 0x010000, 1, 4);       /* frame 1   */
    now = 2000;
    bus_trace_begin_frame();                                  /* frame 2   */
    now = 2100;
    bus_trace_access(BT_GPU, BT_READ, 0x011000, 2, 4);
    now = 2105;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 3, 4);       /* trigger   */
    bus_trace_access(BT_OP, BT_READ, 0x030000, 4, 4);
    check(bus_trace_lines() == 2 && busTraceActive == 0,
          "the cross-frame trigger trace ran");
    if (slurp(path, buf, sizeof(buf)))
    {
        check(strstr(buf, "\n-2 1 100 GPU R 010000 00000001 4 0.00 100 100 miss\n")
              != NULL,
              "a pre-roll line from an earlier frame counts from that frame");
        check(strstr(buf, "\n-1 2 100 GPU R 011000") != NULL
              && strstr(buf, "\n0 2 105 DSP R 020000") != NULL,
              "lines of the trigger's frame count from its start");
    }
    else
        check(0, "the cross-frame trigger trace file was written");

    /* The GPU's whole slice runs before the DSP's: its early accesses
     * must still be there when the DSP reaches the same time (#1319
     * review: 33 GPU accesses evicted the first of a 32-entry history). */
    now = 0;
    bus_trace_configure("1@gpudsp:10", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    for (i = 0; i < 33; i++)
    {
        now = 100u + 20u * (uint64_t)i;
        bus_trace_access(BT_GPU, BT_READ, 0x010000u + 4u * (uint32_t)i, 0, 4);
    }
    now = 101;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 9, 4);
    check(bus_trace_lines() == 1 && busTraceActive == 0,
          "33 GPU accesses, then a DSP one 1 clk after the first: trigger");
    if (slurp(path, buf, sizeof(buf)))
        check(strstr(buf, "# trigger: DSP 020000 and GPU DRAM 1 clks apart; ")
              != NULL, "the nearest GPU access is the one named");
    else
        check(0, "the slice trigger trace file was written");
    /* A busy slice: 2000 GPU accesses one clock apart, then the DSP
     * at the start of that stretch. */
    now = 0;
    bus_trace_configure("1@gpudsp:2", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    for (i = 0; i < 2000; i++)
    {
        now = 50000u + (uint64_t)i * 3u;
        bus_trace_access(BT_GPU, BT_READ, 0x010000u, 0, 4);
    }
    now = 49999;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 9, 4);
    check(bus_trace_lines() == 1 && busTraceActive == 0,
          "a DSP access 1 clk before a 2000-access GPU slice: trigger");
    /* Nothing near: no trigger, and a step back in time is kept in
     * order.  (Not the same text as the request above: that one would
     * keep its finished file.) */
    now = 0;
    bus_trace_configure("1@1,gpudsp:2", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    now = 300;
    bus_trace_access(BT_GPU, BT_READ, 0x010000u, 0, 4);
    now = 100;
    bus_trace_access(BT_GPU, BT_READ, 0x010000u, 0, 4);
    now = 200;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 9, 4);
    check(bus_trace_lines() == 0 && busTraceActive == 1,
          "GPU at 100 and 300, DSP at 200: no trigger in a window of 2");
    now = 302;
    bus_trace_access(BT_DSP, BT_READ, 0x020000, 9, 4);
    check(bus_trace_lines() == 1, "DSP at 302: trigger on the GPU at 300");
    bus_trace_shutdown();

    /* A trigger that never comes: the pre-roll is not written. */
    now = 0;
    bus_trace_configure("3@gpudsp", path, count_errors);
    BUSTRACE_BEGIN_FRAME();
    for (i = 0; i < 1000; i++)
        bus_trace_access(BT_GPU, BT_READ, 0x1000u + 4u * (uint32_t)i, 0, 4);
    bus_trace_shutdown();
    if (slurp(path, buf, sizeof(buf)))
        check(access_lines(buf) == 0
              && strstr(buf, "# end (stopped before the count was reached): "
                             "no accesses\n") != NULL,
              "no trigger: no lines, the end line says it stopped short");
    else
        check(0, "the untriggered trace file was written");

    /* ---- errors ---- */
    trace_errors = 0;
    check(bus_trace_configure("5@x", path, count_errors) == 0
          && busTraceArmed == 0 && trace_errors == 1,
          "a bad spec is refused, said once");
    check(bus_trace_configure("5", "no-such-dir-for-test/trace.txt",
                              count_errors) == 0
          && busTraceArmed == 0 && trace_errors == 2,
          "a file that will not open: no trace, said once");
    check(strstr(last_said, "'no-such-dir-for-test/trace.txt'") != NULL
          && strstr(last_said, "for writing: ") != NULL
          && strlen(strstr(last_said, "for writing: ")) > 13,
          "the open error names the path and the cause (#1319 review)");
    check(bus_trace_configure("5", "no-such-dir-for-test/trace.txt",
                              count_errors) == 0
          && busTraceArmed == 0 && trace_errors == 2,
          "the same failed request again: still refused, not said again");
    check(bus_trace_configure("5@x", path, count_errors) == 0
          && busTraceArmed == 0 && trace_errors == 3,
          "a different failed request is said");
    check(bus_trace_configure("5@x", path, count_errors) == 0
          && busTraceArmed == 0 && trace_errors == 3,
          "a bad spec made again is still refused, quietly");
    check(bus_trace_configure("", "", count_errors) == 1
          && busTraceArmed == 0, "an empty request turns it off");
    /* A file that would not open is tried again when asked again: the
     * directory may exist by now (#1319 review). */
    {
        const char *dir = "test_bus_trace_tmp_dir";
        char sub[64];
        sprintf(sub, "%s/trace.txt", dir);
        remove(sub);
        rmdir(dir);
        trace_errors = 0;
        check(bus_trace_configure("5", sub, count_errors) == 0
              && trace_errors == 1, "no directory yet: refused");
        if (mkdir(dir, 0755) == 0)
        {
            check(bus_trace_configure("5", sub, count_errors) == 1
                  && busTraceArmed == 1 && trace_errors == 1,
                  "asked again once the directory exists: the trace starts");
            bus_trace_shutdown();
            remove(sub);
            rmdir(dir);
        }
        else
            printf("SKIP cannot make %s: retry not exercised\n", dir);
    }
    {
        FILE *fp = fopen("/dev/full", "w");
        if (fp)
        {
            fclose(fp);
            trace_errors = 0;
            bus_trace_configure("200000", "/dev/full", count_errors);
            BUSTRACE_BEGIN_FRAME();
            for (i = 0; i < 200000 && busTraceActive; i++)
                bus_trace_access(BT_GPU, BT_READ, 0x1000, 0, 4);
            check(busTraceActive == 0 && trace_errors == 1,
                  "a write that fails stops the trace, said once");
            check(i > 1 && bus_trace_lines() == (uint32_t)(i - 1),
                  "the access whose write failed is not counted as written");
            bus_trace_shutdown();
            check(trace_errors == 1, "nothing more is said at shutdown");
        }
        else
            printf("SKIP no /dev/full here: write failures not exercised\n");
    }

    /* The trace and the profiler's JSON file never share a file: the
     * second to ask is refused and the first is left as it was (#1319
     * review). */
    {
        const char *prof = "test_bus_trace.tmp.prof.jsonl";
        const char *alias = "test_bus_trace.tmp.alias";
        char before[4096];
        size_t n;

        remove(prof);
        remove(alias);
        bus_trace_shutdown();
        bus_profile_configure(BUSPROF_OUT_JSON, prof, count_errors);
        check(bus_profile_json_path() != NULL
              && strcmp(bus_profile_json_path(), prof) == 0,
              "the profiler reports its open JSON file");
        BUSPROF_END_FRAME();
        fflush(NULL);
        n = slurp(prof, before, sizeof(before));
        trace_errors = 0;
        last_said[0] = '\0';
        check(bus_trace_configure("5", prof, count_errors) == 0
              && busTraceArmed == 0
              && strstr(last_said, "bus profile's JSON file") != NULL,
              "a trace on the profile's file is refused, said");
        fflush(NULL);
        check(n > 0 && slurp(prof, buf, sizeof(buf)) == n
              && strcmp(buf, before) == 0 && busProfileActive == 1
              && bus_profile_json_path() != NULL,
              "the running profile and its file are left as they were");
        if (symlink(prof, alias) == 0)
        {
            check(bus_trace_configure("5", alias, count_errors) == 0
                  && busTraceArmed == 0,
                  "a link to the profile's file is refused too");
            remove(alias);
        }
        else
            printf("SKIP cannot make a symlink: alias not exercised\n");
        bus_profile_shutdown();
        remove(prof);

        /* The other way round: a trace in force keeps its file. */
        check(bus_trace_configure("5", path, count_errors) == 1
              && busTraceArmed == 1, "a trace starts");
        last_said[0] = '\0';
        bus_profile_configure(BUSPROF_OUT_LOG | BUSPROF_OUT_JSON, path,
                              count_errors);
        check(bus_profile_json_path() == NULL && busProfileActive == 1
              && strstr(last_said, "bus trace's file") != NULL,
              "a profile on the trace's file runs log-only, said");
        fflush(NULL);
        check(slurp(path, buf, sizeof(buf)) > 0
              && strncmp(buf, "# Virtual Jaguar bus trace", 26) == 0,
              "the trace file is not truncated");
        /* Once the trace lets the file go, the same profile request
         * gets its JSON file back (#1319 review). */
        bus_profile_configure(BUSPROF_OUT_LOG | BUSPROF_OUT_JSON, path,
                              count_errors);
        check(bus_profile_json_path() == NULL,
              "the same request again stays log-only while the trace "
              "holds the file");
        bus_trace_configure("", "", count_errors);
        check(bus_profile_json_path() != NULL
              && strcmp(bus_profile_json_path(), path) == 0
              && busProfileActive == 1,
              "the trace turned off: the profile's JSON file opens");
        bus_profile_configure(BUSPROF_OUT_LOG | BUSPROF_OUT_JSON, path,
                              count_errors);
        check(bus_profile_json_path() != NULL,
              "the same request again keeps the JSON file");
        bus_profile_configure(0, "", NULL);
        bus_trace_shutdown();
    }

    /* Starting or changing one of the two mid-run keeps the other's open
     * row: the observer followed every access (#1319 review). */
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    bus_trace_access(BT_GPU, BT_READ, 0x003000, 0, 4);
    BUSPROF_END_FRAME();
    check(bus_trace_configure("5", path, count_errors) == 1
          && bus_trace_open_row() == 3,
          "a trace set up mid-profile keeps the open row");
    bus_trace_access(BT_GPU, BT_READ, 0x003004, 0, 4);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->ev[BUSPROF_EV_DRAM_ROW_HIT] == 1
          && f->ev[BUSPROF_EV_DRAM_PAGE_MISS] == 0,
          "the profile's next access in that row is still a hit");
    bus_profile_shutdown();
    now = 0;
    BUSTRACE_BEGIN_FRAME();
    check(busTraceActive == 1, "the trace records");
    bus_trace_access(BT_GPU, BT_READ, 0x006000, 0, 4);
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    check(bus_trace_open_row() == 6,
          "a profile started mid-trace keeps the open row");
    bus_trace_access(BT_GPU, BT_READ, 0x006004, 0, 4);
    fflush(NULL);
    if (slurp(path, buf, sizeof(buf)))
        check(strstr(buf, "\n1 1 0 GPU R 006004 00000000 4 0.00 0 0 hit\n")
              != NULL, "the trace's next access in that row is a hit");
    else
        check(0, "the mid-run trace file was written");
    bus_profile_configure(0, "", NULL);
    bus_trace_shutdown();

    remove(path);
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
