/* test/tools/vjbench.c -- headless benchmark for CI: one JSON object per run.
 *
 * Boots a ROM (optionally driven by scripted --press input), runs --warmup
 * frames unmeasured, then measures --frames frames and prints ONE JSON
 * object.  Schema, field by field: docs/headless-benchmark.md.
 *
 * Two kinds of numbers, kept apart on purpose:
 *   - EMULATED (everything outside "host"): game frame rate from the video
 *     output, and the bus profiler's per-chip bus time.  The emulation is
 *     deterministic, so these are the same on every host and every run.
 *   - HOST (the "host" object): wall-clock cost of retro_run().  These
 *     depend on the machine and its load; never compare them across hosts.
 *
 * Bus numbers come from the core's bus profiler (docs/bus-profiler.md).
 * The tool sets VJ_BUS_PROFILE to a temp file before the core loads (or
 * uses the path already in the environment), then reads the per-frame
 * lines back after the game unloads and aggregates the MEASURED frames
 * only -- the profiler's own closing summary also covers the warmup.
 * The profiler reads zero unless DRAM Timing is on, so the core option
 * virtualjaguar_dram_timing defaults to "measured" here unless the caller
 * passes their own --option virtualjaguar_dram_timing=...
 *
 * --timeline-frame N records the bus ownership timeline of run frame N
 * (numbered like --press: 1 = the first frame, warmup included) to
 * --timeline-csv and/or --timeline-json, through the VJ_BUS_TIMELINE_*
 * environment variables (docs/bus-timeline.md).  The timeline only
 * observes, so every other number, and "video_hash", is the same with it
 * or without it.
 *
 * Needs only the retro_* ABI: works with a plain `make` core and with a
 * TEST_EXPORTS=1 core alike.
 *
 * Build:
 *   make test/tools/vjbench
 *   (or: cc -O2 -Wall -std=c99 -I. -Itest -I./libretro-common/include \
 *        -o test/tools/vjbench test/tools/vjbench.c \
 *        test/harness/harness.c src/core/crc32.c -ldl -lm)
 *
 * Run:
 *   test/tools/vjbench ./virtualjaguar_libretro.so test/roms/yarc.j64 \
 *      --warmup 300 --frames 600 --press 120:b:5 --out yarc.json
 *
 * Exit: 0 and a JSON object on success; 1 with a message on stderr (and no
 * JSON) when the ROM does not load or the run cannot be measured; 2 on a
 * usage error.
 */

/* mkstemp()/setenv() are POSIX and realpath() is XSI; glibc hides them
 * under -std=c99. _XOPEN_SOURCE 700 also sets _POSIX_C_SOURCE 200809L. */
#if !defined(__APPLE__) && !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#if !defined(__APPLE__) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../harness/harness.h"
#include "../../libretro-common/include/libretro.h"
#include "../../src/core/crc32.h"

#define VJBENCH_SCHEMA_VERSION 1
#define DRAM_TIMING_KEY "virtualjaguar_dram_timing"
#define DEFAULT_WARMUP 60
#define MAX_PRESS HARNESS_MAX_INPUT_EVENTS

/* Bus profiler categories, as named in its JSON (docs/bus-profiler.md). */
enum
{
    C_WAIT_ROM, C_WAIT_DRAM, C_WAIT_IO, C_GPU_BUS, C_DSP_BUS, C_OP_HOLD,
    C_REFRESH_HOLD, C_RISC_HOLD, C_BLIT_HOLD, C_BLIT_GPU_WAIT, C_STALLED,
    C__N
};

static const char *const cat_names[C__N] =
{
    "m68k_wait_rom", "m68k_wait_dram", "m68k_wait_io", "gpu_bus", "dsp_bus",
    "op_hold", "refresh_hold", "risc_hold", "blit_hold", "blit_gpu_wait",
    "m68k_stalled"
};

typedef struct
{
    unsigned frames;              /* measured frames found in the profile   */
    double   frame_clks;          /* sums over the measured frames          */
    double   clks[C__N];
    double   count[C__N];
    double   clks_max[C__N];      /* largest single-frame value             */
    double   stalled_pct_worst;   /* largest single-frame 68K stall share   */
    unsigned stalled_worst_frame; /* run frame number (1-based) of it       */
    double   worst_line_clks;
    unsigned worst_line;
    unsigned worst_line_frame;
} bus_totals;

/* Video state shared with the video callback. */
typedef struct
{
    uint64_t hash;        /* hash of the frame presented this retro_run     */
    int      presented;   /* a non-duped frame arrived this retro_run       */
    uint64_t hash_ticks;  /* host time spent hashing, to subtract           */
} video_state;

static void usage(void)
{
    fprintf(stderr,
        "usage: vjbench <core.so|.dylib|.dll> <rom> [options]\n"
        "  --frames N        frames to measure (default 300)\n"
        "  --warmup N        frames to run before measuring (default %d)\n"
        "  --out FILE        write the JSON there instead of stdout\n"
        "  --press F:BTN[:HOLD]  scripted input, repeatable; F counts from\n"
        "                    the first frame of the run, warmup included\n"
        "  --option K=V      core option, repeatable\n"
        "  --load-state F    restore a save state after the ROM loads\n"
        "  --bios            boot through the BIOS\n"
        "  --system-dir DIR  where the BIOS is looked up (default /tmp)\n"
        "  --timeline-frame N    record the bus ownership timeline of run\n"
        "                    frame N (numbered like --press)\n"
        "  --timeline-csv FILE   write it as CSV (needs --timeline-frame)\n"
        "  --timeline-json FILE  write it as JSON (needs --timeline-frame)\n"
        "  --timeline-lines A:B  only scanlines A to B (default all)\n"
        "Schema: docs/headless-benchmark.md\n",
        DEFAULT_WARMUP);
}

/* Largest frame count or frame number a flag may carry.  Two of them
 * still add up inside an unsigned. */
#define MAX_COUNT 100000000L

/* A whole decimal number in [lo, MAX_COUNT], nothing before or after it. */
static int parse_count(const char *s, size_t len, long lo, unsigned *out)
{
    long v = 0;
    size_t k;

    if (len == 0 || len > 9)
        return 0;
    for (k = 0; k < len; k++)
    {
        if (s[k] < '0' || s[k] > '9')
            return 0;
        v = v * 10 + (s[k] - '0');
    }
    if (v < lo || v > MAX_COUNT)
        return 0;
    if (out)
        *out = (unsigned)v;
    return 1;
}

/* FRAME:BUTTON[:HOLD] with whole numbers.  The harness reads the numbers
 * with atoi, so "nope:a" would press at frame 0.  It checks the button
 * name itself, and keeps only 63 characters of the spec. */
static int press_ok(const char *spec)
{
    const char *btn = strchr(spec, ':');
    const char *hold;

    if (!btn || strlen(spec) > 63
        || !parse_count(spec, (size_t)(btn - spec), 0, NULL))
        return 0;
    btn++;
    hold = strchr(btn, ':');
    if (hold == btn || !*btn)
        return 0;
    return !hold || parse_count(hold + 1, strlen(hold + 1), 1, NULL);
}

/* FNV-1a over the visible pixels (X byte masked off), seeded with the
 * frame size so a resolution change always counts as a new image. */
static void on_video(void *userdata, const void *data, unsigned width,
                     unsigned height, size_t pitch)
{
    video_state *vs = (video_state *)userdata;
    uint64_t t0, h = 1469598103934665603ULL;
    unsigned x, y;

    if (!data)
        return;   /* duped frame: the previous image is shown again */
    t0 = harness_time_now();
    h = (h ^ width) * 1099511628211ULL;
    h = (h ^ height) * 1099511628211ULL;
    for (y = 0; y < height; y++)
    {
        const uint8_t *row = (const uint8_t *)data + (size_t)y * pitch;
        for (x = 0; x < width; x++)
        {
            uint32_t px;
            memcpy(&px, row + (size_t)x * 4, 4);
            h = (h ^ (px & 0x00FFFFFFu)) * 1099511628211ULL;
        }
    }
    vs->hash = h;
    vs->presented = 1;
    vs->hash_ticks += harness_time_now() - t0;
}

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

/* Nearest-rank percentile of a sorted array. */
static double percentile(const double *sorted, unsigned n, double p)
{
    unsigned rank = (unsigned)(p * (double)n + 0.999999);
    if (rank < 1) rank = 1;
    if (rank > n) rank = n;
    return sorted[rank - 1];
}

static void json_string(FILE *out, const char *s)
{
    fputc('"', out);
    for (; s && *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c < 0x20)
            fprintf(out, "\\u%04x", c);
        else
            fputc(c, out);
    }
    fputc('"', out);
}

static const char *base_name(const char *path)
{
    const char *a = strrchr(path, '/');
    const char *b = strrchr(path, '\\');
    if (b && (!a || b > a)) a = b;
    return a ? a + 1 : path;
}

/* CRC-32 and size of the ROM file as given (the same CRC the core uses). */
static int rom_identity(const char *path, uint32_t *crc, unsigned long *size)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long len;

    if (!f)
        return 0;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) <= 0)
    {
        fclose(f);
        return 0;
    }
    rewind(f);
    buf = (unsigned char *)malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len)
    {
        free(buf);
        fclose(f);
        return 0;
    }
    fclose(f);
    *crc = (uint32_t)crc32_calcCheckSum(buf, (unsigned int)len);
    *size = (unsigned long)len;
    free(buf);
    return 1;
}

/* Read "key":<number> between `from` and `end`.  The quotes and colon are
 * part of the match, so "m68k_stalled" never hits "m68k_stalled_pct". */
static int json_num(const char *from, const char *end, const char *key,
                    double *out)
{
    char pat[64];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(from, pat);
    if (!p || (end && p >= end))
        return 0;
    *out = strtod(p + strlen(pat), NULL);
    return 1;
}

/* Aggregate the bus profile's per-frame lines for the measured frames:
 * every per-frame line after the first `warmup` of them.  Returns 0 with a
 * message on stderr when the file is missing, empty or not as documented. */
static int read_bus_profile(const char *path, unsigned warmup,
                            unsigned frames, bus_totals *bt)
{
    FILE *f = fopen(path, "r");
    char line[4096];
    unsigned seen = 0;

    memset(bt, 0, sizeof(*bt));
    if (!f)
    {
        fprintf(stderr, "vjbench: the core wrote no bus profile to '%s' -- "
                        "it needs a core with the bus profiler "
                        "(docs/bus-profiler.md)\n", path);
        return 0;
    }
    while (fgets(line, sizeof(line), f))
    {
        const char *clks, *clks_end, *cnt, *cnt_end;
        double frame_clks, v, pct, wl = 0.0, wlc = 0.0;
        int c;

        if (!strchr(line, '\n') && !feof(f))
        {
            fprintf(stderr, "vjbench: bus profile line too long\n");
            fclose(f);
            return 0;
        }
        if (strstr(line, "\"summary\":true"))
            continue;
        if (seen++ < warmup)
            continue;
        if (bt->frames >= frames)
            continue;

        clks = strstr(line, "\"clks\":{");
        cnt = strstr(line, "\"count\":{");
        clks_end = clks ? strchr(clks, '}') : NULL;
        cnt_end = cnt ? strchr(cnt, '}') : NULL;
        if (!clks_end || !cnt_end
            || !json_num(line, NULL, "frame_clks", &frame_clks))
        {
            fprintf(stderr, "vjbench: bus profile frame line %u is not in "
                            "the documented format\n", seen);
            fclose(f);
            return 0;
        }
        bt->frames++;
        bt->frame_clks += frame_clks;
        for (c = 0; c < C__N; c++)
        {
            if (!json_num(clks, clks_end, cat_names[c], &v))
            {
                fprintf(stderr, "vjbench: bus profile has no clks.%s\n",
                        cat_names[c]);
                fclose(f);
                return 0;
            }
            bt->clks[c] += v;
            if (v > bt->clks_max[c])
                bt->clks_max[c] = v;
            if (c == C_STALLED)
            {
                pct = frame_clks > 0.0 ? v * 100.0 / frame_clks : 0.0;
                if (pct > bt->stalled_pct_worst)
                {
                    bt->stalled_pct_worst = pct;
                    bt->stalled_worst_frame = seen;
                }
            }
            if (!json_num(cnt, cnt_end, cat_names[c], &v))
            {
                fprintf(stderr, "vjbench: bus profile has no count.%s\n",
                        cat_names[c]);
                fclose(f);
                return 0;
            }
            bt->count[c] += v;
        }
        if (json_num(cnt_end, NULL, "worst_line", &wl)
            && json_num(cnt_end, NULL, "worst_line_clks", &wlc)
            && wlc > bt->worst_line_clks)
        {
            bt->worst_line_clks = wlc;
            bt->worst_line = (unsigned)wl;
            bt->worst_line_frame = seen;
        }
    }
    fclose(f);
    if (bt->frames != frames)
    {
        fprintf(stderr, "vjbench: bus profile has %u measured frame line(s), "
                        "expected %u (%u lines in all) -- is this core built "
                        "with the bus profiler (docs/bus-profiler.md)?\n",
                bt->frames, frames, seen);
        return 0;
    }
    return 1;
}

static double share_pct(double clks, double frame_clks)
{
    return frame_clks > 0.0 ? clks * 100.0 / frame_clks : 0.0;
}

static void write_bus(FILE *out, const bus_totals *bt)
{
    static const int holders[4] =
        { C_OP_HOLD, C_REFRESH_HOLD, C_RISC_HOLD, C_BLIT_HOLD };
    static const char *const holder_names[4] =
        { "op", "refresh", "risc", "blitter" };
    double n = (double)bt->frames, fc = bt->frame_clks, best = 0.0;
    int c, top = -1;

    for (c = 0; c < 4; c++)
    {
        if (bt->clks[holders[c]] > best)
        {
            best = bt->clks[holders[c]];
            top = c;
        }
    }
    fprintf(out, "\"bus\":{\"frames\":%u,\"frame_clks_avg\":%.1f,\n",
            bt->frames, fc / n);
    fprintf(out, "  \"share_pct\":{\"op\":%.3f,\"blitter\":%.3f,"
                 "\"gpu\":%.3f,\"dsp\":%.3f,\"refresh\":%.3f,"
                 "\"m68k_wait\":%.3f},\n",
            share_pct(bt->clks[C_OP_HOLD], fc),
            share_pct(bt->clks[C_BLIT_HOLD], fc),
            share_pct(bt->clks[C_GPU_BUS], fc),
            share_pct(bt->clks[C_DSP_BUS], fc),
            share_pct(bt->clks[C_REFRESH_HOLD], fc),
            share_pct(bt->clks[C_WAIT_ROM] + bt->clks[C_WAIT_DRAM]
                      + bt->clks[C_WAIT_IO], fc));
    fprintf(out, "  \"m68k_stalled_pct\":%.3f,"
                 "\"m68k_stalled_pct_worst\":%.3f,"
                 "\"m68k_stalled_worst_frame\":%u,\n",
            share_pct(bt->clks[C_STALLED], fc), bt->stalled_pct_worst,
            bt->stalled_worst_frame);
    fprintf(out, "  \"top_holder\":");
    if (top >= 0)
        fprintf(out, "\"%s\"", holder_names[top]);
    else
        fprintf(out, "null");
    fprintf(out, ",\"worst_line\":%u,\"worst_line_clks\":%.0f,"
                 "\"worst_line_frame\":%u,\n",
            bt->worst_line, bt->worst_line_clks, bt->worst_line_frame);
    fprintf(out, "  \"clks_avg\":{");
    for (c = 0; c < C__N; c++)
        fprintf(out, "%s\"%s\":%.1f", c ? "," : "", cat_names[c],
                bt->clks[c] / n);
    fprintf(out, "},\n  \"clks_max\":{");
    for (c = 0; c < C__N; c++)
        fprintf(out, "%s\"%s\":%.0f", c ? "," : "", cat_names[c],
                bt->clks_max[c]);
    fprintf(out, "},\n  \"count\":{");
    for (c = 0; c < C__N; c++)
        fprintf(out, "%s\"%s\":%.0f", c ? "," : "", cat_names[c],
                bt->count[c]);
    fprintf(out, "}}");
}

/* An absolute spelling of PATH, with symlinks resolved, in OUT: the
 * path's own when it exists, else its directory's plus its last part.
 * Two spellings of one file ("t.csv", "./t.csv", a linked directory)
 * then compare equal. */
static void canon_path(const char *path, char *out, size_t max)
{
#ifdef _WIN32
    snprintf(out, max, "%s", path);
#else
    const char *slash = strrchr(path, '/');
    char *r = realpath(path, NULL);
    char *dir;
    size_t dl;

    if (r)
    {
        snprintf(out, max, "%s", r);
        free(r);
        return;
    }
    dl = slash ? (size_t)(slash - path) : 0;
    dir = (char *)malloc(dl + 2);
    if (!dir)
    {
        snprintf(out, max, "%s", path);
        return;
    }
    if (!slash)
        strcpy(dir, ".");
    else if (dl == 0)
        strcpy(dir, "/");
    else
    {
        memcpy(dir, path, dl);
        dir[dl] = '\0';
    }
    r = realpath(dir, NULL);
    free(dir);
    if (r)
    {
        snprintf(out, max, "%s/%s", strcmp(r, "/") ? r : "",
                 slash ? slash + 1 : path);
        free(r);
    }
    else
        snprintf(out, max, "%s", path);
#endif
}

/* Nonzero when A and B name the same file, or would once created. */
static int same_file(const char *a, const char *b)
{
    static char ca[4096], cb[4096];
#ifndef _WIN32
    struct stat sa, sb;
    /* Two names of one existing file (a hard link included). */
    if (stat(a, &sa) == 0 && stat(b, &sb) == 0)
        return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#endif
    canon_path(a, ca, sizeof(ca));
    canon_path(b, cb, sizeof(cb));
    return !strcmp(ca, cb);
}

/* The core writes the timeline to a fresh temp file beside each requested
 * one; it replaces the requested file only once this run is known to have
 * written it, so a failed run leaves an earlier export alone and a stale
 * one never passes for this run's. */
static char *tl_csv_tmp = NULL, *tl_json_tmp = NULL;

static void tl_tmp_drop(void)
{
    if (tl_csv_tmp)
        remove(tl_csv_tmp);
    if (tl_json_tmp)
        remove(tl_json_tmp);
    free(tl_csv_tmp);
    free(tl_json_tmp);
    tl_csv_tmp = tl_json_tmp = NULL;
}

/* A new empty file named PATH.XXXXXX, its name malloc'd; NULL on error. */
static char *tl_tmp_make(const char *path)
{
    size_t n = strlen(path) + 8;
    char *t = (char *)malloc(n);
    int tfd;
    if (!t)
        return NULL;
    snprintf(t, n, "%s.XXXXXX", path);
    tfd = mkstemp(t);
    if (tfd < 0)
    {
        free(t);
        return NULL;
    }
    close(tfd);
    return t;
}

/* Nonzero when the core wrote TMP whole: mkstemp left it empty, every
 * timeline file has at least a header, and a write that fails part way
 * leaves the file empty again (bus_timeline_write_csv/_json). */
static int tl_tmp_written(const char *tmp)
{
    struct stat st;
    return stat(tmp, &st) == 0 && st.st_size > 0;
}

static char **hargv_mem = NULL;

static void hargv_free(void)
{
    free(hargv_mem);
    hargv_mem = NULL;
}

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    video_state vs;
    bus_totals bt;
    struct retro_system_info sysinfo;
    struct retro_system_av_info avinfo;
    void (*get_sysinfo)(struct retro_system_info *);
    void (*get_avinfo)(struct retro_system_av_info *);
    const char *press[MAX_PRESS];
    const char *out_path = NULL, *env_profile, *dram_timing = NULL;
    const char *tl_csv = NULL, *tl_json = NULL, *tl_lines = NULL;
    unsigned tl_frame = 0;
    uint64_t video_hash = 1469598103934665603ULL;
    const char *tmpdir;
    char profile_path[1024];
    char core_name[128], core_version[128];
    char **hargv;
    double *ms = NULL, *sorted = NULL;
    double refresh_hz, ms_sum = 0.0, ms_worst = 0.0, game_seconds;
    uint64_t prev_hash = 0;
    uint32_t rom_crc = 0;
    unsigned long rom_size = 0;
    unsigned num_press = 0, warmup = DEFAULT_WARMUP, i, total;
    unsigned unique = 0, runs = 0, run_len = 0, run_worst = 0;
    int have_prev = 0, own_profile = 0, hargc = 0, positionals = 0, a, fd;
    FILE *out;

    /* Take our own flags out before the harness sees argv: it skips flags
     * it does not know but would read their values as positionals. */
    hargv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!hargv)
        return 1;
    hargv_mem = hargv;
    atexit(hargv_free);   /* main has many exits */
    hargv[hargc++] = argv[0];
    for (a = 1; a < argc; a++)
    {
        const char *arg = argv[a], *val;

        if (!strcmp(arg, "--help") || !strcmp(arg, "-h"))
        {
            usage();
            return 0;
        }
        if (!strcmp(arg, "--bios"))
        {
            hargv[hargc++] = argv[a];
            continue;
        }
        if (arg[0] != '-')
        {
            /* The core and the ROM.  The harness drops a third one. */
            if (++positionals > 2)
            {
                fprintf(stderr, "vjbench: unexpected argument '%s'\n", arg);
                usage();
                return 2;
            }
            hargv[hargc++] = argv[a];
            continue;
        }
        /* Every other flag takes a value.  The harness skips a flag it
         * does not know and drops one with no value, so a typo would
         * still print a result, of a different run: refuse it here. */
        if (strcmp(arg, "--warmup") && strcmp(arg, "--out")
            && strcmp(arg, "--frames") && strcmp(arg, "--press")
            && strcmp(arg, "--option") && strcmp(arg, "--load-state")
            && strcmp(arg, "--system-dir") && strcmp(arg, "--timeline-frame")
            && strcmp(arg, "--timeline-csv") && strcmp(arg, "--timeline-json")
            && strcmp(arg, "--timeline-lines"))
        {
            fprintf(stderr, "vjbench: unknown option '%s'\n", arg);
            usage();
            return 2;
        }
        if (a + 1 >= argc)
        {
            fprintf(stderr, "vjbench: %s needs a value\n", arg);
            usage();
            return 2;
        }
        val = argv[++a];
        if (!strcmp(arg, "--out"))
        {
            out_path = val;
            continue;
        }
        /* The timeline flags are ours alone: the core reads them from
         * the environment, set below. */
        if (!strcmp(arg, "--timeline-frame"))
        {
            if (!parse_count(val, strlen(val), 1, &tl_frame))
            {
                fprintf(stderr, "vjbench: bad --timeline-frame '%s'\n", val);
                return 2;
            }
            continue;
        }
        if (!strcmp(arg, "--timeline-csv") || !strcmp(arg, "--timeline-json"))
        {
            if (!val[0])
            {
                fprintf(stderr, "vjbench: %s needs a file name\n", arg);
                return 2;
            }
            if (arg[11] == 'c')
                tl_csv = val;
            else
                tl_json = val;
            continue;
        }
        if (!strcmp(arg, "--timeline-lines"))
        {
            const char *colon = strchr(val, ':');
            unsigned lo, hi;
            if (!colon
                || !parse_count(val, (size_t)(colon - val), 0, &lo)
                || !parse_count(colon + 1, strlen(colon + 1), 0, &hi)
                || hi < lo)
            {
                fprintf(stderr, "vjbench: bad --timeline-lines '%s' (want "
                                "FIRST:LAST)\n", val);
                return 2;
            }
            tl_lines = val;
            continue;
        }
        if (!strcmp(arg, "--warmup"))
        {
            if (!parse_count(val, strlen(val), 0, &warmup))
            {
                fprintf(stderr, "vjbench: bad --warmup '%s'\n", val);
                return 2;
            }
            continue;
        }
        if (!strcmp(arg, "--frames")
            && !parse_count(val, strlen(val), 1, NULL))
        {
            fprintf(stderr, "vjbench: bad --frames '%s'\n", val);
            return 2;
        }
        if (!strcmp(arg, "--press"))
        {
            if (!press_ok(val))
            {
                fprintf(stderr, "vjbench: bad --press '%s' (want "
                                "FRAME:BUTTON[:HOLD])\n", val);
                return 2;
            }
            if (num_press < MAX_PRESS)
                press[num_press++] = val;
        }
        hargv[hargc++] = argv[a - 1];
        hargv[hargc++] = argv[a];
    }

    /* The bus timeline, like the bus profile below, is configured from
     * the environment before the core reads its options. */
    if ((tl_csv || tl_json || tl_lines) && !tl_frame)
    {
        fprintf(stderr, "vjbench: --timeline-csv/-json/-lines need "
                        "--timeline-frame\n");
        return 2;
    }
    if (tl_frame && !tl_csv && !tl_json)
    {
        fprintf(stderr, "vjbench: --timeline-frame needs --timeline-csv "
                        "and/or --timeline-json\n");
        return 2;
    }
    /* One file for both: the JSON would overwrite the CSV, and both
     * would still pass for written. */
    if (tl_csv && tl_json && same_file(tl_csv, tl_json))
    {
        fprintf(stderr, "vjbench: --timeline-csv and --timeline-json name "
                        "the same file\n");
        return 2;
    }
    /* Nor the report's: it is written last and would replace the
     * timeline after the check that the core wrote it. */
    if (out_path && ((tl_csv && same_file(tl_csv, out_path))
                     || (tl_json && same_file(tl_json, out_path))))
    {
        fprintf(stderr, "vjbench: --out names a timeline file\n");
        return 2;
    }
    if (!tl_frame)
    {
        /* One left in the caller's environment would record a frame
         * nobody asked this run for. */
        unsetenv("VJ_BUS_TIMELINE_FRAME");
    }

    /* The bus profile path must be in the environment before the core
     * reads its options.  Honour a path the caller already set. */
    env_profile = getenv("VJ_BUS_PROFILE");
    if (env_profile && env_profile[0]
        && strlen(env_profile) < sizeof(profile_path))
    {
        strcpy(profile_path, env_profile);
        /* A file left there by an earlier run must not be read back as
         * this run's if the core turns out to write none. */
        if (remove(profile_path) != 0 && errno != ENOENT)
        {
            fprintf(stderr, "vjbench: cannot replace the bus profile at "
                            "'%s'\n", profile_path);
            return 1;
        }
    }
    else
    {
        tmpdir = getenv("TMPDIR");
        if (!tmpdir || !tmpdir[0] || strlen(tmpdir) > 900)
            tmpdir = "/tmp";
        snprintf(profile_path, sizeof(profile_path),
                 "%s/vjbench-bus-XXXXXX", tmpdir);
        fd = mkstemp(profile_path);
        if (fd < 0)
        {
            fprintf(stderr, "vjbench: cannot create a temp file in %s\n",
                    tmpdir);
            return 1;
        }
        close(fd);
        own_profile = 1;
        setenv("VJ_BUS_PROFILE", profile_path, 1);
    }

    if (tl_frame)
    {
        char num[16];
        if ((tl_csv && !(tl_csv_tmp = tl_tmp_make(tl_csv)))
            || (tl_json && !(tl_json_tmp = tl_tmp_make(tl_json))))
        {
            fprintf(stderr, "vjbench: cannot create a file beside the "
                            "timeline file\n");
            goto fail;
        }
        snprintf(num, sizeof(num), "%u", tl_frame);
        setenv("VJ_BUS_TIMELINE_FRAME", num, 1);
        setenv("VJ_BUS_TIMELINE_CSV", tl_csv_tmp ? tl_csv_tmp : "", 1);
        setenv("VJ_BUS_TIMELINE_JSON", tl_json_tmp ? tl_json_tmp : "", 1);
        setenv("VJ_BUS_TIMELINE_LINES", tl_lines ? tl_lines : "", 1);
    }

    /* stdout carries the JSON and nothing else, and stays empty with
     * --out: the harness would announce a restored state there. */
    cfg.quiet = 1;

    if (!harness_init_from_args(&cfg, hargc, hargv))
    {
        fprintf(stderr, "vjbench: could not start (bad arguments, or the "
                        "core did not load)\n");
        goto fail;
    }
    if (!cfg.rom_path)
    {
        fprintf(stderr, "vjbench: no ROM given\n");
        usage();
        if (own_profile)
            remove(profile_path);
        tl_tmp_drop();
        return 2;
    }
    if (cfg.frames == 0)
    {
        fprintf(stderr, "vjbench: --frames must be at least 1\n");
        if (own_profile)
            remove(profile_path);
        tl_tmp_drop();
        return 2;
    }

    /* Bus numbers are zero without DRAM Timing: default it on. */
    /* The harness gives the core the first match, so report that one. */
    for (i = 0; i < cfg.num_options && !dram_timing; i++)
        if (!strcmp(cfg.options[i].key, DRAM_TIMING_KEY))
            dram_timing = cfg.options[i].value;
    if (!dram_timing)
    {
        dram_timing = "measured";
        harness_set_option(&cfg, DRAM_TIMING_KEY, dram_timing);
    }

    memset(&vs, 0, sizeof(vs));
    cfg.video_callback = on_video;
    cfg.video_callback_data = &vs;

    if (!rom_identity(cfg.rom_path, &rom_crc, &rom_size))
    {
        fprintf(stderr, "vjbench: cannot read ROM '%s'\n", cfg.rom_path);
        goto fail;
    }
    if (!harness_load_rom(&cfg))
    {
        fprintf(stderr, "vjbench: the core failed to load ROM '%s'\n",
                cfg.rom_path);
        goto fail;
    }

    memset(&sysinfo, 0, sizeof(sysinfo));
    memset(&avinfo, 0, sizeof(avinfo));
    *(void **)&get_sysinfo = harness_dlsym(&cfg, "retro_get_system_info");
    *(void **)&get_avinfo = harness_dlsym(&cfg, "retro_get_system_av_info");
    if (get_sysinfo)
        get_sysinfo(&sysinfo);
    /* Copied now: these strings live in the core, which is unloaded
     * before the JSON is written. */
    snprintf(core_name, sizeof(core_name), "%s",
             sysinfo.library_name ? sysinfo.library_name : "");
    snprintf(core_version, sizeof(core_version), "%s",
             sysinfo.library_version ? sysinfo.library_version : "");
    if (get_avinfo)
        get_avinfo(&avinfo);
    refresh_hz = avinfo.timing.fps;
    if (refresh_hz <= 0.0)
    {
        fprintf(stderr, "vjbench: the core reported no refresh rate\n");
        goto fail;
    }

    ms = (double *)calloc(cfg.frames, sizeof(double));
    sorted = (double *)calloc(cfg.frames, sizeof(double));
    if (!ms || !sorted)
    {
        fprintf(stderr, "vjbench: out of memory\n");
        goto fail;
    }

    total = warmup + cfg.frames;
    for (i = 0; i < total; i++)
    {
        uint64_t t0, t1;
        int changed;

        vs.presented = 0;
        vs.hash_ticks = 0;
        t0 = harness_time_now();
        harness_step(&cfg);
        t1 = harness_time_now();

        /* A new image is a frame that was presented and differs from the
         * one before it.  The very first frame of a run has no
         * predecessor and counts as new. */
        changed = vs.presented && (!have_prev || vs.hash != prev_hash);
        if (vs.presented)
        {
            /* Every presented image, warmup included, in order: two runs
             * with the same video_hash showed the same pictures. */
            video_hash = (video_hash ^ vs.hash) * 1099511628211ULL;
            prev_hash = vs.hash;
            have_prev = 1;
        }
        if (i < warmup)
            continue;

        ms[i - warmup] =
            harness_time_elapsed_sec(t0, t1 - vs.hash_ticks) * 1000.0;
        /* Runs of identical output, clipped to the measured window. */
        if (changed)
            unique++;
        if (changed || i == warmup)
        {
            runs++;
            run_len = 0;
        }
        if (++run_len > run_worst)
            run_worst = run_len;
    }

    /* Unload: the core closes the bus profile here. */
    harness_shutdown(&cfg);
    if (!have_prev)
    {
        /* Without one picture, game_fps would read 0 for a run that
         * simply was not measured. */
        fprintf(stderr, "vjbench: the core presented no video frame\n");
        goto fail;
    }
    if (!read_bus_profile(profile_path, warmup, total - warmup, &bt))
        goto fail;
    if (tl_frame)
    {
        if (tl_frame > total)
        {
            fprintf(stderr, "vjbench: --timeline-frame %u is past the run's "
                            "%u frames\n", tl_frame, total);
            goto fail;
        }
        if ((tl_csv_tmp && !tl_tmp_written(tl_csv_tmp))
            || (tl_json_tmp && !tl_tmp_written(tl_json_tmp)))
        {
            fprintf(stderr, "vjbench: the core wrote no bus timeline (a "
                            "write failed, or this core is older than the "
                            "timeline)\n");
            goto fail;
        }
        if ((tl_csv_tmp && rename(tl_csv_tmp, tl_csv) != 0)
            || (tl_json_tmp && rename(tl_json_tmp, tl_json) != 0))
        {
            fprintf(stderr, "vjbench: cannot replace the timeline file: "
                            "%s\n", strerror(errno));
            goto fail;
        }
        free(tl_csv_tmp);
        free(tl_json_tmp);
        tl_csv_tmp = tl_json_tmp = NULL;
    }
    if (own_profile)
        remove(profile_path);

    for (i = 0; i < cfg.frames; i++)
    {
        ms_sum += ms[i];
        if (ms[i] > ms_worst)
            ms_worst = ms[i];
        sorted[i] = ms[i];
    }
    qsort(sorted, cfg.frames, sizeof(double), cmp_double);

    out = out_path ? fopen(out_path, "w") : stdout;
    if (!out)
    {
        fprintf(stderr, "vjbench: cannot write '%s'\n", out_path);
        free(ms);
        free(sorted);
        return 1;
    }
    game_seconds = (double)cfg.frames / refresh_hz;
    fprintf(out, "{\"schema_version\":%d,\n", VJBENCH_SCHEMA_VERSION);
    fprintf(out, "\"rom\":");
    json_string(out, base_name(cfg.rom_path));
    fprintf(out, ",\"rom_size\":%lu,\"rom_crc32\":\"%08lx\",\n", rom_size,
            (unsigned long)rom_crc);
    fprintf(out, "\"core_name\":");
    json_string(out, core_name);
    fprintf(out, ",\"core_version\":");
    json_string(out, core_version);
    fprintf(out, ",\n\"dram_timing\":");
    json_string(out, dram_timing);
    fprintf(out, ",\"bios\":%s,\"load_state\":",
            cfg.use_bios ? "true" : "false");
    if (cfg.load_state_path)
        json_string(out, base_name(cfg.load_state_path));
    else
        fprintf(out, "null");
    fprintf(out, ",\n\"options\":{");
    for (i = 0; i < cfg.num_options; i++)
    {
        unsigned j;
        /* The core is given the first of a repeated key: name that one,
         * once.  A second member would win in most JSON readers. */
        for (j = 0; j < i; j++)
            if (!strcmp(cfg.options[j].key, cfg.options[i].key))
                break;
        if (j < i)
            continue;
        fprintf(out, "%s", i ? "," : "");
        json_string(out, cfg.options[i].key);
        fputc(':', out);
        json_string(out, cfg.options[i].value);
    }
    fprintf(out, "},\n\"input\":[");
    for (i = 0; i < num_press; i++)
    {
        fprintf(out, "%s", i ? "," : "");
        json_string(out, press[i]);
    }
    fprintf(out, "],\n\"warmup_frames\":%u,\"frames\":%u,"
                 "\"refresh_hz\":%.4f,\n", warmup, cfg.frames, refresh_hz);
    fprintf(out, "\"video_hash\":\"%016llx\",\"timeline_frame\":",
            (unsigned long long)video_hash);
    if (tl_frame)
        fprintf(out, "%u,\n", tl_frame);
    else
        fprintf(out, "null,\n");
    fprintf(out, "\"unique_frames\":%u,\"game_fps\":%.3f,"
                 "\"game_frame_runs\":%u,\"game_frame_ms_avg\":%.3f,"
                 "\"game_frame_ms_worst\":%.3f,\n",
            unique, (double)unique / game_seconds, runs,
            (double)cfg.frames / (double)runs * 1000.0 / refresh_hz,
            (double)run_worst * 1000.0 / refresh_hz);
    write_bus(out, &bt);
    fprintf(out, ",\n\"host\":{\"deterministic\":false,"
                 "\"retro_run_ms_avg\":%.3f,\"retro_run_ms_p50\":%.3f,"
                 "\"retro_run_ms_p95\":%.3f,\"retro_run_ms_worst\":%.3f,"
                 "\"host_fps\":%.1f}}\n",
            ms_sum / (double)cfg.frames,
            percentile(sorted, cfg.frames, 0.50),
            percentile(sorted, cfg.frames, 0.95), ms_worst,
            ms_sum > 0.0 ? (double)cfg.frames * 1000.0 / ms_sum : 0.0);
    if (out_path && fclose(out) != 0)
    {
        fprintf(stderr, "vjbench: error writing '%s'\n", out_path);
        free(ms);
        free(sorted);
        return 1;
    }
    free(ms);
    free(sorted);
    return 0;

fail:
    if (own_profile)
        remove(profile_path);
    tl_tmp_drop();
    free(ms);
    free(sorted);
    return 1;
}
