/* test_bus_profile.c -- unit test for the bus profiler (src/core/bus_profile.c).
 *
 * The profiler has no model of its own: it tallies the charges the bus
 * arbiter makes.  So the test drives the arbiter directly and checks that
 * each tally equals what the arbiter returned, that a frame closes into
 * bus_profile_last(), that nothing is counted while profiling is off, and
 * that the JSON Lines file holds one object per frame plus the summary.
 *
 * Links bus_arbiter.c and bus_profile.c directly (like test_dram_timing).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "../src/core/bus_arbiter.h"
#include "../src/core/bus_profile.h"

static int fails = 0;
static int log_lines = 0;

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

static char last_log[640];

static void count_log(const char *line)
{
    strncpy(last_log, line, sizeof(last_log) - 1);
    last_log[sizeof(last_log) - 1] = '\0';
    log_lines++;
}

static int open_fails = 0;
static int write_fails = 0;

static void count_file_errors(const char *line)
{
    if (strstr(line, "could not open"))
        open_fails++;
    if (strstr(line, "writing the bus profile file failed"))
        write_fails++;
}

int main(void)
{
    const struct BusProfFrame *f;
    const char *path = "test_bus_profile.tmp.jsonl";
    uint32_t gpu, dsp, refresh, op, cyc;
    char line[4096];
    FILE *fp;
    int nlines = 0, nsummary = 0, i;

    bus_arbiter_init();
    bus_arbiter_update_memcon(0x1861);
    bus_arbiter_update_memcon2(0x35CC);
    busArbiter.enabled = 1;
    busArbiter.contention_scale = 1;

    /* Off: hooks must count nothing and there is no last frame. */
    check(busProfileActive == 0, "off by default");
    (void)bus_arbiter_charge_access(BM_GPU, 0x00080000);
    BUSPROF_END_FRAME();
    check(bus_profile_last() == NULL, "off: no frame is recorded");

    /* JSON asked for with no path: refused, stays off. */
    bus_profile_configure(BUSPROF_OUT_JSON, "", NULL);
    check(busProfileActive == 0, "JSON without a path does not start");

    bus_profile_configure(BUSPROF_OUT_JSON | BUSPROF_OUT_LOG, path, count_log);
    check(busProfileActive == 1, "configure starts profiling");

    /* Frame 0: one of each charge the arbiter makes. */
    gpu = bus_arbiter_charge_access(BM_GPU, 0x00080000);      /* DRAM  */
    gpu += bus_arbiter_charge_access(BM_GPU, 0x00800000);     /* ROM   */
    (void)bus_arbiter_charge_access(BM_GPU, 0x00F03000);      /* local */
    dsp = bus_arbiter_dsp_access(0x00080000, 1);              /* long  */
    cyc = bus_arbiter_m68k_access(0x00800000, 2, 100);        /* ROM   */
    bus_arbiter_op_charge(40);
    op = bus_arbiter_op_take();
    refresh = bus_arbiter_refresh_clocks(64u * 6u * 10u);     /* 10 refreshes */
    BUSPROF_ADD(BUSPROF_BLIT_HOLD, 1234u * 100u, 1);
    BUSPROF_HALFLINE(20, op + refresh, 845);    /* line 10, nothing capped */
    BUSPROF_HALFLINE(21, 7, 845);    /* line 10 */
    BUSPROF_HALFLINE(40, 9, 845);    /* line 20 */
    BUSPROF_END_FRAME();

    f = bus_profile_last();
    check(f != NULL, "a closed frame is available");
    if (f)
    {
        check(f->frame == 0, "first frame is number 0");
        check(f->x100[BUSPROF_GPU_BUS] == (uint64_t)gpu * 100u && gpu == 15,
              "GPU tally equals what the arbiter charged (DRAM 5 + ROM 10)");
        check(f->count[BUSPROF_GPU_BUS] == 2,
              "GPU local RAM never reaches the bus, so it is not counted");
        check(f->x100[BUSPROF_DSP_BUS] == (uint64_t)dsp * 100u && dsp > 0,
              "DSP tally equals what the arbiter charged");
        check(f->count[BUSPROF_DSP_BUS] == 1, "a DSP long is one access, like a GPU one");
        check(cyc == 2 && f->x100[BUSPROF_M68K_WAIT_ROM] == 400u,
              "68K ROM waits: 2 accesses x 2 sysclks over the bus cycle");
        check(f->x100[BUSPROF_M68K_WAIT_DRAM] == 0,
              "68K DRAM costs nothing outside measured mode");
        check(f->x100[BUSPROF_OP_HOLD] == (uint64_t)op * 100u && op == 40,
              "OP hold equals the drained OP occupancy");
        check(f->x100[BUSPROF_REFRESH_HOLD] == (uint64_t)refresh * 100u
              && f->count[BUSPROF_REFRESH_HOLD] == 10,
              "refresh hold: 10 refresh cycles");
        check(f->x100[BUSPROF_BLIT_HOLD] == 123400u, "direct tally is kept");
        check(f->frame_clks == 3u * 845u, "frame length sums the halflines");
        check(f->worst_line == 10 && f->worst_line_clks == op + refresh + 7,
              "worst scanline sums its two halflines");
    }

    /* Frame 1: measured mode bills RISC traffic to the 68K, capped. */
    bus_arbiter_set_measured(1);
    for (i = 0; i < 4; i++)
        (void)bus_arbiter_charge_access(BM_GPU, 0x00080000);
    op = bus_arbiter_op_take();
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    if (f)
    {
        check(f->frame == 1, "second frame is number 1");
        check(f->x100[BUSPROF_BLIT_HOLD] == 0, "tallies reset between frames");
        check(f->x100[BUSPROF_RISC_HOLD] == (uint64_t)op * 100u && op > 0,
              "measured: RISC traffic is billed to the 68K as risc_hold");
        check(f->x100[BUSPROF_OP_HOLD] == 0,
              "measured: with no OP traffic the hold is all RISC");
    }
    bus_arbiter_set_measured(0);

    /* Frame 2: a saturated halfline.  The halfline callback caps what it
     * bills the 68K, and the holders must add up to that, not to what
     * they asked for. */
    bus_arbiter_op_charge(900);
    op = bus_arbiter_op_take();
    refresh = bus_arbiter_refresh_clocks(64u * 6u * 10u);
    BUSPROF_HALFLINE(60, 300, 845);
    /* VC is 11 bits: the last scanline a field can name is 1023. */
    BUSPROF_HALFLINE(2046, 301, 845);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    if (f)
    {
        check(op + refresh > 300, "the holders asked for more than the cap");
        check(f->x100[BUSPROF_OP_HOLD] + f->x100[BUSPROF_REFRESH_HOLD]
              + f->x100[BUSPROF_RISC_HOLD] <= 30000u
              && f->x100[BUSPROF_OP_HOLD] + f->x100[BUSPROF_REFRESH_HOLD]
              + f->x100[BUSPROF_RISC_HOLD] >= 29998u,
              "capped halfline: holds add up to what was billed");
        check(f->x100[BUSPROF_OP_HOLD]
              == ((uint64_t)op * 100u * 30000u) / ((uint64_t)(op + refresh) * 100u),
              "capped halfline: each holder keeps its share");
        check(f->worst_line == 1023 && f->worst_line_clks == 301,
              "the last scanline VC can name can be the worst one");
    }

    check(bus_profile_cat_name(BUSPROF_M68K_STALLED) != NULL
          && strcmp(bus_profile_cat_name(BUSPROF_M68K_STALLED), "m68k_stalled") == 0
          && bus_profile_cat_name(BUSPROF_CAT_COUNT) == NULL,
          "category names cover the enum and nothing past it");

    bus_profile_shutdown();
    check(busProfileActive == 0, "shutdown stops profiling");
    check(log_lines == 1, "shutdown logs the partial window once");
    check(strstr(last_log, ", DRAM row hits 0, page misses 0.0% of 0, "
                           "refresh 20, 68K handovers ") != NULL,
          "the log line names all four event counters (#1311)");

    fp = fopen(path, "r");
    check(fp != NULL, "JSON Lines file was written");
    if (fp)
    {
        while (fgets(line, sizeof(line), fp))
        {
            size_t n = strlen(line);
            nlines++;
            if (n < 2 || line[0] != '{' || line[n - 2] != '}' || line[n - 1] != '\n')
                fails++, printf("FAIL line %d is not one JSON object\n", nlines);
            if (strstr(line, "\"summary\":true"))
            {
                nsummary++;
                check(strstr(line, "\"frames\":3") != NULL, "summary counts 3 frames");
                check(strstr(line, "\"top_holder\":\"blitter\"") != NULL,
                      "summary names the largest holder");
                check(strstr(line, "\"total_events\":{\"dram_row_hits\":0,"
                                   "\"dram_page_misses\":0,\"refresh_cycles\":20,"
                                   "\"m68k_handovers\":26}") != NULL
                      && strstr(line, "\"dram_page_miss_pct\":0.00}") != NULL,
                      "summary totals the event counters (#1311)");
            }
            else if (nlines == 1)
            {
                check(strstr(line, "\"frame\":0") != NULL
                      && strstr(line, "\"gpu_bus\":15") != NULL
                      && strstr(line, "\"m68k_stalled_pct\":0.00,") != NULL
                      && strstr(line, "\"worst_line\":10") != NULL,
                      "frame object carries frame, clks and worst line");
                check(strstr(line, "\"worst_line_clks\":") != NULL
                      && strstr(line, ",\"events\":{\"dram_row_hits\":0,"
                                      "\"dram_page_misses\":0,"
                                      "\"refresh_cycles\":10,"
                                      "\"m68k_handovers\":11}}\n") != NULL,
                      "frame object ends with the event counters: 10 refreshes, "
                      "11 handovers (those + one OP hold) (#1311)");
            }
        }
        fclose(fp);
        check(nlines == 4 && nsummary == 1, "3 frame objects + 1 summary, in that order");
    }
    remove(path);

    /* A file that will not open: the run goes on as log only, and asking
     * for the same thing again (every core option change does) neither
     * restarts the run nor tries the file again. */
    bus_profile_configure(BUSPROF_OUT_LOG | BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    check(busProfileActive == 1 && open_fails == 1,
          "a file that will not open leaves the log running, said once");
    BUSPROF_END_FRAME();
    BUSPROF_END_FRAME();
    bus_profile_configure(BUSPROF_OUT_LOG | BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->frame == 2 && open_fails == 1,
          "the same request again keeps the run and does not retry the file");
    bus_profile_shutdown();
    bus_profile_configure(BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    check(busProfileActive == 0 && open_fails == 2,
          "JSON only with a file that will not open stays off");
    bus_profile_configure(BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    check(open_fails == 2, "and the same request again is not retried");
    bus_profile_shutdown();

    /* A file that takes no data (Linux /dev/full): the failure is
     * reported once, at the close or when stdio first flushes. */
    fp = fopen("/dev/full", "w");
    if (fp)
    {
        fclose(fp);
        bus_profile_configure(BUSPROF_OUT_JSON, "/dev/full", count_file_errors);
        check(busProfileActive == 1, "profiling to /dev/full starts");
        BUSPROF_END_FRAME();
        bus_profile_shutdown();
        check(write_fails == 1, "a write that fails at the close is reported");

        write_fails = 0;
        bus_profile_configure(BUSPROF_OUT_JSON, "/dev/full", count_file_errors);
        for (i = 0; i < 2000 && busProfileActive; i++)
            BUSPROF_END_FRAME();
        check(busProfileActive == 0 && write_fails == 1,
              "a write that fails mid-run stops the JSON output, said once");
        bus_profile_configure(BUSPROF_OUT_JSON, "/dev/full", count_file_errors);
        check(busProfileActive == 0, "and the same request does not reopen the file");
        bus_profile_shutdown();
        check(write_fails == 1, "nothing more is reported at shutdown");
    }
    else
        printf("SKIP no /dev/full here: write failures not exercised\n");

    /* The adviser runs the profiler quietly (BUSPROF_OUT_QUIET).  Turning
     * it on or off while the user's own profile runs must not restart
     * that profile: same totals, frame numbers go on, the file is not
     * truncated and gets one summary at the real end. */
    remove(path);
    bus_profile_configure(BUSPROF_OUT_JSON | BUSPROF_OUT_LOG, path, count_log);
    BUSPROF_END_FRAME();
    BUSPROF_END_FRAME();
    bus_profile_configure(BUSPROF_OUT_JSON | BUSPROF_OUT_LOG | BUSPROF_OUT_QUIET,
                          path, count_log);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(busProfileActive == 1 && f != NULL && f->frame == 2,
          "adviser on: the user's profile keeps running (frame 2)");
    bus_profile_configure(BUSPROF_OUT_JSON | BUSPROF_OUT_LOG, path, count_log);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(busProfileActive == 1 && f != NULL && f->frame == 3,
          "adviser off: the user's profile keeps running (frame 3)");
    bus_profile_shutdown();
    nlines = nsummary = 0;
    fp = fopen(path, "r");
    if (fp)
    {
        while (fgets(line, sizeof(line), fp))
        {
            nlines++;
            if (strstr(line, "\"summary\":true"))
                nsummary++;
        }
        fclose(fp);
    }
    check(nlines == 5 && nsummary == 1,
          "adviser toggles: the file holds 4 frames and one summary");
    remove(path);

    /* QUIET alone starts a run that had nothing left to write to (JSON
     * only, file will not open), and ending it stops that run again. */
    open_fails = 0;
    bus_profile_configure(BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    check(busProfileActive == 0 && open_fails == 1,
          "JSON only, file will not open: off");
    bus_profile_configure(BUSPROF_OUT_JSON | BUSPROF_OUT_QUIET,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    BUSPROF_END_FRAME();
    check(busProfileActive == 1 && open_fails == 1
          && bus_profile_last() != NULL,
          "adviser on: runs quietly, the file is not retried");
    bus_profile_configure(BUSPROF_OUT_JSON,
                          "no-such-dir-for-test/profile.jsonl", count_file_errors);
    check(busProfileActive == 0 && open_fails == 1,
          "adviser off: stops again, the file is not retried");
    bus_profile_shutdown();

    /* count is the accesses that waited, in both timing modes. */
    bus_profile_configure(BUSPROF_OUT_LOG, "", NULL);
    bus_arbiter_set_measured(1);
    busArbiter.w_fetch_x100 = busArbiter.w_read_x100 = busArbiter.w_write_x100 = 0;
    busArbiter.w_miss_x100 = 0;
    (void)bus_arbiter_m68k_access(0x00001000, 3, 100);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->x100[BUSPROF_M68K_WAIT_DRAM] == 0
          && f->count[BUSPROF_M68K_WAIT_DRAM] == 0,
          "measured: accesses with no wait are not counted");
    busArbiter.w_fetch_x100 = busArbiter.w_read_x100 = busArbiter.w_write_x100 = 100;
    (void)bus_arbiter_m68k_access(0x00001000, 3, 100);
    BUSPROF_END_FRAME();
    f = bus_profile_last();
    check(f != NULL && f->x100[BUSPROF_M68K_WAIT_DRAM] == 300u
          && f->count[BUSPROF_M68K_WAIT_DRAM] == 3,
          "measured: accesses that waited are counted");

    /* A busy halfline: op_take bills at most risc_cap of RISC traffic, so
     * GPU/DSP accesses past the cap are not handovers (#1311). */
    BUSPROF_END_FRAME();
    {
        uint32_t want_gpu = ((uint32_t)busArbiter.risc_cap * 100u
                             + busArbiter.risc_x100 - 1u) / busArbiter.risc_x100;
        uint32_t want_dsp = ((uint32_t)busArbiter.risc_cap * 100u
                             + busArbiter.risc_dsp_x100 - 1u) / busArbiter.risc_dsp_x100;
        for (i = 0; i < (int)want_gpu + 40; i++)
            (void)bus_arbiter_charge_access(BM_GPU, 0x00080000);
        op = bus_arbiter_op_take();
        for (i = 0; i < (int)want_dsp + 40; i++)
            (void)bus_arbiter_dsp_access(0x00080000, 0);
        cyc = bus_arbiter_op_take();
        BUSPROF_END_FRAME();
        f = bus_profile_last();
        check(op == busArbiter.risc_cap && cyc == busArbiter.risc_cap,
              "busy halflines: the RISC hold is capped");
        check(f != NULL && f->ev[BUSPROF_EV_M68K_HANDOVER] == want_gpu + want_dsp,
              "busy halflines: only accesses under the cap are handovers (#1311)");
    }
    bus_arbiter_set_measured(0);
    bus_profile_shutdown();

    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
