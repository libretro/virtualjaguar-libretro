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
 * --instr-trace FILE turns on the core's instruction trace
 * (docs/instruction-trace.md) through VJ_INSTR_TRACE*, by default for the
 * first measured frame and both RISCs, and reports the file and its row
 * count under "instr_trace".  Those variables are vjbench's to set: any
 * the caller exported are cleared before the core loads, and the core
 * option virtualjaguar_instr_trace is refused without --instr-trace, so
 * the trace is on only with --instr-trace, and only at a path vjbench has
 * checked.
 *
 * Needs only the retro_* ABI: works with a plain `make` core and with a
 * TEST_EXPORTS=1 core alike.
 *
 * --dump-hw N also prints a hardware-state dump (docs/hw-state-dump.md)
 * once frame N has run.  For that the tool answers the core's private
 * HELLO like the standalone app does, asks for the debug interface
 * (VJ_CAP_DEBUG) and calls its hw_dump().  The dump only reads, so the
 * benchmark JSON -- video_hash included -- is the same with or without it.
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
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <fcntl.h>
#endif
#include "../harness/harness.h"
#include "../../libretro-common/include/libretro.h"
#include "../../src/core/crc32.h"
#include "../../src/core/instr_trace.h"   /* ITRACE_PATH_MAX, _PART_SUFFIX */
#include "../../src/core/vj_frontend_ext.h"
#include "../../src/debug/vj_debug_iface.h"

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
    uint64_t run_hash;    /* video_hash: FNV-1a over every presented picture */
} video_state;

#define FNV64_BASIS 14695981039346656037ULL  /* 0xcbf29ce484222325 */
#define FNV64_PRIME 1099511628211ULL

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
        "  --instr-trace FILE        write a GPU/DSP instruction trace (CSV)\n"
        "  --instr-trace-cpu C       gpu, dsp or both (default both)\n"
        "  --instr-trace-frames S:N  N frames from frame S (default: the\n"
        "                    first measured frame, 1 frame)\n"
        "  --dump-hw N       hardware-state dump once frame N has run (same\n"
        "                    numbering as --press; 0 = before the first)\n"
        "  --dump-hw-format text|json   dump format (default text)\n"
        "  --dump-hw-out FILE           write the dump there (default stderr)\n"
        "Schema: docs/headless-benchmark.md\n",
        DEFAULT_WARMUP);
}

/* Largest frame count or frame number a flag may carry.  Two of them
 * still add up inside an unsigned. */
#define MAX_COUNT 100000000L

/* Data rows of an instruction trace CSV (lines after the header), or -1
 * when there is no file, or none that is a plain file.  The core writes
 * the trace to PATH.part and renames it to PATH only once every row is
 * written and the file closed without an error, so a file at PATH is a
 * whole trace.  Opened without blocking and checked once open: a FIFO
 * put there since must not hang the run. */
static long count_trace_rows(const char *path)
{
    FILE *f;
    long lines = 0;
    int c;
#ifndef _WIN32
    struct stat st;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        close(fd);
        return -1;
    }
    f = fdopen(fd, "r");
    if (!f)
    {
        close(fd);
        return -1;
    }
#else
    f = fopen(path, "r");
    if (!f)
        return -1;
#endif
    while ((c = fgetc(f)) != EOF)
        if (c == '\n')
            lines++;
    fclose(f);
    return lines > 0 ? lines - 1 : 0;
}

/* An absolute spelling of PATH, with symlinks resolved, in OUT: the
 * path's own when it exists, else its directory's plus its last part.
 * Two spellings of one file ("t.csv", "./t.csv", a linked directory)
 * then compare equal. */
static void canon_path(const char *path, char *out, size_t max)
{
#ifdef _WIN32
    if (!_fullpath(out, path, max))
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
#ifdef _WIN32
    return _stricmp(ca, cb) == 0;
#else
    return strcmp(ca, cb) == 0;
#endif
}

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

/* Two hashes per presented picture, in one pass over the pixels:
 *   vs->hash      this picture only, to tell a new image from a repeat:
 *                 the frame size, then one 24-bit step per pixel (X masked
 *                 off), so a resolution change always counts as new;
 *   vs->run_hash  video_hash, byte-wise FNV-1a continued across the run:
 *                 width and height as 4 little-endian bytes each, then
 *                 every visible pixel's blue, green and red bytes, in that
 *                 order (XRGB8888 low byte first, X skipped), rows top to
 *                 bottom, pixels left to right.  The format is
 *                 docs/headless-benchmark.md's. */
static void on_video(void *userdata, const void *data, unsigned width,
                     unsigned height, size_t pitch)
{
    video_state *vs = (video_state *)userdata;
    uint64_t t0, h = FNV64_BASIS, r;
    unsigned x, y, k;

    if (!data)
        return;   /* duped frame: the previous image is shown again */
    t0 = harness_time_now();
    h = (h ^ width) * FNV64_PRIME;
    h = (h ^ height) * FNV64_PRIME;
    r = vs->run_hash;
    for (k = 0; k < 32; k += 8)
        r = (r ^ ((width >> k) & 0xFFu)) * FNV64_PRIME;
    for (k = 0; k < 32; k += 8)
        r = (r ^ ((height >> k) & 0xFFu)) * FNV64_PRIME;
    for (y = 0; y < height; y++)
    {
        const uint8_t *row = (const uint8_t *)data + (size_t)y * pitch;
        for (x = 0; x < width; x++)
        {
            uint32_t px;
            memcpy(&px, row + (size_t)x * 4, 4);
            h = (h ^ (px & 0x00FFFFFFu)) * FNV64_PRIME;
            r = (r ^ (px & 0xFFu)) * FNV64_PRIME;
            r = (r ^ ((px >> 8) & 0xFFu)) * FNV64_PRIME;
            r = (r ^ ((px >> 16) & 0xFFu)) * FNV64_PRIME;
        }
    }
    vs->hash = h;
    vs->run_hash = r;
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

/* ---- --dump-hw: play the app's side of the private frontend channel ---- */
static const struct vj_debug_iface *g_dbg;

static bool dump_env_hook(unsigned cmd, void *data)
{
    if (cmd == VJ_ENV_HELLO)
    {
        struct vj_env_hello *h = (struct vj_env_hello *)data;
        if (!h)
            return false;
        h->caps_out = VJ_CAP_EVENTS | VJ_CAP_DEBUG;
        return true;
    }
    if (cmd == VJ_ENV_SET_DEBUG_IFACE)
    {
        g_dbg = (const struct vj_debug_iface *)data;
        return true;
    }
    return cmd == VJ_ENV_EVENT;   /* accepted and ignored */
}

/* 1 written, 0 failed (message on stderr). */
static int dump_hw(const char *path, int json)
{
    unsigned flags = json ? VJ_DBG_HWDUMP_JSON : 0u;
    char *buf;
    FILE *f;
    int n, ok;

    if (!g_dbg || g_dbg->size < offsetof(struct vj_debug_iface, hw_dump)
                                 + sizeof(g_dbg->hw_dump)
        || !g_dbg->hw_dump)
    {
        fprintf(stderr, "vjbench: this core has no hardware-state dump "
                        "(debug interface hw_dump)\n");
        return 0;
    }
    n = g_dbg->hw_dump(NULL, 0, flags);
    if (n < 0)
    {
        fprintf(stderr, "vjbench: hw_dump failed (%d)\n", n);
        return 0;
    }
    buf = (char *)malloc((size_t)n + 1);
    if (!buf)
        return 0;
    if (g_dbg->hw_dump(buf, (unsigned)n + 1, flags) != n)
    {
        free(buf);
        fprintf(stderr, "vjbench: hw_dump changed size between calls\n");
        return 0;
    }
    f = path ? fopen(path, "w") : stderr;
    if (!f)
    {
        free(buf);
        fprintf(stderr, "vjbench: cannot write '%s'\n", path);
        return 0;
    }
    ok = fwrite(buf, 1, (size_t)n, f) == (size_t)n;
    if (path && fclose(f) != 0)
        ok = 0;
    free(buf);
    if (!ok)
        fprintf(stderr, "vjbench: error writing the dump\n");
    return ok;
}

/* Whether two output paths are the same file: the same string, or two
 * names for one existing file (same device and inode; POSIX only, since
 * Windows' stat() reports no inode).  A name for a file that does not
 * exist yet can only match by string, so main() asks again once the dump
 * has been written and the file exists.  (same_file() above, which the
 * instruction trace uses, also matches canonical paths of files that do
 * not exist yet.) */
static int dump_same_file(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    if (!strcmp(a, b))
        return 1;
#ifndef _WIN32
    {
        struct stat sa, sb;

        if (stat(a, &sa) == 0 && stat(b, &sb) == 0)
            return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
    }
#endif
    return 0;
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
    const char *itrace_path = NULL, *itrace_cpu = "both";
    char itrace_frames[32] = "";
    unsigned itrace_start = 0, itrace_count = 0;
    char itrace_part[ITRACE_PATH_MAX + sizeof(ITRACE_PART_SUFFIX)];
    long itrace_rows = -1;
    const char *dump_path = NULL;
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
    unsigned dump_frame = 0;
    int want_dump = 0, dump_json = 0;
    unsigned unique = 0, runs = 0, run_len = 0, run_worst = 0;
    int have_prev = 0, own_profile = 0, hargc = 0, positionals = 0, a, fd;
    FILE *out;
    int rc = 0;

    /* Take our own flags out before the harness sees argv: it skips flags
     * it does not know but would read their values as positionals. */
    hargv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!hargv)
    {
        rc = 1;
        goto done;
    }
    hargv[hargc++] = argv[0];
    for (a = 1; a < argc; a++)
    {
        const char *arg = argv[a], *val;

        if (!strcmp(arg, "--help") || !strcmp(arg, "-h"))
        {
            usage();
            rc = 0;
            goto done;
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
                rc = 2;
                goto done;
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
            && strcmp(arg, "--system-dir") && strcmp(arg, "--instr-trace")
            && strcmp(arg, "--instr-trace-cpu")
            && strcmp(arg, "--instr-trace-frames")
            && strcmp(arg, "--dump-hw") && strcmp(arg, "--dump-hw-format")
            && strcmp(arg, "--dump-hw-out"))
        {
            fprintf(stderr, "vjbench: unknown option '%s'\n", arg);
            usage();
            rc = 2;
            goto done;
        }
        if (a + 1 >= argc)
        {
            fprintf(stderr, "vjbench: %s needs a value\n", arg);
            usage();
            rc = 2;
            goto done;
        }
        val = argv[++a];
        if (!strcmp(arg, "--out"))
        {
            out_path = val;
            continue;
        }
        if (!strcmp(arg, "--instr-trace"))
        {
            /* The core ignores a path it cannot hold; refuse it here,
             * before an existing file of that name is replaced. */
            if (!val[0] || strlen(val) >= ITRACE_PATH_MAX)
            {
                fprintf(stderr, "vjbench: bad --instr-trace path (want 1 to "
                                "%d bytes)\n", ITRACE_PATH_MAX - 1);
                { rc = 2; goto done; }
            }
            itrace_path = val;
            continue;
        }
        if (!strcmp(arg, "--instr-trace-cpu"))
        {
            if (strcmp(val, "gpu") && strcmp(val, "dsp") && strcmp(val, "both"))
            {
                fprintf(stderr, "vjbench: bad --instr-trace-cpu '%s' (want "
                                "gpu, dsp or both)\n", val);
                { rc = 2; goto done; }
            }
            itrace_cpu = val;
            continue;
        }
        if (!strcmp(arg, "--instr-trace-frames"))
        {
            const char *colon = strchr(val, ':');
            if (!colon || strlen(val) >= sizeof(itrace_frames)
                || !parse_count(val, (size_t)(colon - val), 1, &itrace_start)
                || !parse_count(colon + 1, strlen(colon + 1), 1,
                                &itrace_count))
            {
                fprintf(stderr, "vjbench: bad --instr-trace-frames '%s' (want "
                                "START:COUNT, both from 1)\n", val);
                { rc = 2; goto done; }
            }
            strcpy(itrace_frames, val);
            continue;
        }
        if (!strcmp(arg, "--dump-hw"))
        {
            if (want_dump || !parse_count(val, strlen(val), 0, &dump_frame))
            {
                fprintf(stderr, "vjbench: bad or repeated --dump-hw '%s'\n",
                        val);
                rc = 2;
                goto done;
            }
            want_dump = 1;
            continue;
        }
        if (!strcmp(arg, "--dump-hw-format"))
        {
            if (strcmp(val, "text") && strcmp(val, "json"))
            {
                fprintf(stderr, "vjbench: bad --dump-hw-format '%s' (want "
                                "text or json)\n", val);
                rc = 2;
                goto done;
            }
            dump_json = !strcmp(val, "json");
            continue;
        }
        if (!strcmp(arg, "--dump-hw-out"))
        {
            dump_path = val;
            continue;
        }
        if (!strcmp(arg, "--warmup"))
        {
            if (!parse_count(val, strlen(val), 0, &warmup))
            {
                fprintf(stderr, "vjbench: bad --warmup '%s'\n", val);
                rc = 2;
                goto done;
            }
            continue;
        }
        if (!strcmp(arg, "--frames")
            && !parse_count(val, strlen(val), 1, NULL))
        {
            fprintf(stderr, "vjbench: bad --frames '%s'\n", val);
            rc = 2;
            goto done;
        }
        if (!strcmp(arg, "--press"))
        {
            if (!press_ok(val))
            {
                fprintf(stderr, "vjbench: bad --press '%s' (want "
                                "FRAME:BUTTON[:HOLD])\n", val);
                rc = 2;
                goto done;
            }
            if (num_press < MAX_PRESS)
                press[num_press++] = val;
        }
        hargv[hargc++] = argv[a - 1];
        hargv[hargc++] = argv[a];
    }

    /* The instruction trace is vjbench's to set, through --instr-trace*
     * only: a VJ_INSTR_TRACE inherited from the caller would reach the
     * core without the path checks below and could replace the ROM or
     * another file of the run.  Clear it (and the settings that go with
     * it) before the core loads; --instr-trace sets them again. */
    if (unsetenv("VJ_INSTR_TRACE") != 0
        || unsetenv("VJ_INSTR_TRACE_CPU") != 0
        || unsetenv("VJ_INSTR_TRACE_FRAMES") != 0
        || unsetenv("VJ_INSTR_TRACE_MAX") != 0
        || unsetenv("VJ_INSTR_TRACE_PLAIN_ONLY") != 0)
    {
        fprintf(stderr, "vjbench: cannot clear VJ_INSTR_TRACE from the "
                        "environment\n");
        { rc = 1; goto done; }
    }

    /* The bus profile path must be in the environment before the core
     * reads its options.  Honour a path the caller already set. */
    env_profile = getenv("VJ_BUS_PROFILE");
    if (env_profile && env_profile[0]
        && strlen(env_profile) < sizeof(profile_path))
    {
        strcpy(profile_path, env_profile);
        /* A trace path that names the profile is refused before the
         * profile is removed below: the refusal must leave it as it was. */
        if (itrace_path)
        {
            snprintf(itrace_part, sizeof(itrace_part), "%s%s", itrace_path,
                     ITRACE_PART_SUFFIX);
            if (same_file(itrace_path, profile_path)
                || same_file(itrace_part, profile_path))
            {
                fprintf(stderr, "vjbench: --instr-trace '%s' (written via "
                                "'%s') is the same file as the bus profile "
                                "'%s'\n", itrace_path, itrace_part,
                        profile_path);
                { rc = 2; goto done; }
            }
        }
        /* A file left there by an earlier run must not be read back as
         * this run's if the core turns out to write none. */
        if (remove(profile_path) != 0 && errno != ENOENT)
        {
            fprintf(stderr, "vjbench: cannot replace the bus profile at "
                            "'%s'\n", profile_path);
            rc = 1;
            goto done;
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
            rc = 1;
            goto done;
        }
        close(fd);
        own_profile = 1;
        setenv("VJ_BUS_PROFILE", profile_path, 1);
    }

    /* stdout carries the JSON and nothing else, and stays empty with
     * --out: the harness would announce a restored state there. */
    cfg.quiet = 1;

    /* Both are written: the dump first, then the report would truncate
     * it.  Catch it before the run where possible. */
    if (want_dump && dump_same_file(dump_path, out_path))
    {
        fprintf(stderr, "vjbench: --dump-hw-out and --out name the same "
                        "file '%s'\n", dump_path);
        usage();
        if (own_profile)
            remove(profile_path);
        rc = 2;
        goto done;
    }
    /* Only a --dump-hw run answers the private HELLO: a plain run stays
     * exactly what RetroArch would see. */
    if (want_dump)
        harness_set_env_hook(dump_env_hook);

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
        rc = 2;
        goto done;
    }
    if (cfg.frames == 0)
    {
        fprintf(stderr, "vjbench: --frames must be at least 1\n");
        if (own_profile)
            remove(profile_path);
        rc = 2;
        goto done;
    }

    /* The core option turns the trace on too (its off value is
     * "disabled"; "off" is taken as the same), at a fixed path in the save
     * directory that none of the checks below see.  Only --instr-trace
     * may: its path then takes over from the option's. */
    for (i = 0; i < cfg.num_options && !itrace_path; i++)
        if (!strcmp(cfg.options[i].key, "virtualjaguar_instr_trace")
            && strcmp(cfg.options[i].value, "disabled")
            && strcmp(cfg.options[i].value, "off"))
        {
            fprintf(stderr, "vjbench: --option virtualjaguar_instr_trace=%s "
                            "needs --instr-trace FILE (use that to choose "
                            "the trace file)\n", cfg.options[i].value);
            if (own_profile)
                remove(profile_path);
            { rc = 1; goto done; }
        }

    /* The instruction trace, like the bus profile, is switched on from the
     * environment before the core reads its options (at load, below).
     * Default window: the first measured frame. */
    if (itrace_path)
    {
        struct stat st;
        const char *taken[6], *what[6];
        unsigned n_taken = 0, k;

        /* An explicit window must end inside the run: frames after the
         * last one never run, and the trace would hold none of them. */
        if (itrace_count
            && (unsigned long)itrace_start + itrace_count - 1
               > (unsigned long)warmup + cfg.frames)
        {
            fprintf(stderr, "vjbench: --instr-trace-frames %s ends after "
                            "the run's last frame (%lu: %u warmup + %u "
                            "measured)\n", itrace_frames,
                    (unsigned long)warmup + cfg.frames, warmup, cfg.frames);
            if (own_profile)
                remove(profile_path);
            { rc = 2; goto done; }
        }

        /* The trace (and the .part file it is written to) replaces what
         * is at its path: it must not be one of the run's inputs or its
         * other outputs.  Checked before anything is removed. */
        snprintf(itrace_part, sizeof(itrace_part), "%s%s", itrace_path,
                 ITRACE_PART_SUFFIX);
        taken[n_taken] = cfg.core_path;       what[n_taken++] = "the core";
        taken[n_taken] = cfg.rom_path;        what[n_taken++] = "the ROM";
        taken[n_taken] = cfg.load_state_path; what[n_taken++] = "--load-state";
        taken[n_taken] = out_path;            what[n_taken++] = "--out";
        taken[n_taken] = profile_path;        what[n_taken++] = "the bus profile";
        if (want_dump)
        {
            taken[n_taken] = dump_path;       what[n_taken++] = "--dump-hw-out";
        }
        for (k = 0; k < n_taken; k++)
        {
            if (!taken[k] || !taken[k][0])
                continue;
            if (same_file(itrace_path, taken[k])
                || same_file(itrace_part, taken[k]))
            {
                fprintf(stderr, "vjbench: --instr-trace '%s' (written via "
                                "'%s') is the same file as %s '%s'\n",
                        itrace_path, itrace_part, what[k], taken[k]);
                if (own_profile)
                    remove(profile_path);
                { rc = 2; goto done; }
            }
        }

        /* Only a plain file can be replaced, and only a plain file tells
         * a whole trace from a partial one (by the core's rename).  This
         * check cannot stop the path changing before the core opens it,
         * so VJ_INSTR_TRACE_PLAIN_ONLY below has the core refuse a path
         * that is not a plain file by then, and never open the path
         * itself (only a new FILE.part, renamed over it). */
#ifdef _WIN32
        if (stat(itrace_path, &st) == 0 && !(st.st_mode & S_IFREG))
#else
        if (lstat(itrace_path, &st) == 0 && !S_ISREG(st.st_mode))
#endif
        {
            fprintf(stderr, "vjbench: --instr-trace '%s' is not a plain "
                            "file\n", itrace_path);
            goto fail;
        }
        if ((remove(itrace_path) != 0 && errno != ENOENT)
            || (remove(itrace_part) != 0 && errno != ENOENT))
        {
            fprintf(stderr, "vjbench: cannot replace '%s'\n", itrace_path);
            goto fail;
        }
        if (!strchr(itrace_frames, ':'))
            snprintf(itrace_frames, sizeof(itrace_frames), "%u:1",
                     warmup + 1);
        if (setenv("VJ_INSTR_TRACE", itrace_path, 1) != 0
            || setenv("VJ_INSTR_TRACE_CPU", itrace_cpu, 1) != 0
            || setenv("VJ_INSTR_TRACE_FRAMES", itrace_frames, 1) != 0
            || setenv("VJ_INSTR_TRACE_PLAIN_ONLY", "1", 1) != 0)
        {
            fprintf(stderr, "vjbench: cannot pass the instruction trace "
                            "settings to the core\n");
            goto fail;
        }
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
    /* Every presented picture of the run, in order, warmup included. */
    vs.run_hash = FNV64_BASIS;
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
    if (want_dump && dump_frame > total)
    {
        fprintf(stderr, "vjbench: --dump-hw %u is past the last frame (%u)\n",
                dump_frame, total);
        goto fail;
    }
    if (want_dump && dump_frame == 0 && !dump_hw(dump_path, dump_json))
        goto fail;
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
            prev_hash = vs.hash;
            have_prev = 1;
        }
        /* After the timing, so the dump never shows up in host numbers. */
        if (want_dump && i + 1 == dump_frame && !dump_hw(dump_path, dump_json))
            goto fail;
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
    if (own_profile)
        remove(profile_path);
    /* The core closed the trace at unload too: count its rows.  A trace
     * that was asked for and not written whole fails the run, rather than
     * reporting a row count beside a benchmark that looks fine. */
    if (itrace_path)
    {
        itrace_rows = count_trace_rows(itrace_path);
        if (itrace_rows < 0)
        {
            struct stat pst;   /* stat, not open: never blocks */
            if (stat(itrace_part, &pst) == 0)
            {
                fprintf(stderr, "vjbench: the core's instruction trace is "
                                "incomplete (writing it failed); the partial "
                                "trace is '%s'\n", itrace_part);
            }
            else
                fprintf(stderr, "vjbench: the core wrote no instruction "
                                "trace to '%s'\n", itrace_path);
            goto fail;
        }
    }

    for (i = 0; i < cfg.frames; i++)
    {
        ms_sum += ms[i];
        if (ms[i] > ms_worst)
            ms_worst = ms[i];
        sorted[i] = ms[i];
    }
    qsort(sorted, cfg.frames, sizeof(double), cmp_double);

    /* A second name for the dump file, which did not exist before the
     * run: refuse instead of truncating the dump. */
    if (want_dump && dump_same_file(dump_path, out_path))
    {
        fprintf(stderr, "vjbench: --out '%s' is the --dump-hw-out file "
                        "'%s'; the dump is kept, no report written\n",
                out_path, dump_path);
        rc = 1;
        goto done;
    }
    out = out_path ? fopen(out_path, "w") : stdout;
    if (!out)
    {
        fprintf(stderr, "vjbench: cannot write '%s'\n", out_path);
        rc = 1;
        goto done;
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
    fprintf(out, "\"unique_frames\":%u,\"game_fps\":%.3f,"
                 "\"game_frame_runs\":%u,\"game_frame_ms_avg\":%.3f,"
                 "\"game_frame_ms_worst\":%.3f,\n",
            unique, (double)unique / game_seconds, runs,
            (double)cfg.frames / (double)runs * 1000.0 / refresh_hz,
            (double)run_worst * 1000.0 / refresh_hz);
    fprintf(out, "\"video_hash\":\"%016llx\",\n",
            (unsigned long long)vs.run_hash);
    write_bus(out, &bt);
    if (itrace_path)
    {
        fprintf(out, ",\n\"instr_trace\":{\"file\":");
        json_string(out, itrace_path);
        fprintf(out, ",\"cpu\":");
        json_string(out, itrace_cpu);
        fprintf(out, ",\"frames\":");
        json_string(out, itrace_frames);
        fprintf(out, ",\"rows\":%ld}", itrace_rows);
    }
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
        rc = 1;
        goto done;
    }
    goto done;

fail:
    if (own_profile)
        remove(profile_path);
    rc = 1;
done:
    /* Every exit frees what main allocated, so a sanitizer build with
     * leak checking reports the exit code the caller expects. */
    free(ms);
    free(sorted);
    free(hargv);
    return rc;
}
