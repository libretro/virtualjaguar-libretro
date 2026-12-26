/* test_bus_timeline.c -- unit test for the bus ownership timeline
 * (src/core/bus_timeline.c, issue #1325).
 *
 * The timeline has no model of its own: it places the charges the bus
 * arbiter already makes on the emulator's clock.  So the test supplies a
 * fake clock, drives the hooks (directly and through the arbiter), and
 * checks span placement, merging, idle filling, the scanline window, the
 * frame-N capture and its files, the span cap, and that nothing is
 * recorded -- and no charge changes -- while it is off.
 *
 * Links bus_arbiter.c, bus_profile.c and bus_timeline.c directly (like
 * test_bus_profile).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "../src/core/bus_arbiter.h"
#include "../src/core/bus_profile.h"
#include "../src/core/bus_timeline.h"
#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#include <sys/resource.h>
#define TEST_FSIZE_LIMIT 1
#endif

static int fails = 0;
static int passes = 0;

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (cond)
        passes++;
    else
        fails++;
}

/* Fake clock: one time for every master, plus an offset for one of them
 * (a RISC running ahead of the 68000 inside a slice). */
static double clk_now = 0.0;
static int clk_ahead_master = -1;
static double clk_ahead = 0.0;

static double fake_clock(int master)
{
    if (master == clk_ahead_master)
        return clk_now + clk_ahead;
    return clk_now;
}

static int log_lines = 0;
static void count_log(const char *line)
{
    (void)line;
    log_lines++;
}

static const struct BusTlSpan *find_span(const struct BusTlFrame *f,
                                         int master, int nth)
{
    uint32_t i;
    for (i = 0; i < f->nspans; i++)
        if (f->spans[i].master == master && nth-- == 0)
            return &f->spans[i];
    return NULL;
}

static int count_master(const struct BusTlFrame *f, int master)
{
    uint32_t i;
    int n = 0;
    for (i = 0; i < f->nspans; i++)
        if (f->spans[i].master == master)
            n++;
    return n;
}

static int span_is(const struct BusTlSpan *s, uint32_t start, uint32_t len,
                   uint32_t busy, unsigned line)
{
    return s && s->start == start && s->len == len && s->busy == busy
           && s->line == line;
}

/* Spans sorted by start; one master's spans never overlap. */
static int well_formed(const struct BusTlFrame *f)
{
    uint32_t i, end[BUSTL_MASTER_COUNT];
    int m;
    for (m = 0; m < BUSTL_MASTER_COUNT; m++)
        end[m] = 0;
    for (i = 0; i < f->nspans; i++)
    {
        const struct BusTlSpan *s = &f->spans[i];
        if (s->master >= BUSTL_MASTER_COUNT || s->busy > s->len || s->len == 0)
            return 0;
        if (i && s->start < f->spans[i - 1].start)
            return 0;
        if (s->start < end[s->master])
            return 0;
        end[s->master] = s->start + s->len;
    }
    return 1;
}

/* No idle span overlaps a master's span: idle is only what nobody used. */
static int idle_disjoint(const struct BusTlFrame *f)
{
    uint32_t i, busy_end = 0, idle_end = 0;
    for (i = 0; i < f->nspans; i++)
    {
        const struct BusTlSpan *s = &f->spans[i];
        if (s->master == BUSTL_IDLE)
        {
            if (s->start < busy_end)
                return 0;
            if (s->start + s->len > idle_end)
                idle_end = s->start + s->len;
        }
        else
        {
            if (s->start < idle_end)
                return 0;
            if (s->start + s->len > busy_end)
                busy_end = s->start + s->len;
        }
    }
    return 1;
}

static uint32_t sum_len(const struct BusTlFrame *f, int master)
{
    uint32_t i, n = 0;
    for (i = 0; i < f->nspans; i++)
        if (f->spans[i].master == master)
            n += f->spans[i].len;
    return n;
}

/* Clocks `master` was billed on scanline `line`. */
static uint32_t busy_on_line(const struct BusTlFrame *f, int master,
                             unsigned line)
{
    uint32_t i, n = 0;
    for (i = 0; i < f->nspans; i++)
        if (f->spans[i].master == master && f->spans[i].line == line)
            n += f->spans[i].busy;
    return n;
}

static int file_lines(const char *path, const char *needle, int *matches)
{
    char line[512];
    FILE *fp = fopen(path, "r");
    int n = 0;
    *matches = 0;
    if (!fp)
        return -1;
    while (fgets(line, sizeof(line), fp))
    {
        n++;
        if (needle && strstr(line, needle))
            (*matches)++;
    }
    fclose(fp);
    return n;
}

static long file_size(const char *path)
{
    long n;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return -1;
    if (fseek(fp, 0, SEEK_END) != 0)
        n = -1;
    else
        n = ftell(fp);
    fclose(fp);
    return n;
}

static int file_has(const char *path, const char *needle)
{
    int m = 0;
    return file_lines(path, needle, &m) > 0 && m > 0;
}

/* Queue pressure across a frame's end: with the 68000 at 80 into the
 * frame, a GPU charges 5 clocks at its own clock 90 and `len2` at 105, then
 * a DSP fills the queue with 1-clock charges 20 apart, so the one join it
 * forces is the GPU's two.  The frame ends at 100, then the next one after
 * every DSP charge.  out: GPU clocks and `merged` of each frame. */
static void pressure_across_end(uint32_t len2, uint32_t out[4])
{
    const struct BusTlFrame *f;
    double base = clk_now;                   /* a frame just ended here  */
    uint32_t i;

    clk_now = base + 80.0;
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 10.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* 90..95                   */
    clk_ahead = 25.0;
    BUSTL_ACCESS(BUSTL_GPU, 100 * len2);     /* 105..105 + len2          */
    clk_ahead_master = BUSTL_DSP;
    for (i = 0; i + 1 < BUSTL_PEND_MAX; i++)
    {
        clk_ahead = 200.0 + 20.0 * i;
        BUSTL_ACCESS(BUSTL_DSP, 100);
    }
    clk_ahead_master = -1;
    clk_now = base + 100.0;
    BUSTL_END_FRAME();                       /* the frame ends at 100    */
    f = bus_timeline_last();
    out[0] = f ? f->busy[BUSTL_GPU] : 0xFFFFFFFFu;
    out[1] = f ? f->merged : 0xFFFFFFFFu;
    clk_now += 200.0 + 20.0 * BUSTL_PEND_MAX + 100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    out[2] = f ? f->busy[BUSTL_GPU] : 0xFFFFFFFFu;
    out[3] = f ? f->merged : 0xFFFFFFFFu;
}

int main(void)
{
    const struct BusTlFrame *f;
    struct BusTlRequest req;
    const char *csv = "test_bus_timeline.tmp.csv";
    const char *json = "test_bus_timeline.tmp.json";
    uint32_t a0, a1, a2, i, sum, nq, pq[4];
    int lines, matches;

    bus_arbiter_init();
    bus_arbiter_update_memcon(0x1861);
    bus_arbiter_update_memcon2(0x35CC);
    busArbiter.enabled = 1;
    busArbiter.contention_scale = 1;
    bus_timeline_set_clock(fake_clock);

    /* ---- off ---------------------------------------------------------- */
    check(busTimelineActive == 0 && busTimelineOn == 0, "off by default");
    BUSTL_ACCESS(BUSTL_GPU, 800);
    BUSTL_HALFLINE(0);
    BUSTL_END_FRAME();
    check(bus_timeline_last() == NULL, "off: hooks record nothing");
    check(strcmp(bus_timeline_master_name(BUSTL_M68K), "m68k") == 0
          && strcmp(bus_timeline_master_name(BUSTL_REFRESH), "refresh") == 0
          && strcmp(bus_timeline_master_name(BUSTL_IDLE), "idle") == 0
          && bus_timeline_master_name(BUSTL_MASTER_COUNT) == NULL
          && bus_timeline_master_name(-1) == NULL,
          "master names");

    /* Off: the arbiter's charges, for the on/off comparison below. */
    a0 = bus_arbiter_charge_access(BM_GPU, 0x00080000);
    a1 = bus_arbiter_dsp_access(0x00080000, 1);
    a2 = bus_arbiter_m68k_access(0x00800000, 2, 100);

    /* ---- live recording, every line ---------------------------------- */
    memset(&req, 0, sizeof(req));
    req.on = 1;
    req.capture_frame = 0;
    req.first_line = 0;
    req.last_line = BUSTL_MAX_LINE;
    clk_now = 500.0;
    bus_timeline_configure(&req, count_log);
    check(busTimelineOn == 1 && busTimelineActive == 0,
          "configure: on, recording waits for the frame start");

    /* The frame really starts later than the request (option read before
     * the first frame): BEGIN_FRAME latches it. */
    clk_now = 1000.0;
    BUSTL_BEGIN_FRAME();
    check(busTimelineActive == 1, "configure: recording from the frame start");
    BUSTL_HALFLINE(0);                       /* line 0 at rel 0        */
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* 0..8                   */
    clk_now = 1008.0;
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* 8..16: merges          */
    clk_now = 1000.0;
    BUSTL_ACCESS(BUSTL_GPU, 300);            /* 0..3                   */
    BUSTL_ACCESS(BUSTL_GPU, 300);            /* same clock: after it   */
    BUSTL_ACCESS(BUSTL_GPU, 0);              /* nothing                */
    clk_now = 1100.0;
    BUSTL_HALFLINE(2);                       /* line 1 at rel 100      */
    BUSTL_OP(20);                            /* 100..120               */
    /* 100 clocks of refresh window [1100, 1200), period 64, 40 carried in:
     * refreshes at +24 and +88, 5 clocks each, 12 carried out. */
    clk_now = 1200.0;
    BUSTL_REFRESH(100, 12, 64, 2, 5);
    clk_now = 1300.0;
    BUSTL_END_FRAME();

    f = bus_timeline_last();
    check(f != NULL, "live: frame captured");
    if (!f)
        return 1;
    check(f->frame == 1 && f->frame_clks == 300, "live: frame 1 lasted 300 clocks");
    check(f->window_start == 0 && f->window_clks == 300, "live: window is the whole frame");
    check(well_formed(f), "live: spans sorted, a master's spans do not overlap");
    check(span_is(find_span(f, BUSTL_M68K, 0), 0, 16, 16, 0)
          && count_master(f, BUSTL_M68K) == 1,
          "live: back-to-back 68K cycles merge into one span");
    check(span_is(find_span(f, BUSTL_GPU, 0), 0, 6, 6, 0),
          "live: GPU charges at one clock queue behind each other");
    check(span_is(find_span(f, BUSTL_OP, 0), 100, 20, 20, 1), "live: OP span on line 1");
    check(span_is(find_span(f, BUSTL_REFRESH, 0), 124, 5, 5, 1)
          && span_is(find_span(f, BUSTL_REFRESH, 1), 188, 5, 5, 1),
          "live: refreshes where the refresh period puts them");
    check(span_is(find_span(f, BUSTL_IDLE, 0), 16, 84, 84, 0)
          && span_is(find_span(f, BUSTL_IDLE, 1), 120, 4, 4, 1)
          && span_is(find_span(f, BUSTL_IDLE, 3), 193, 107, 107, 1)
          && count_master(f, BUSTL_IDLE) == 4,
          "live: idle spans fill the gaps");
    check(f->busy[BUSTL_M68K] == 16 && f->busy[BUSTL_GPU] == 6
          && f->busy[BUSTL_OP] == 20 && f->busy[BUSTL_REFRESH] == 10
          && f->busy[BUSTL_IDLE] == 254 && f->busy[BUSTL_DSP] == 0,
          "live: busy totals");
    check(busTimelineActive == 1, "live: still recording after the frame");

    /* Frame 2 through the arbiter: same charges as when off, now placed. */
    clk_now = 2000.0;
    BUSTL_BEGIN_FRAME();
    check(bus_arbiter_charge_access(BM_GPU, 0x00080000) == a0
          && bus_arbiter_dsp_access(0x00080000, 1) == a1
          && bus_arbiter_m68k_access(0x00800000, 2, 100) == a2,
          "arbiter charges are the same on and off");
    clk_now = 2400.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 2 && f->frame_clks == 1100,
          "live: frame 2 starts where frame 1 ended");
    check(f && f->busy[BUSTL_GPU] == a0 && f->busy[BUSTL_DSP] == a1
          && find_span(f, BUSTL_GPU, 0) && find_span(f, BUSTL_GPU, 0)->start == 700,
          "arbiter: GPU and DSP charges are recorded at their clock");
    check(f && f->busy[BUSTL_M68K] >= 16, "arbiter: 68K bus cycles cost at least 8 clocks each");

    /* A RISC clock ahead of the frame's end: its span goes to the next. */
    clk_now = 3000.0;
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 40.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* abs 3040, frame ends 3000 */
    clk_ahead_master = -1;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 3 && count_master(f, BUSTL_GPU) == 0,
          "carry: span past the frame's end is not in this frame");
    clk_now = 3100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 4 && find_span(f, BUSTL_GPU, 0)
          && find_span(f, BUSTL_GPU, 0)->start == 40
          && find_span(f, BUSTL_GPU, 0)->busy == 5,
          "carry: it opens the next frame");

    /* A master billed more than the frame lasted: the excess stays in
     * this frame (past its end), and the next frame's row starts at the
     * clock again instead of drifting later frame after frame. */
    clk_now = 3200.0;
    for (i = 0; i < 15; i++)
        BUSTL_ACCESS(BUSTL_M68K, 1000);      /* 150 clocks at one clock */
    clk_now = 3300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && find_span(f, BUSTL_M68K, 0)
          && span_is(find_span(f, BUSTL_M68K, 0), 100, 150, 150,
                     find_span(f, BUSTL_M68K, 0)->line)
          && f->frame_clks == 200,
          "overbill: the excess stays in its frame");
    clk_now = 3300.0;
    BUSTL_ACCESS(BUSTL_M68K, 800);
    clk_now = 3400.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && find_span(f, BUSTL_M68K, 0)
          && span_is(find_span(f, BUSTL_M68K, 0), 0, 8, 8,
                     find_span(f, BUSTL_M68K, 0)->line),
          "overbill: the next frame's row starts at the clock");

    /* ---- scanline range ----------------------------------------------- */
    req.first_line = 1;
    req.last_line = 1;
    bus_timeline_configure(&req, count_log);
    clk_now = 5000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);                       /* line 0: 0..100         */
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* outside the range      */
    clk_now = 5100.0;
    BUSTL_HALFLINE(2);                       /* line 1: 100..150       */
    clk_now = 5110.0;
    BUSTL_ACCESS(BUSTL_DSP, 1000);           /* 110..120               */
    clk_now = 5150.0;
    BUSTL_HALFLINE(3);                       /* line 1, 2nd half: ..200 */
    clk_now = 5200.0;
    BUSTL_HALFLINE(4);                       /* line 2: outside        */
    BUSTL_ACCESS(BUSTL_DSP, 1000);
    clk_now = 5300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 1, "range: a new request starts at frame 1");
    check(f && f->first_line == 1 && f->last_line == 1
          && f->window_start == 100 && f->window_clks == 100,
          "range: window is line 1");
    check(f && f->busy[BUSTL_M68K] == 0 && count_master(f, BUSTL_DSP) == 1
          && span_is(find_span(f, BUSTL_DSP, 0), 110, 10, 10, 1),
          "range: only spans on line 1 are kept");
    check(f && span_is(find_span(f, BUSTL_IDLE, 0), 100, 10, 10, 1)
          && span_is(find_span(f, BUSTL_IDLE, 1), 120, 80, 80, 1)
          && f->busy[BUSTL_IDLE] == 90,
          "range: idle fills only the window");

    /* ---- frame N to files --------------------------------------------- */
    remove(csv);
    remove(json);
    req.capture_frame = 2;
    req.first_line = 0;
    req.last_line = BUSTL_MAX_LINE;
    req.csv_path = csv;
    req.json_path = json;
    log_lines = 0;
    bus_timeline_configure(&req, count_log);
    check(busTimelineOn == 1 && busTimelineActive == 0,
          "capture 2: frame 1 is counted, not recorded");
    clk_now = 6000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_ACCESS(BUSTL_GPU, 800);
    clk_now = 6100.0;
    BUSTL_END_FRAME();
    check(busTimelineActive == 1, "capture 2: recording frame 2");
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_BLITTER, 0);          /* not a launcher-placed hook */
    bus_timeline_blit(BUSTL_GPU, 30);        /* 0..30                  */
    clk_now = 6150.0;
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* 50..58                 */
    clk_now = 6200.0;
    BUSTL_END_FRAME();
    check(busTimelineActive == 0 && busTimelineOn == 0, "capture 2: stops after frame 2");
    f = bus_timeline_last();
    check(f && f->frame == 2 && f->busy[BUSTL_GPU] == 0
          && span_is(find_span(f, BUSTL_BLITTER, 0), 0, 30, 30, 0)
          && span_is(find_span(f, BUSTL_M68K, 0), 50, 8, 8, 0),
          "capture 2: frame 2's spans");
    check(log_lines == 2, "capture 2: one log line a file");
    lines = file_lines(csv, ",idle,", &matches);
    check(lines == (int)f->nspans + 1 && matches == count_master(f, BUSTL_IDLE),
          "csv: header plus one row a span");
    check(file_has(csv, "frame,master,start,len,busy,line")
          && file_has(csv, "2,blitter,0,30,30,0") && file_has(csv, "2,m68k,50,8,8,0"),
          "csv: rows");
    check(file_has(json, "\"frame\":2,\"frame_clks\":100")
          && file_has(json, "\"blitter\":30")
          && file_has(json, "\"share_pct\":{\"m68k\":8.00,\"gpu\":0.00,\"dsp\":0.00,\"blitter\":30.00")
          && file_has(json, "[\"blitter\",0,30,30,0]")
          && file_has(json, "\"spans_merged\":0"),
          "json: header, totals, shares, spans");

    /* The same request again does not record again. */
    bus_timeline_configure(&req, count_log);
    check(busTimelineOn == 0, "capture 2: same request again stays off");
    BUSTL_ACCESS(BUSTL_GPU, 800);
    BUSTL_END_FRAME();
    check(bus_timeline_last() && bus_timeline_last()->frame == 2,
          "capture 2: nothing more recorded");

    /* ---- the debugger's request wins while on ------------------------- */
    check(bus_timeline_debug(1, 0, 2000) == 1 && busTimelineOn && !busTimelineActive,
          "debug: on, waiting for the frame start");
    clk_now = 7000.0;
    BUSTL_BEGIN_FRAME();
    check(busTimelineActive, "debug: recording from the frame start");
    BUSTL_ACCESS(BUSTL_DSP, 400);
    clk_now = 7050.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 1 && f->last_line == BUSTL_MAX_LINE
          && f->busy[BUSTL_DSP] == 4 && busTimelineActive,
          "debug: records every frame, range clamped");
    log_lines = 0;
    clk_now = 7100.0;
    BUSTL_END_FRAME();
    check(log_lines == 0, "debug: writes no files");
    bus_timeline_debug(0, 0, 0);
    check(busTimelineOn == 0, "debug off: the finished option request stays off");

    /* ---- a request inside a frame --------------------------------------
     * The debugger can change its request while halted mid-frame: the
     * rest of that frame is not frame 1.  Nothing is recorded or counted
     * until the next frame start, and frame 1 is that whole frame. */
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);
    clk_now = 8000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_GPU, 800);
    clk_now = 8050.0;
    bus_timeline_debug(1, 0, 3);             /* mid-frame: a new range   */
    check(busTimelineOn && !busTimelineActive && bus_timeline_last() == NULL,
          "mid-frame request: nothing recorded until the frame start");
    BUSTL_ACCESS(BUSTL_DSP, 800);            /* the frame's rest: dropped */
    clk_now = 8060.0;
    BUSTL_HALFLINE(2);                       /* line 1 in progress       */
    clk_now = 8100.0;
    BUSTL_END_FRAME();
    check(bus_timeline_last() == NULL && !busTimelineActive,
          "mid-frame request: the partial frame is not published");
    clk_now = 8200.0;
    BUSTL_BEGIN_FRAME();
    check(busTimelineActive, "mid-frame request: recording from the next frame start");
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* 0..8 on line 1           */
    clk_now = 8300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 1 && f->frame_clks == 100 && f->last_line == 3
          && f->busy[BUSTL_GPU] == 0 && f->busy[BUSTL_DSP] == 0
          && span_is(find_span(f, BUSTL_M68K, 0), 0, 8, 8, 1)
          && f->busy[BUSTL_IDLE] == 92 && well_formed(f),
          "mid-frame request: frame 1 is the next whole frame");
    bus_timeline_debug(0, 0, 0);

    /* ---- the span cap -------------------------------------------------
     * Past BUSTL_MAX_SPANS a row's neighbouring spans are joined across the
     * smallest gaps: every billed clock still shows in its row, and the idle
     * row never covers one -- not even a charge past the cap that lands in a
     * stretch nobody else used. */
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);
    clk_now = 10000.0;
    BUSTL_BEGIN_FRAME();
    for (i = 0; i < BUSTL_MAX_SPANS + 10u; i++)
    {
        clk_now = 10000.0 + 10.0 * i;
        BUSTL_ACCESS(BUSTL_DSP, 100);
    }
    clk_now = 10000.0 + 10.0 * (BUSTL_MAX_SPANS + 10u) + 5000.0;
    BUSTL_ACCESS(BUSTL_DSP, 300);            /* alone, far past the rest */
    clk_now += 1000.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->merged > 0
          && count_master(f, BUSTL_DSP) == (int)(BUSTL_MAX_SPANS + 11u - f->merged)
          && count_master(f, BUSTL_DSP) <= (int)BUSTL_MAX_SPANS,
          "cap: spans past the cap are joined to neighbours and counted");
    check(f && f->busy[BUSTL_DSP] == BUSTL_MAX_SPANS + 13u,
          "cap: every billed clock still counts");
    check(f && idle_disjoint(f)
          && f->busy[BUSTL_IDLE] + f->busy[BUSTL_DSP] <= f->window_clks,
          "cap: no clock counts as both billed and idle");
    check(f && f->busy[BUSTL_IDLE] + sum_len(f, BUSTL_DSP) == f->window_clks,
          "cap: idle is the window less the DSP row");
    check(f && f->nspans && span_is(find_span(f, BUSTL_DSP, count_master(f, BUSTL_DSP) - 1),
                                    10u * (BUSTL_MAX_SPANS + 10u) + 5000u, 3, 3, 0),
          "cap: the charge past the cap keeps its own span");
    check(f && well_formed(f), "cap: spans well formed");

    /* At the cap, joins stay on one scanline: a row's spans either side of
     * a line start are not joined, even across the smallest gap, so no
     * clock billed on line 1 is counted on line 0. */
    bus_timeline_debug(0, 0, 0);
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);
    clk_now = 12000000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    for (i = 0; i < 3u; i++)
    {
        clk_now = 12000000.0 + 10.0 * i;     /* 0, 10, 20 on line 0      */
        BUSTL_ACCESS(BUSTL_DSP, 100);
    }
    clk_now = 12000023.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 23             */
    clk_now = 12000024.0;                    /* 3 clocks after 20..21    */
    BUSTL_ACCESS(BUSTL_DSP, 100);
    for (i = 0; i < BUSTL_MAX_SPANS + 10u; i++)
    {
        clk_now = 12000034.0 + 10.0 * i;     /* 9 clocks apart, line 1   */
        BUSTL_ACCESS(BUSTL_DSP, 100);
    }
    clk_now += 100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->merged > 0
          && f->busy[BUSTL_DSP] == BUSTL_MAX_SPANS + 14u
          && busy_on_line(f, BUSTL_DSP, 0) == 3u
          && busy_on_line(f, BUSTL_DSP, 1) == BUSTL_MAX_SPANS + 11u,
          "cap: joins stay on one scanline");
    sum = 0;
    for (i = 0; f && i < f->nspans; i++)
        if (f->spans[i].master == BUSTL_DSP && f->spans[i].line == 0
            && f->spans[i].start + f->spans[i].len > 23u)
            sum++;
    check(f && sum == 0 && well_formed(f),
          "cap: no line 0 span runs past the line 1 start");

    /* ---- frame ownership at the boundary --------------------------------
     * A RISC can be ahead of the 68000 in the last slice: a charge whose own
     * clock is at or past the frame's end is the next frame's, whatever
     * span it would have merged into, whatever the cap, on that frame's
     * scanline. */
    bus_timeline_debug(0, 0, 0);
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);
    clk_now = 20000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    clk_now = 20095.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* 95..100                 */
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 5.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* GPU at 100, 68K at 95   */
    clk_ahead_master = -1;
    clk_now = 20100.0;
    BUSTL_END_FRAME();                       /* the frame ends at 100   */
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5 && count_master(f, BUSTL_GPU) == 1
          && span_is(find_span(f, BUSTL_GPU, 0), 95, 5, 5, 0),
          "boundary: an adjacent charge at the end is not merged into the frame");
    clk_now = 20200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5
          && span_is(find_span(f, BUSTL_GPU, 0), 0, 5, 5, 0),
          "boundary: it opens the next frame");

    /* An earlier span billed past the end, then a charge ahead of the end
     * queued right behind it: each stays with its own frame. */
    clk_now = 20290.0;
    BUSTL_ACCESS(BUSTL_GPU, 2000);           /* 90..110, own clock 90   */
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 15.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* own clock 105: 110..115 */
    clk_ahead_master = -1;
    clk_now = 20300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 20 && count_master(f, BUSTL_GPU) == 1
          && span_is(find_span(f, BUSTL_GPU, 0), 90, 20, 20, 0),
          "boundary: a charge ahead of the end is not merged into a span past it");
    clk_now = 20400.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5
          && span_is(find_span(f, BUSTL_GPU, 0), 10, 5, 5, 0),
          "boundary: it goes to the next frame, still queued behind it");

    /* At the span cap, a charge ahead of the end is not joined into this
     * frame's spans: it is the next frame's (which has room). */
    clk_now = 20400.0;
    for (i = 0; i < BUSTL_MAX_SPANS + 3u; i++)
    {
        clk_now = 20400.0 + 10.0 * i;
        BUSTL_ACCESS(BUSTL_DSP, 100);
    }
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 10.0;                        /* GPU at the frame's end   */
    BUSTL_ACCESS(BUSTL_GPU, 500);
    clk_ahead_master = -1;
    clk_now = 20400.0 + 10.0 * (BUSTL_MAX_SPANS + 3u);
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->merged > 0 && f->busy[BUSTL_GPU] == 0
          && f->busy[BUSTL_DSP] == BUSTL_MAX_SPANS + 3u,
          "boundary cap: only this frame's charges are joined and counted");
    clk_now += 100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->merged == 0 && f->busy[BUSTL_GPU] == 5
          && span_is(find_span(f, BUSTL_GPU, 0), 0, 5, 5, 0),
          "boundary cap: the next frame keeps it");

    /* The scanline of a charge ahead of the 68000 is known only once the
     * 68000 gets there: a range keeps it by the line it really lands on. */
    bus_timeline_debug(1, 0, 0);             /* line 0 only: restarts    */
    clk_now = 30000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(520);                     /* line 260 at 0            */
    clk_now = 30090.0;
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 10.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* own clock 100 = the end  */
    clk_ahead_master = -1;
    clk_now = 30100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 0 && f->window_clks == 0,
          "boundary range: nothing on line 0 in the ending frame");
    BUSTL_HALFLINE(0);                       /* next frame: line 0 at 0  */
    clk_now = 30200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5
          && span_is(find_span(f, BUSTL_GPU, 0), 0, 5, 5, 0),
          "boundary range: kept on the next frame's line 0, not dropped on line 260");

    /* Inside a frame too: a RISC past the 68000's slice lands on the
     * halfline that starts after the slice. */
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);
    clk_now = 31000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_now = 31090.0;
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 10.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* own clock 100            */
    clk_ahead_master = -1;
    clk_now = 31100.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 100            */
    clk_now = 31200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && span_is(find_span(f, BUSTL_GPU, 0), 100, 5, 5, 1),
          "line: a charge ahead of the 68000 gets the line it lands on");

    /* Idle spans start again at each scanline, so every line of the range
     * has a span starting on it (the window's ruler reads them). */
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_now = 31300.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 100            */
    clk_now = 31350.0;
    BUSTL_HALFLINE(3);                       /* line 1, 2nd half         */
    clk_now = 31400.0;
    BUSTL_HALFLINE(4);                       /* line 2 at 200            */
    clk_now = 31500.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && count_master(f, BUSTL_IDLE) == 3
          && span_is(find_span(f, BUSTL_IDLE, 0), 0, 100, 100, 0)
          && span_is(find_span(f, BUSTL_IDLE, 1), 100, 100, 100, 1)
          && span_is(find_span(f, BUSTL_IDLE, 2), 200, 100, 100, 2)
          && f->busy[BUSTL_IDLE] == 300,
          "idle: split at each scanline's start");
    check(f && well_formed(f), "idle: spans well formed");

    /* More charges past the 68000's clock than can wait for it (a master
     * billed far past it): the oldest are kept early, none is lost. */
    BUSTL_HALFLINE(0);
    for (i = 0; i < 200; i++)
        BUSTL_ACCESS(BUSTL_M68K, 1000);      /* 2000 clocks at one clock */
    clk_now = 31600.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_M68K] == 2000 && count_master(f, BUSTL_M68K) == 1
          && span_is(find_span(f, BUSTL_M68K, 0), 0, 2000, 2000, 0)
          && f->merged == 0,
          "overbill: a long wait for the 68000 loses nothing");

    /* Waiting charges are joined, never settled early.  The oldest
     * waiting charge, a GPU's whose own clock is the frame's end, still
     * goes to the next frame with 100 68K charges queued behind it (back
     * to back, so they wait as one). */
    clk_now = 31700.0;                       /* rel 100                  */
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 10.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* own clock 110 = the end  */
    clk_ahead_master = -1;
    for (i = 0; i < 100; i++)
        BUSTL_ACCESS(BUSTL_M68K, 800);       /* 100..900 at one clock    */
    clk_now = 31710.0;
    BUSTL_END_FRAME();                       /* the frame ends at 110    */
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 0 && f->busy[BUSTL_M68K] == 800
          && span_is(find_span(f, BUSTL_M68K, 0), 100, 800, 800, 0),
          "waiting: the oldest charge, at the end, is not settled into the frame");
    clk_now = 31810.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5 && f->busy[BUSTL_M68K] == 0
          && span_is(find_span(f, BUSTL_GPU, 0), 0, 5, 5, 0),
          "waiting: it opens the next frame");

    /* Charges each at their own clock, all past the end, more than the
     * queue holds: joined while they wait, all go to the next frame. */
    nq = BUSTL_PEND_MAX + 6u;
    clk_now = 31900.0;                       /* rel 90                   */
    clk_ahead_master = BUSTL_GPU;
    for (i = 0; i < nq; i++)
    {
        clk_ahead = 10.0 + 6.0 * i;
        BUSTL_ACCESS(BUSTL_GPU, 500);        /* 100 + 6i, 5 clocks each  */
    }
    clk_ahead_master = -1;
    clk_now = 31910.0;
    BUSTL_END_FRAME();                       /* the frame ends at 100    */
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 0, "queue full, all past the end: none in this frame");
    clk_now = 31910.0 + 6.0 * nq + 100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 5u * nq && find_span(f, BUSTL_GPU, 0)
          && find_span(f, BUSTL_GPU, 0)->start == 0 && well_formed(f) && idle_disjoint(f),
          "queue full, all past the end: all in the next frame");
    check(f && f->merged > 0,
          "queue full: charges joined across a gap are counted as merged");

    /* The same across the end: joined charges on both sides of it are cut
     * there, and no clock is lost or counted twice. */
    clk_now += 60.0;                         /* rel 60                   */
    clk_ahead_master = BUSTL_GPU;
    for (i = 0; i < nq; i++)
    {
        clk_ahead = 10.0 + 6.0 * i;
        BUSTL_ACCESS(BUSTL_GPU, 500);        /* 70 + 6i                  */
    }
    clk_ahead_master = -1;
    clk_now += 140.0;
    BUSTL_END_FRAME();                       /* the frame ends at 200    */
    f = bus_timeline_last();
    sum = f ? (uint32_t)f->busy[BUSTL_GPU] : 0;
    check(f && sum > 0 && sum < 5u * nq && well_formed(f) && idle_disjoint(f),
          "queue full, across the end: part in this frame");
    clk_now += 6.0 * nq + 100.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && sum + f->busy[BUSTL_GPU] == 5u * nq && well_formed(f),
          "queue full, across the end: the rest in the next, nothing lost");

    /* Two charges joined under queue pressure, one each side of the end:
     * each frame keeps its own billed clocks, and the join is counted in
     * `merged` once. */
    pressure_across_end(5, pq);
    check(pq[0] == 5 && pq[2] == 5,
          "queue full, joined across the end: each frame keeps its 5 clocks");
    pressure_across_end(10, pq);
    check(pq[0] == 5 && pq[2] == 10,
          "queue full, joined across the end: 5 in this frame, 10 in the next");
    check(pq[1] == 1 && pq[3] == 0,
          "queue full, joined across the end: the join is counted once");

    /* A range counts only its own clocks: a charge that runs into it from
     * the line before, or out of it into the line after, is cut at the
     * range's edges. */
    bus_timeline_debug(1, 1, 1);             /* line 1 only: restarts    */
    clk_now = 40000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_now = 40090.0;
    BUSTL_ACCESS(BUSTL_DSP, 2000);           /* 90..110                  */
    clk_now = 40100.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 100            */
    clk_now = 40190.0;
    bus_timeline_blit(BUSTL_M68K, 30);       /* 190..220                 */
    clk_now = 40200.0;
    BUSTL_HALFLINE(4);                       /* line 2 at 200            */
    clk_now = 40300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->window_start == 100 && f->window_clks == 100
          && f->busy[BUSTL_DSP] == 10 && count_master(f, BUSTL_DSP) == 1
          && span_is(find_span(f, BUSTL_DSP, 0), 100, 10, 10, 1),
          "range edge: a charge from the line before counts from the range's start");
    check(f && f->busy[BUSTL_BLITTER] == 10 && count_master(f, BUSTL_BLITTER) == 1
          && span_is(find_span(f, BUSTL_BLITTER, 0), 190, 10, 10, 1),
          "range edge: a charge into the line after counts to the range's end");
    check(f && f->busy[BUSTL_IDLE] == 80 && idle_disjoint(f) && well_formed(f),
          "range edge: idle is the rest of the range");
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_now = 40350.0;
    BUSTL_ACCESS(BUSTL_GPU, 20000);          /* 50..250                  */
    clk_now = 40400.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 100            */
    clk_now = 40500.0;
    BUSTL_HALFLINE(4);                       /* line 2 at 200            */
    clk_now = 40600.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->window_clks == 100 && f->busy[BUSTL_GPU] == 100
          && span_is(find_span(f, BUSTL_GPU, 0), 100, 100, 100, 1)
          && f->busy[BUSTL_IDLE] == 0,
          "range edge: a charge across the whole range counts the range only");

    /* A charge across a scanline's start is two spans, one a line: the
     * second line's span starts on its first clock. */
    bus_timeline_debug(1, 0, BUSTL_MAX_LINE);   /* whole frame: restarts */
    clk_now = 50000.0;
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_now = 50090.0;
    BUSTL_ACCESS(BUSTL_DSP, 2000);           /* 90..110                  */
    clk_now = 50100.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 100            */
    clk_now = 50200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && count_master(f, BUSTL_DSP) == 2
          && span_is(find_span(f, BUSTL_DSP, 0), 90, 10, 10, 0)
          && span_is(find_span(f, BUSTL_DSP, 1), 100, 10, 10, 1)
          && well_formed(f),
          "line split: a charge across a line's start is not merged back into one span");

    /* Many separate charges past the 68000's clock (more than the queue
     * used to hold) on both sides of a scanline's start: each keeps its
     * place, so each line is billed exactly its own. */
    BUSTL_HALFLINE(0);                       /* line 0 at 0              */
    clk_ahead_master = BUSTL_GPU;
    for (i = 0; i < 1000; i++)
    {
        clk_ahead = 10.0 + 2.0 * i;
        BUSTL_ACCESS(BUSTL_GPU, 100);        /* 1 clock at 10 + 2i       */
    }
    clk_ahead_master = -1;
    clk_now = 51200.0;
    BUSTL_HALFLINE(2);                       /* line 1 at 1000           */
    clk_now = 53200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_GPU] == 1000
          && busy_on_line(f, BUSTL_GPU, 0) == 495
          && busy_on_line(f, BUSTL_GPU, 1) == 505 && f->merged == 0,
          "waiting charges: each line billed its own clocks");
    check(f && count_master(f, BUSTL_GPU) == 2
          && span_is(find_span(f, BUSTL_GPU, 0), 10, 989, 495, 0)
          && span_is(find_span(f, BUSTL_GPU, 1), 1000, 1009, 505, 1),
          "waiting charges: line 1's span starts on its first charge");

    /* Fractional measured waits add up over a frame: 100 accesses of 2.83
     * clocks are 283 clocks, not 100 rounded to 3. */
    BUSTL_HALFLINE(0);
    for (i = 0; i < 100; i++)
    {
        clk_now = 53200.0 + 10.0 * i;
        BUSTL_ACCESS(BUSTL_M68K, 283);
    }
    clk_now = 55200.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->busy[BUSTL_M68K] == 283 && well_formed(f),
          "fractions: hundredths carry from access to access");

    /* A shorter refresh period mid-frame: the arbiter keeps the carry it
     * built under the long period, so refreshes are overdue when the next
     * window starts.  They are placed from the window's start, never
     * wrapped billions of clocks away. */
    bus_arbiter_update_memcon2(0x3FCC);      /* refrate 15: period 1024  */
    busArbiter.refresh_clk_carry = 0;
    BUSTL_HALFLINE(0);
    clk_now = 56200.0;
    check(bus_arbiter_refresh_clocks(1000) == 0
          && busArbiter.refresh_clk_carry == 1000,
          "refrate change: 1000 clocks carried under period 1024");
    bus_arbiter_update_memcon2(0x31CC);      /* refrate 1: period 128    */
    clk_now = 56300.0;
    a0 = bus_arbiter_refresh_clocks(100);    /* 1100 / 128: 8 refreshes  */
    clk_now = 56400.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    sum = 0;
    nq = 0;
    for (i = 0; f && i < f->nspans; i++)
        if (f->spans[i].master == BUSTL_REFRESH)
        {
            sum += f->spans[i].busy;
            if (f->spans[i].start >= 1000 && f->spans[i].start < 1100)
                nq++;
        }
    check(f && a0 > 0 && sum == a0
          && nq == (uint32_t)count_master(f, BUSTL_REFRESH) && nq > 0
          && well_formed(f),
          "refrate change: overdue refreshes land in their window");
    bus_arbiter_update_memcon2(0x35CC);

#ifdef TEST_FSIZE_LIMIT
    /* A write that fails part way leaves the file empty, not a partial
     * timeline that reads as a whole one (vjbench publishes a nonempty
     * file as the core's export). */
    {
        struct rlimit old_lim, lim;
        int wc = -1, wj = -1;
        long sc = -2, sj = -2;
        if (f && f->nspans > 2 && getrlimit(RLIMIT_FSIZE, &old_lim) == 0)
        {
            void (*old_sig)(int) = signal(SIGXFSZ, SIG_IGN);
            lim = old_lim;
            lim.rlim_cur = 48;
            if (setrlimit(RLIMIT_FSIZE, &lim) == 0)
            {
                wc = bus_timeline_write_csv(f, csv);
                wj = bus_timeline_write_json(f, json);
                setrlimit(RLIMIT_FSIZE, &old_lim);
                sc = file_size(csv);
                sj = file_size(json);
            }
            signal(SIGXFSZ, old_sig);
        }
        check(wc == 0 && wj == 0 && sc == 0 && sj == 0,
              "a write that fails part way leaves the file empty");
    }
#endif

    /* ---- savestate load ----------------------------------------------- */
    /* A load moves the clock (here back): the frame in progress, a charge
     * still waiting and the rows' cursors are the old timeline's, so the
     * next frame is recorded from scratch as frame 1. */
    bus_timeline_shutdown();
    memset(&req, 0, sizeof(req));
    req.on = 1;
    req.capture_frame = 0;
    req.last_line = BUSTL_MAX_LINE;
    clk_now = 10000.0;
    bus_timeline_configure(&req, count_log);
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    clk_now = 10300.0;
    BUSTL_END_FRAME();
    clk_ahead_master = BUSTL_GPU;
    clk_ahead = 50.0;
    BUSTL_ACCESS(BUSTL_GPU, 500);            /* waits: own clock 10350  */
    clk_ahead_master = -1;
    for (i = 0; i < 10; i++)
        BUSTL_ACCESS(BUSTL_M68K, 1000);      /* M68K row runs to 10400  */
    clk_now = 5000.0;                        /* the loaded state's clock */
    bus_timeline_state_loaded();
    check(busTimelineOn == 1 && bus_timeline_last() == NULL,
          "state load: still on, the old frame is dropped");
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_M68K, 800);           /* 0..8                     */
    clk_now = 5300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(f && f->frame == 1 && f->frame_clks == 300
          && count_master(f, BUSTL_GPU) == 0 && f->busy[BUSTL_GPU] == 0
          && count_master(f, BUSTL_M68K) == 1
          && span_is(find_span(f, BUSTL_M68K, 0), 0, 8, 8, 0)
          && f->busy[BUSTL_M68K] == 8 && well_formed(f),
          "state load: the next frame holds only its own charges");

    /* Repeated restores between frames must not starve a numbered capture.
     * Interrupt the target itself and retry it on the restored clock. */
    req.capture_frame = 3;
    bus_timeline_configure(&req, count_log);
    for (i = 0; i < 2; i++)
    {
        BUSTL_BEGIN_FRAME();
        clk_now += 300.0;
        BUSTL_END_FRAME();
        clk_now = 5000.0;
        bus_timeline_state_loaded();
    }
    BUSTL_BEGIN_FRAME();
    BUSTL_ACCESS(BUSTL_GPU, 500);
    bus_timeline_state_loaded();
    BUSTL_END_FRAME();                       /* partial frame, ignored */
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_M68K, 800);
    clk_now += 300.0;
    BUSTL_END_FRAME();
    f = bus_timeline_last();
    check(!busTimelineOn && f && f->frame == 3 && f->frame_clks == 300
          && f->busy[BUSTL_GPU] == 0 && f->busy[BUSTL_M68K] == 8
          && well_formed(f),
          "state load: frame 3 completes across restores without stale charges");

    /* Changing only the counting policy arms a fresh request. */
    req.restart_on_load = 1;
    bus_timeline_configure(&req, count_log);
    for (i = 0; i < 4; i++)
    {
        if (i == 1)
            bus_timeline_state_loaded();
        BUSTL_BEGIN_FRAME();
        clk_now += 300.0;
        BUSTL_END_FRAME();
        if (i == 2)
            check(busTimelineOn && !bus_timeline_last(),
                  "since_load: two whole frames since restore");
    }
    f = bus_timeline_last();
    check(!busTimelineOn && f && f->frame == 3,
          "since_load: captures the third frame after restore");
    req.restart_on_load = 0;

    /* A finished frame-N capture stays finished: a load after it does not
     * record or write the files again. */
    bus_timeline_shutdown();
    remove(csv);
    remove(json);
    req.capture_frame = 1;
    req.csv_path = csv;
    req.json_path = json;
    clk_now = 11000.0;
    bus_timeline_configure(&req, count_log);
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_M68K, 800);
    clk_now = 11300.0;
    BUSTL_END_FRAME();
    check(busTimelineOn == 0 && file_size(csv) > 0 && file_size(json) > 0,
          "state load after capture: frame 1 written, recording off");
    remove(csv);
    remove(json);
    clk_now = 5000.0;
    bus_timeline_state_loaded();
    check(busTimelineOn == 0, "state load after capture: stays off");
    BUSTL_BEGIN_FRAME();
    BUSTL_HALFLINE(0);
    BUSTL_ACCESS(BUSTL_M68K, 800);
    clk_now = 5300.0;
    BUSTL_END_FRAME();
    check(file_size(csv) < 0 && file_size(json) < 0,
          "state load after capture: the files are not written again");
    req.csv_path = NULL;
    req.json_path = NULL;

    /* ---- off again ---------------------------------------------------- */
    bus_timeline_shutdown();
    check(busTimelineOn == 0 && busTimelineActive == 0 && bus_timeline_last() == NULL,
          "shutdown: off, buffers freed");
    req.capture_frame = 0;
    req.csv_path = NULL;
    req.json_path = NULL;
    bus_timeline_configure(&req, count_log);
    check(busTimelineOn == 1, "shutdown forgets the finished request");
    bus_timeline_configure(NULL, count_log);
    check(busTimelineOn == 0, "configure(NULL) withdraws the request");
    check(bus_timeline_write_csv(NULL, csv) == 0
          && bus_timeline_write_json(NULL, "") == 0,
          "writers refuse a missing frame or path");

    remove(csv);
    remove(json);
    printf("%d passed, %d failed\n", passes, fails);
    return fails ? 1 : 0;
}
