/* test_perf_advisor.c -- unit test for the performance adviser
 * (src/core/perf_advisor.c, issue #1308).
 *
 * The adviser is standalone: it takes one PerfAdvFrame of cumulative
 * counters per field plus a few hook calls.  This test feeds it synthetic
 * fields with known numbers and checks the aggregation (per-field averages,
 * OP objects per line, fps from the picture-changed signal,
 * shares, ms), the rules (each hint fires on its documented threshold and
 * not below it), the ranking, "not measured" when Pipeline Timing is off,
 * counter resets, the warm-up skip, partial reports, and the JSON Lines
 * file (one object per line).
 *
 * Links perf_advisor.c alone (bus_profile.h is used for its structs only).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "../src/core/perf_advisor.h"

#define FIELD_CLKS 442780u
#define HZ         26590906.0

static int fails = 0;
static int log_lines = 0;

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

static int near(double a, double b, double tol)
{
    return fabs(a - b) <= tol;
}

static void count_log(const char *line)
{
    (void)line;
    log_lines++;
}

/* Cumulative counters the synthetic "core" keeps. */
static struct PerfAdvFrame st;
/* Also load the DSP enough to fire its three rules (every rule fires). */
static int dsp_busy = 0;
/* DRAM Timing "measured" (blits billed as they run) or just "enabled". */
static int dram_measured = 1;
/* Frameskip: odd busy fields are not rendered and the frontend shows the
 * picture before again (picture_repeated). */
static int frameskip_odd = 0;
static unsigned field_no = 0;
static uint64_t gpu_raw_by_op[64], gpu_score_by_op[64];
static uint64_t dsp_raw_by_op[64], dsp_score_by_op[64];

static void core_reset(void)
{
    memset(&st, 0, sizeof(st));
    memset(gpu_raw_by_op, 0, sizeof(gpu_raw_by_op));
    memset(gpu_score_by_op, 0, sizeof(gpu_score_by_op));
    memset(dsp_raw_by_op, 0, sizeof(dsp_raw_by_op));
    memset(dsp_score_by_op, 0, sizeof(dsp_score_by_op));
    st.sysclk_hz = HZ;
    st.risc_scale_pct = 100;
    st.gpu.raw_by_op = gpu_raw_by_op;
    st.gpu.score_by_op = gpu_score_by_op;
    st.dsp.raw_by_op = dsp_raw_by_op;
    st.dsp.score_by_op = dsp_score_by_op;
}

/* One field's worth of the given load.  `pct` values are % of the field.
 * busy: a heavy, hint-worthy field; idle: one that fires nothing. */
static void run_field(int busy, int pipe)
{
    int i;
    double f = (double)FIELD_CLKS;

    memset(&st.bus, 0, sizeof(st.bus));
    st.bus_valid = 1;
    st.dram_timing = 1;
    st.dram_measured = dram_measured;
    st.gpu_pipe_timing = pipe;
    st.bus.frame_clks = FIELD_CLKS;
    if (busy)
    {
        st.bus.x100[BUSPROF_M68K_STALLED] = (uint64_t)(f * 0.45 * 100.0);
        st.bus.x100[BUSPROF_M68K_WAIT_ROM] = (uint64_t)(f * 0.05 * 100.0);
        st.bus.x100[BUSPROF_OP_HOLD] = (uint64_t)(f * 0.40 * 100.0);
        st.bus.x100[BUSPROF_REFRESH_HOLD] = (uint64_t)(f * 0.01 * 100.0);
        st.bus.x100[BUSPROF_GPU_BUS] = (uint64_t)(f * 0.15 * 100.0);
        st.bus.count[BUSPROF_GPU_BUS] = 3000;
        st.bus.x100[BUSPROF_DSP_BUS] =
            (uint64_t)(f * (dsp_busy ? 0.11 : 0.02) * 100.0);
        st.bus.count[BUSPROF_DSP_BUS] = 200;
        st.bus.x100[BUSPROF_BLIT_GPU_WAIT] = (uint64_t)(f * 0.12 * 100.0);
        /* What the model billed for the blits below: less than their
         * 10000 launch clocks, as when the one-field cap drops some. */
        st.bus.x100[BUSPROF_BLIT_HOLD] = 6000u * 100u;
    }
    else
    {
        st.bus.x100[BUSPROF_BLIT_HOLD] = 3000u * 100u;
        st.bus.x100[BUSPROF_M68K_STALLED] = (uint64_t)(f * 0.05 * 100.0);
        st.bus.x100[BUSPROF_OP_HOLD] = (uint64_t)(f * 0.10 * 100.0);
        st.bus.x100[BUSPROF_GPU_BUS] = (uint64_t)(f * 0.01 * 100.0);
        st.bus.count[BUSPROF_GPU_BUS] = 100;
    }

    /* 525 halflines; the 68000 never stopped when busy, always when not. */
    for (i = 0; i < 525; i++)
        PERFADV_HALFLINE(busy ? 0 : 1, 1, i < 263);
    st.m68k_insns += 5000;
    PERFADV_M68K_BUS(busy ? 10000 : 100);

    if (busy)
    {
        /* 100 blits of 100 clocks, 7 GPU setup writes each. */
        for (i = 0; i < 100; i++)
        {
            int k;
            for (k = 0; k < 7; k++)
                PERFADV_BLIT_WRITE(PERFADV_MASTER_GPU);
            perf_advisor_blit(100);
        }
    }
    else
    {
        /* 4 big blits: setup is noise. */
        for (i = 0; i < 4; i++)
        {
            PERFADV_BLIT_WRITE(PERFADV_MASTER_M68K);
            perf_advisor_blit(20000);
        }
    }

    /* OP: 240 lines, 10 objects a line busy, 2 when not.  The picture:
     * busy fields present one, new every other field (30 fps at 60
     * fields/s); idle fields have none (presentation skipped). */
    st.op_lines += 240;
    st.op_objects += busy ? 2400 : 480;
    st.picture_valid = busy;
    st.picture_changed = busy && (field_no & 1) == 0;
    st.picture_repeated = 0;
    if (frameskip_odd && busy && (field_no & 1))
    {
        st.picture_valid = 0;
        st.picture_repeated = 1;
    }
    field_no++;

    st.gpu.opcodes += 100000;
    st.gpu.delay_slots += 25000;   /* part of the 100000 */
    st.dsp.opcodes += 30000;
    if (pipe)
    {
        st.gpu.issue += 100000;
        st.gpu.ticks += 200000;
        st.gpu.stall_raw += busy ? 30000 : 100;
        st.gpu.stall_score += busy ? 10000 : 100;
        st.gpu.stall_port += 5000;
        st.gpu.stall_flags += busy ? 12000 : 0;
        st.gpu.stall_extra += 3000;
        st.gpu.stall_total += (busy ? 30000 + 10000 + 12000 : 200) + 5000
                            + 3000 + 7000;   /* 7000 unclassified */
        gpu_raw_by_op[41] += busy ? 25000 : 50;     /* load */
        gpu_raw_by_op[0] += busy ? 5000 : 50;       /* add  */
        gpu_score_by_op[16] += busy ? 10000 : 100;  /* mult */
        st.dsp.issue += 30000;
        st.dsp.ticks += 40000;
        st.dsp.stall_port += 1000;
        st.dsp.stall_total += 1000;
        if (dsp_busy)
        {
            /* RAW 15% and flags 10% of the DSP's ticks. */
            st.dsp.stall_raw += 6000;
            st.dsp.stall_flags += 4000;
            st.dsp.stall_total += 10000;
            dsp_raw_by_op[41] += 6000;
        }
    }
    perf_advisor_frame(&st);
}

static const struct PerfAdvHint *find_hint(const struct PerfAdvReport *r,
                                           const char *id, int *rank)
{
    int i;
    for (i = 0; i < r->nhints; i++)
        if (!strcmp(r->hints[i].id, id))
        {
            if (rank)
                *rank = i + 1;
            return &r->hints[i];
        }
    return NULL;
}

int main(void)
{
    const char *path = "test_perf_advisor.tmp.jsonl";
    const struct PerfAdvReport *r;
    const struct PerfAdvHint *h;
    char line[16384];
    FILE *fp;
    int i, nlines = 0, ok, rank = 0;
    double sum;

    check(perfAdvisorActive == 0, "off by default");
    check(perf_advisor_last() == NULL, "no report before the first");
    /* Off: hooks and frames are no-ops. */
    core_reset();
    run_field(1, 1);
    check(perf_advisor_last() == NULL, "off: a field makes no report");

    /* ---- busy run, Pipeline Timing on: every rule should fire ---- */
    remove(path);
    perf_advisor_configure(PERFADV_OUT_JSON | PERFADV_OUT_LOG, path, 10, 2,
                           count_log);
    check(perfAdvisorActive == 1, "configure starts it");
    check(perf_advisor_need_baseline() == 1, "needs a baseline at start");
    /* The "core" had run before the adviser started. */
    st.m68k_insns = 0xFFFFF000u;          /* about to wrap */
    st.gpu.ticks = 123456;
    perf_advisor_baseline(&st);
    check(perf_advisor_need_baseline() == 0, "baseline taken");
    /* Same request again: nothing restarts. */
    perf_advisor_configure(PERFADV_OUT_JSON | PERFADV_OUT_LOG, path, 10, 2,
                           count_log);
    check(perf_advisor_need_baseline() == 0, "repeat configure keeps the run");

    for (i = 0; i < 11; i++)
        run_field(1, 1);
    check(perf_advisor_last() == NULL, "2 warm-up + 9 fields: no report yet");
    run_field(1, 1);
    r = perf_advisor_last();
    check(r != NULL, "report after 2 warm-up + 10 fields");
    if (!r)
        return 1;
    check(r->frames == 10 && r->first_frame == 2 && !r->partial,
          "report covers fields 2..11, not partial");
    check(r->bus_measured, "bus measured with DRAM Timing on");
    check(near(r->field_clks, FIELD_CLKS, 0.5), "field clocks");
    check(near(r->field_ms, FIELD_CLKS / HZ * 1000.0, 0.001), "field ms");
    check(near(r->m68k_insns_per_field, 5000.0, 0.01),
          "68K insns per field (across the 32-bit wrap)");
    check(near(r->op_lines_per_field, 240.0, 0.01)
          && near(r->op_objects_per_field, 2400.0, 0.01)
          && near(r->op_objects_per_line, 10.0, 0.001),
          "OP lines/field, objects/field, objects/line");
    check(near(r->fields_per_second, 1000.0 / r->field_ms, 0.0001)
          && near(r->fields_per_second, HZ / FIELD_CLKS, 0.001),
          "fields per second from the average field length");
    check(r->fps_from_picture && r->picture_fields == 10
          && r->new_pictures == 5
          && near(r->fps, r->fields_per_second / 2.0, 0.0001),
          "fps: a new picture every other field = half the field rate");
    check(near(r->m68k_wait_pct, 50.0, 0.01), "68K bus wait 45% + 5%");
    check(near(r->m68k_stopped_pct, 0.0, 0.01), "68K never stopped");
    check(near(r->gpu.running_pct, 100.0, 0.01), "GPU running every halfline");
    check(near(r->dsp.running_pct, 263.0 * 100.0 / 525.0, 0.01),
          "DSP running on 263 of 525 halflines");
    check(near(r->gpu.insns_per_field, 100000.0, 0.01), "GPU insns/field");
    check(near(r->dsp.insns_per_field, 30000.0, 0.01), "DSP insns/field");
    check(near(r->gpu.delay_slots_per_field, 25000.0, 0.01),
          "GPU delay slots/field");
    check(r->gpu.ext_measured && near(r->gpu.ext_per_field, 3000.0, 0.01),
          "GPU external accesses per field");
    check(r->gpu.stall_measured, "GPU stalls measured with Pipeline Timing");
    check(near(r->gpu.ticks_per_field, 200000.0, 0.01), "GPU ticks/field");
    check(near(r->gpu.stall_per_field[PERFADV_STALL_RAW], 30000.0, 0.01)
          && near(r->gpu.stall_per_field[PERFADV_STALL_OTHER], 7000.0, 0.01),
          "GPU stalls by cause, unclassified remainder");
    check(near(r->gpu.stall_pct, 67000.0 * 100.0 / 200000.0, 0.01),
          "GPU stall share");
    check(r->gpu.top_raw_op == 41 && r->gpu.top_score_op == 16,
          "top RAW opcode load, top scoreboard opcode mult");
    check(!strcmp(perf_advisor_op_name(0, 41), "load")
          && !strcmp(perf_advisor_op_name(1, 32), "subqmod"),
          "opcode names, GPU and DSP tables");
    check(near(r->blits_per_field, 100.0, 0.01)
          && near(r->clks_per_blit, 100.0, 0.01)
          && near(r->setup_writes_per_blit, 7.0, 0.01),
          "blits/field, clocks/blit, setup writes/blit");
    /* 7 GPU writes x 2 clocks = 14 per blit: 14 / (14 + 100). */
    check(near(r->blit_overhead_pct, 14.0 * 100.0 / 114.0, 0.01),
          "blit setup share");
    check(near(r->share_pct[PERFADV_HOLD_OP], 40.0, 0.01)
          && near(r->share_pct[PERFADV_HOLD_GPU], 15.0, 0.01)
          && near(r->share_pct[PERFADV_HOLD_BLITTER],
                  6000.0 * 100.0 / FIELD_CLKS, 0.01),
          "bus holder shares (blitter: the billed hold, not launch clocks)");
    check(r->blit_hold_measured, "blitter hold measured under \"measured\"");
    check(near(r->blit_ms, 10000.0 / HZ * 1000.0, 0.0001),
          "blitter ms per field from the blits' own clocks");
    /* 68K: 10000 bus cycles x 8 clocks + 5% ROM waits. */
    check(near(r->m68k_bus_clks_per_field,
               80000.0 + FIELD_CLKS * 0.05, 1.0), "68K own bus clocks");
    sum = 0.0;
    for (i = 0; i < PERFADV_HOLD_COUNT; i++)
        sum += r->share_pct[i];
    check(r->oversubscribed ? sum > 100.0 : near(sum, 100.0, 0.01),
          "shares + idle add to 100% unless oversubscribed");

    check(find_hint(r, "m68k_bus_wait", NULL) != NULL, "hint: 68K bus wait");
    check(find_hint(r, "blit_batch", NULL) != NULL, "hint: batch blits");
    h = find_hint(r, "gpu_data_hazards", NULL);
    check(h != NULL && strstr(h->rule, "load") != NULL,
          "hint: GPU RAW/scoreboard, names the opcode");
    check(find_hint(r, "gpu_flags_interlock", NULL) != NULL,
          "hint: GPU flags interlock (6% > 5%)");
    check(find_hint(r, "gpu_external_loads", NULL) != NULL,
          "hint: GPU external loads (15% > 10%)");
    check(find_hint(r, "dsp_external_loads", NULL) == NULL,
          "no DSP external hint (2% < 10%)");
    check(find_hint(r, "gpu_blit_wait", NULL) != NULL,
          "hint: GPU waits on the blitter (12% > 10%)");
    h = find_hint(r, "op_bus", &rank);
    check(h != NULL && h->saving_clks == 0.0
          && !strcmp(h->saving_kind, "not_estimated"),
          "hint: OP bus share, saving not estimated");
    ok = 1;
    for (i = 1; i < r->nhints; i++)
        if (r->hints[i].cost_clks > r->hints[i - 1].cost_clks)
            ok = 0;
    check(ok && r->nhints >= 7, "hints ranked by cost, highest first");
    check(!strcmp(r->hints[0].id, "m68k_bus_wait"),
          "68K wait (50% of the field) ranks first");
    for (i = 0; i < r->nhints; i++)
        if (!r->hints[i].rule[0] || !r->hints[i].ref || !r->hints[i].advice)
            ok = 0;
    check(ok, "every hint has a rule, advice and a reference");
    check(log_lines > 5, "log output written");

    /* ---- quiet run with Pipeline Timing off: no hints, no stalls;
     * DRAM Timing "enabled", not "measured": no blitter hold ---- */
    dram_measured = 0;
    for (i = 0; i < 10; i++)
        run_field(0, 0);
    dram_measured = 1;
    r = perf_advisor_last();
    check(r && r->bus_measured && !r->blit_hold_measured
          && r->share_pct[PERFADV_HOLD_BLITTER] == 0.0,
          "DRAM Timing enabled: blitter share 0, marked not measured");
    check(r && r->first_frame == 12 && r->frames == 10, "second report");
    check(r && !r->gpu.stall_measured && !r->dsp.stall_measured,
          "stalls not measured with Pipeline Timing off");
    check(r && r->nhints == 0, "an idle field fires no rule");
    check(r && near(r->m68k_stopped_pct, 100.0, 0.01), "68K stopped");
    check(r && !r->fps_from_picture && r->picture_fields == 0
          && near(r->fps, r->fields_per_second, 0.0001),
          "no picture measured: fps falls back to the field rate");
    check(r && near(r->op_objects_per_line, 2.0, 0.001),
          "OP objects/line, idle fields");

    /* ---- machine reset: counters go back to zero ---- */
    st.gpu.issue = st.gpu.ticks = st.gpu.stall_total = 0;
    st.gpu.stall_raw = st.gpu.stall_score = st.gpu.stall_port = 0;
    st.gpu.stall_flags = st.gpu.stall_extra = 0;
    memset(gpu_raw_by_op, 0, sizeof(gpu_raw_by_op));
    memset(gpu_score_by_op, 0, sizeof(gpu_score_by_op));
    st.dsp.issue = st.dsp.ticks = st.dsp.stall_total = st.dsp.stall_port = 0;
    for (i = 0; i < 10; i++)
        run_field(1, 1);
    r = perf_advisor_last();
    check(r && near(r->gpu.ticks_per_field, 200000.0, 0.01)
          && near(r->gpu.stall_per_field[PERFADV_STALL_RAW], 30000.0, 0.01),
          "a counter that went down counts from zero");

    /* ---- partial report at shutdown ---- */
    for (i = 0; i < 3; i++)
        run_field(1, 1);
    perf_advisor_shutdown();
    r = perf_advisor_last();
    check(perfAdvisorActive == 0, "shutdown stops it");
    check(r && r->partial && r->frames == 3, "partial report of 3 fields");

    /* ---- every rule at once: all ten hints fit, ranked ---- */
    {
        /* In the expected order, by cost per field: 68K wait 50% and OP
         * 40% of the field, GPU external 15%, GPU blit wait 12%, DSP
         * external 11%, GPU hazards 40000 and flags 12000 ticks, DSP
         * hazards 6000 and flags 4000 ticks, blit setup 1400 clocks. */
        static const char *const all_ids[] =
        {
            "m68k_bus_wait", "op_bus", "gpu_external_loads",
            "gpu_blit_wait", "dsp_external_loads", "gpu_data_hazards",
            "gpu_flags_interlock", "dsp_data_hazards",
            "dsp_flags_interlock", "blit_batch"
        };
        int n = (int)(sizeof(all_ids) / sizeof(all_ids[0]));

        check(PERFADV_MAX_HINTS >= n, "a hint slot for every rule");
        perf_advisor_configure(PERFADV_OUT_LOG, NULL, 4, 0, NULL);
        dsp_busy = 1;
        for (i = 0; i < 5; i++)
            run_field(1, 1);
        dsp_busy = 0;
        r = perf_advisor_last();
        check(r && r->nhints == n, "every rule fires: ten hints, none dropped");
        ok = r != NULL;
        for (i = 0; ok && i < n; i++)
            if (!find_hint(r, all_ids[i], NULL))
                ok = 0;
        check(ok, "each of the ten rules is in the report");
        for (i = 1; ok && i < r->nhints; i++)
            if (r->hints[i].cost_clks > r->hints[i - 1].cost_clks)
                ok = 0;
        check(ok, "all ten ranked by cost, highest first");
        ok = r != NULL && r->nhints == n;
        for (i = 0; ok && i < n; i++)
            if (strcmp(r->hints[i].id, all_ids[i]) != 0)
            {
                printf("  rank %d: %s, expected %s\n", i + 1,
                       r->hints[i].id, all_ids[i]);
                ok = 0;
            }
        check(ok, "the full ranked list, in order");
        perf_advisor_shutdown();
    }

    /* ---- the file: one JSON object per line ---- */
    fp = fopen(path, "r");
    check(fp != NULL, "JSON file written");
    ok = 1;
    if (fp)
    {
        while (fgets(line, sizeof(line), fp))
        {
            size_t len = strlen(line);
            nlines++;
            if (len < 2 || line[0] != '{' || line[len - 1] != '\n'
                || line[len - 2] != '}')
                ok = 0;
            if (!strstr(line, "\"bus_share_pct\":{") || !strstr(line, "\"hints\":[")
                || !strstr(line, "\"ms_per_field\":{"))
                ok = 0;
        }
        fclose(fp);
    }
    check(nlines == 4, "four reports, four lines");
    check(ok, "each line is one object with the documented keys");
    fp = fopen(path, "r");
    if (fp && fgets(line, sizeof(line), fp))
    {
        check(strstr(line, "\"report\":0,\"first_frame\":2,\"frames\":10,"
                           "\"partial\":false") != NULL,
              "first line: report 0, fields 2..11");
        check(strstr(line, "\"top_raw_op\":\"load\"") != NULL,
              "JSON names the top RAW opcode");
        check(strstr(line, "\"delay_slots_per_field\":25000") != NULL,
              "JSON carries the GPU delay slots");
        check(strstr(line, "\"op\":{\"lines_per_field\":240.0,"
                           "\"objects_per_field\":2400.0,"
                           "\"objects_per_line\":10.00}") != NULL,
              "JSON op object");
        check(strstr(line, "\"fps_source\":\"picture\"") != NULL
              && strstr(line, "\"new_pictures\":5,\"picture_fields\":10}")
                 != NULL,
              "JSON game object, fps from the picture");
        check(strstr(line, "\"id\":\"m68k_bus_wait\"") != NULL
              && strstr(line, "\"saving_kind\":\"upper_bound\"") != NULL,
              "JSON hint fields");
    }
    if (fp && fgets(line, sizeof(line), fp))
    {
        check(strstr(line, "\"stalls_measured\":false,\"stalls\":null") != NULL
              && strstr(line, "\"gpu_stall\":null") != NULL,
              "JSON: stalls null when not measured");
        check(strstr(line, "\"bus_measured\":true,"
                           "\"blit_hold_measured\":false") != NULL,
              "JSON: blitter hold marked not measured");
    }
    if (fp && line[0])
        check(strstr(line, "\"fps_source\":\"field_rate\"") != NULL,
              "JSON: fps_source field_rate with no picture");
    if (fp)
        fclose(fp);
    remove(path);

    /* ---- huge values: a runaway blit's clocks still print as the right
     * JSON number (clamped at 4.0e9), whatever the width of long ---- */
    perf_advisor_configure(PERFADV_OUT_JSON, path, 1, 0, NULL);
    core_reset();
    perf_advisor_baseline(&st);
    perf_advisor_blit(3000000000u);
    run_field(0, 0);
    perf_advisor_blit(0xFFFFFFFFu);
    run_field(0, 0);
    for (i = 0; i < 1000; i++)
        perf_advisor_blit(0xFFFFFFFFu);
    run_field(0, 0);
    perf_advisor_shutdown();
    fp = fopen(path, "r");
    ok = fp != NULL;
    if (ok && fgets(line, sizeof(line), fp))
    {
        /* 3e9 + 4 x 20000 clocks over 5 blits. */
        check(strstr(line, "\"clks_per_blit\":600016000.0,") != NULL,
              "JSON: 6.0e8 clocks per blit, one decimal");
        ok = fgets(line, sizeof(line), fp) != NULL;
        check(ok && strstr(line, "\"clks_per_blit\":859009459.0,") != NULL,
              "JSON: 8.6e8 clocks per blit, one decimal");
        ok = fgets(line, sizeof(line), fp) != NULL;
        check(ok && strstr(line, "\"clks_per_blit\":4000000000.0,") != NULL,
              "JSON: 4.28e9 clocks per blit clamps to 4000000000.0");
    }
    else
        check(0, "JSON: huge-value reports written");
    if (fp)
        fclose(fp);
    remove(path);

    /* ---- JSON only, and the file will not open: the adviser stays off
     * (libretro.c then keeps no bus profiler running for it) ---- */
    perf_advisor_configure(PERFADV_OUT_JSON,
                           "no-such-dir-for-test/advisor.jsonl", 10, 0,
                           count_log);
    check(perfAdvisorActive == 0, "JSON-only, file will not open: stays off");
    perf_advisor_configure(PERFADV_OUT_JSON,
                           "no-such-dir-for-test/advisor.jsonl", 10, 0,
                           count_log);
    check(perfAdvisorActive == 0, "the same request again: still off");
    perf_advisor_configure(0, NULL, 10, 0, NULL);

    /* ---- frameskip: a skipped field is on screen with the picture
     * before, so it counts as a field with no new picture.  A game that
     * draws a new picture every other field reads half the field rate
     * whether or not the frontend skips the fields in between (the
     * rendered fields alone would all read "changed": the full rate). */
    perf_advisor_configure(PERFADV_OUT_LOG, NULL, 4, 0, NULL);
    frameskip_odd = 1;
    for (i = 0; i < 5; i++)
        run_field(1, 1);
    frameskip_odd = 0;
    r = perf_advisor_last();
    check(r && r->fps_from_picture && r->picture_fields == 4
          && r->new_pictures == 2
          && near(r->fps, r->fields_per_second / 2.0, 0.0001),
          "frameskip: repeated fields count, fps = half the field rate");
    perf_advisor_configure(0, NULL, 10, 0, NULL);

    /* ---- RISC Clock Scale 200%: external waits are wall time (system
     * clocks) and are not divided by the scale again; internal stalls
     * (RISC ticks) are.  Per field: 100 RAW ticks (core) and 200
     * scoreboard clocks waiting on external loads (wall). ---- */
    perf_advisor_configure(PERFADV_OUT_LOG, NULL, 4, 0, NULL);
    st.risc_scale_pct = 200;
    st.gpu_pipe_timing = 1;
    st.bus_valid = 0;
    for (i = 0; i < 5; i++)
    {
        st.gpu.issue += 700;
        st.gpu.ticks += 1000;
        st.gpu.stall_raw += 100;
        st.gpu.stall_score += 200;
        st.gpu.stall_score_wall += 200;
        st.gpu.stall_wall += 200;
        st.gpu.stall_total += 300;
        perf_advisor_frame(&st);
    }
    st.risc_scale_pct = 100;
    r = perf_advisor_last();
    check(r && r->gpu.stall_measured
          && near(r->gpu.stall_ms, (100.0 / 2.0 + 200.0) / HZ * 1000.0,
                  1e-9),
          "clock scale 200%: stall ms scales only the internal stalls");
    h = r ? find_hint(r, "gpu_data_hazards", NULL) : NULL;
    check(h && near(h->cost_clks, 250.0, 0.01)
          && near(h->saving_clks, 250.0, 0.01),
          "clock scale 200%: hazard cost keeps external waits in clocks");
    perf_advisor_configure(0, NULL, 10, 0, NULL);

    /* ---- VJ_ADVISOR_EVERY=0 (every field): the core passes 0 on every
     * option read; the same request again must not restart the run or
     * truncate its file. ---- */
    remove(path);
    perf_advisor_configure(PERFADV_OUT_JSON, path, 0, 0, NULL);
    check(perfAdvisorActive == 1, "every 0: starts (every field)");
    perf_advisor_baseline(&st);
    run_field(1, 1);
    check(perf_advisor_last() != NULL, "every 0: a report after one field");
    perf_advisor_configure(PERFADV_OUT_JSON, path, 0, 0, NULL);
    check(perf_advisor_need_baseline() == 0,
          "every 0 again: the run is kept");
    perf_advisor_configure(0, NULL, 10, 0, NULL);
    nlines = 0;
    fp = fopen(path, "r");
    while (fp && fgets(line, sizeof(line), fp))
        nlines++;
    if (fp)
        fclose(fp);
    check(nlines >= 1, "every 0 again: the file keeps its report");
    remove(path);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
