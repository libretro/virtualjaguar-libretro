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
 * With --hotspots N (or VJ_HOTSPOT_PROFILE in the environment) the core's
 * hot-spot profiler (docs/profiling.md) also runs: the tool points it at a
 * temp file with one window that is exactly the measured frames
 * (VJ_HOTSPOT_SKIP = warmup, VJ_HOTSPOT_FRAMES = frames), and copies that
 * report into the output as "hotspots".  A VJ_HOTSPOT_PROFILE path the
 * caller set gets the file once the run succeeds and its output is
 * written; it must not be a directory or the --out path.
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
 * --bus-trace SPEC also records a per-access bus trace (#1311): the tool
 * sets VJ_BUS_TRACE / VJ_BUS_TRACE_SPEC before the core loads, keeps the
 * file, and names it with its access count under "bus_trace".  SPEC is
 * the core's (docs/bus-profiler.md): N[@FRAME][+CLK][,gpudsp[:WINDOW]]
 * or N@gpudsp[:WINDOW]; FRAME counts from the first frame of the run,
 * warmup included, as --press does.
 * --advisor adds the Performance Adviser's report on the measured frames
 * (docs/perf-advisor.md) as "advisor": the tool points VJ_ADVISOR at a temp
 * file with VJ_ADVISOR_SKIP = --warmup and VJ_ADVISOR_EVERY = --frames, and
 * copies the first complete report.  A VJ_ADVISOR path the caller set gets
 * the file once the run succeeds.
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
#include <sys/param.h>  /* MAXPATHLEN, for F_GETPATH on macOS */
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
#define HOTSPOT_MAX_TOP 64          /* the core's HOTSPOT_MAX_TOP */
#define DEFAULT_TRACE_FILE "vjbench-bus-trace.txt"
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

/* Bus profiler event counters (its "events" object, #1311). */
enum { E_ROW_HITS, E_PAGE_MISSES, E_REFRESH, E_HANDOVERS, E__N };

static const char *const ev_names[E__N] =
{
    "dram_row_hits", "dram_page_misses", "refresh_cycles", "m68k_handovers"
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
    unsigned ev_frames;           /* measured frames that carried "events"  */
    double   ev[E__N];            /* event sums over those frames           */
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
        "  --timeline-frame N    record the bus ownership timeline of run\n"
        "                    frame N (numbered like --press)\n"
        "  --timeline-csv FILE   write it as CSV (needs --timeline-frame)\n"
        "  --timeline-json FILE  write it as JSON (needs --timeline-frame)\n"
        "  --timeline-lines A:B  only scanlines A to B, 0-1023 (default all)\n"
        "  --hotspots N      add the top N PCs per processor (1-%d) as\n"
        "                    \"hotspots\" (the core's hot-spot profiler)\n"
        "  --instr-trace FILE        write a GPU/DSP instruction trace (CSV)\n"
        "  --instr-trace-cpu C       gpu, dsp or both (default both)\n"
        "  --instr-trace-frames S:N  N frames from frame S (default: the\n"
        "                    first measured frame, 1 frame)\n"
        "  --bus-trace SPEC  also write a per-access bus trace:\n"
        "                    N[@FRAME][+CLK][,gpudsp[:WINDOW]] or\n"
        "                    N@gpudsp[:WINDOW] (docs/bus-profiler.md)\n"
        "  --bus-trace-out FILE  where it goes (default %s, or\n"
        "                    $VJ_BUS_TRACE when set)\n"
        "  --advisor         add the Performance Adviser's report on the\n"
        "                    measured frames (docs/perf-advisor.md)\n"
        "  --dump-hw N       hardware-state dump once frame N has run (same\n"
        "                    numbering as --press; 0 = before the first)\n"
        "  --dump-hw-format text|json   dump format (default text)\n"
        "  --dump-hw-out FILE           write the dump there (default stderr)\n"
        "Schema: docs/headless-benchmark.md\n",
        DEFAULT_WARMUP, HOTSPOT_MAX_TOP, DEFAULT_TRACE_FILE);
}

/* Move this run's file `from` to `to`, replacing what was there.  When
 * `from` is missing or empty (the adviser made no report), it is removed
 * and so is `to`, so an earlier run's report does not pass for this
 * one's.  rename() does not replace an existing file on every platform:
 * retry once after removing it.  1 on success. */
static int replace_file(const char *from, const char *to)
{
    FILE *fp = fopen(from, "rb");
    int empty;
    if (!fp)
        return remove(to) == 0 || errno == ENOENT;
    empty = fgetc(fp) == EOF;
    fclose(fp);
    if (empty)
    {
        remove(from);
        return remove(to) == 0 || errno == ENOENT;
    }
    if (rename(from, to) == 0)
        return 1;
    if (remove(to) != 0 && errno != ENOENT)
        return 0;
    return rename(from, to) == 0;
}

/* The Performance Adviser's report on the measured window: the first
 * complete ("partial":false) JSON line in its output file, copied whole
 * into *line (malloc'd, no newline).  0 when the file holds none. */
static int read_advisor_report(const char *path, char **line)
{
    FILE *fp;
    char *buf = NULL, *p, *end;
    size_t len = 0, cap = 0, n;

    *line = NULL;
    fp = fopen(path, "rb");
    if (!fp)
        return 0;
    for (;;)
    {
        if (len + 4096 + 1 > cap)
        {
            char *nb;
            cap = cap ? cap * 2 : 65536;
            nb = (char *)realloc(buf, cap);
            if (!nb)
            {
                free(buf);
                fclose(fp);
                return 0;
            }
            buf = nb;
        }
        n = fread(buf + len, 1, 4096, fp);
        len += n;
        if (n < 4096)
            break;
    }
    fclose(fp);
    if (!buf)
        return 0;
    buf[len] = '\0';
    for (p = buf; *p; p = end + (*end ? 1 : 0))
    {
        end = strchr(p, '\n');
        if (!end)
            end = p + strlen(p);
        if (end > p && p[0] == '{' && end[-1] == '}')
        {
            char save = *end;
            *end = '\0';
            if (strstr(p, "\"partial\":false"))
            {
                *line = (char *)malloc((size_t)(end - p) + 1);
                if (*line)
                    memcpy(*line, p, (size_t)(end - p) + 1);
                free(buf);
                return *line != NULL;
            }
            *end = save;
        }
        if (!*end)
            break;
    }
    free(buf);
    return 0;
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

/* Length of the well-formed UTF-8 sequence at s (1-4), or 0 when the
 * byte there does not start one (RFC 3629: no overlongs, no surrogates,
 * nothing past U+10FFFF). */
static int utf8_len(const unsigned char *s)
{
    unsigned char c = s[0];
    int n, i;

    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF)
        n = 2;
    else if (c >= 0xE0 && c <= 0xEF)
        n = 3;
    else if (c >= 0xF0 && c <= 0xF4)
        n = 4;
    else
        return 0;
    for (i = 1; i < n; i++)
        if ((s[i] & 0xC0) != 0x80)
            return 0;
    if ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] > 0x9F)
        || (c == 0xF0 && s[1] < 0x90) || (c == 0xF4 && s[1] > 0x8F))
        return 0;
    return n;
}

/* A JSON string.  Text that is not UTF-8 (a file name is bytes) cannot be
 * copied into JSON as is: each byte XX that does not start a well-formed
 * sequence is written as the escape \udcXX, the "surrogateescape" form
 * (PEP 383), so a reader gets the bytes back exactly (Python:
 * os.fsencode(value)).  docs/headless-benchmark.md says so. */
static void json_string(FILE *out, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int n;

    fputc('"', out);
    while (p && *p)
    {
        unsigned char c = *p;
        if (c == '"' || c == '\\')
            fprintf(out, "\\%c", c);
        else if (c < 0x20)
            fprintf(out, "\\u%04x", c);
        else if ((n = utf8_len(p)) == 0)
            fprintf(out, "\\udc%02x", c);
        else
        {
            fwrite(p, 1, (size_t)n, out);
            p += n;
            continue;
        }
        p++;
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
        /* Event counters: a core older than #1311 has none, and then
         * "events" reads null rather than failing the run. */
        {
            const char *ev = strstr(cnt_end, "\"events\":{");
            const char *ev_end = ev ? strchr(ev, '}') : NULL;
            double e[E__N];
            int k, all = ev_end != NULL;

            for (k = 0; all && k < E__N; k++)
                all = json_num(ev, ev_end, ev_names[k], &e[k]);
            if (all)
            {
                bt->ev_frames++;
                for (k = 0; k < E__N; k++)
                    bt->ev[k] += e[k];
            }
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

/* Move this run's file `from` over `to`.  rename() does not replace an
 * existing file on every platform.  There the caller's `to` is first moved
 * aside, and put back if `from` still cannot take its place, so a failure
 * never loses it.  `to` must not be a directory.  1 on success.  (The
 * adviser's replace_file() above also clears `to` when `from` is empty.) */
static int install_file(const char *from, const char *to)
{
    struct stat st;
    char old[1100];
    int fd;

    if (rename(from, to) == 0)
        return 1;
    if (stat(from, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;
    if (stat(to, &st) != 0 || S_ISDIR(st.st_mode))
        return 0;
    if ((size_t)snprintf(old, sizeof(old), "%s.vjbench-old-XXXXXX", to)
            >= sizeof(old))
        return 0;
    fd = mkstemp(old);
    if (fd < 0)
        return 0;
    close(fd);
    if (remove(old) != 0 || rename(to, old) != 0)
    {
        remove(old);
        return 0;
    }
    if (rename(from, to) != 0)
    {
        rename(old, to);
        return 0;
    }
    remove(old);
    return 1;
}

/* The directory part of `path` ("." when it has none) into `dir`.  0 when
 * it does not fit. */
static int parent_dir(const char *path, char *dir, size_t size)
{
    const char *slash = strrchr(path, '/');
    size_t len;

    if (!slash)
    {
        snprintf(dir, size, ".");
        return 1;
    }
    len = slash == path ? 1 : (size_t)(slash - path);
    if (len >= size)
        return 0;
    memcpy(dir, path, len);
    dir[len] = '\0';
    return 1;
}

#ifndef _WIN32
/* The descriptor that a name such as /dev/stdout, /dev/fd/N or
 * /proc/self/fd/N stands for, or -1 for any other name. */
static int fd_of_name(const char *p)
{
    const char *n = NULL;
    char *end;
    long v;

    if (!strcmp(p, "/dev/stdin"))
        return 0;
    if (!strcmp(p, "/dev/stdout"))
        return 1;
    if (!strcmp(p, "/dev/stderr"))
        return 2;
    if (!strncmp(p, "/dev/fd/", 8))
        n = p + 8;
    else if (!strncmp(p, "/proc/self/fd/", 14))
        n = p + 14;
#ifdef __APPLE__
    else
    {
        /* A symlink to the directory leaves the final component (N)
         * unchanged. Resolve only its parent: realpath on the full
         * name can substitute the redirected file's basename for N. */
        char dir[1024], *parent;

        if (parent_dir(p, dir, sizeof(dir)))
        {
            parent = realpath(dir, NULL);
            if (parent && !strcmp(parent, "/dev/fd"))
            {
                n = strrchr(p, '/');
                n = n ? n + 1 : p;
            }
            free(parent);
        }
    }
#endif
    if (!n || *n < '0' || *n > '9')
        return -1;
    errno = 0;
    v = strtol(n, &end, 10);
    if (errno || *end || v > 65535)
        return -1;
    return (int)v;
}

/* The path of the file that descriptor fd has open, into buf: 1, or 0
 * when it has none (a pipe, a terminal) or it cannot be found. */
static int fd_path(int fd, char *buf, size_t cap)
{
#if defined(F_GETPATH) && defined(MAXPATHLEN)
    char p[MAXPATHLEN];

    if (fcntl(fd, F_GETPATH, p) == -1 || p[0] != '/' || strlen(p) >= cap)
        return 0;
    strcpy(buf, p);
    return 1;
#else
    char lnk[64], p[1024];
    ssize_t n;

    sprintf(lnk, "/proc/self/fd/%d", fd);
    n = readlink(lnk, p, sizeof(p) - 1);
    if (n <= 0 || (size_t)n >= sizeof(p) - 1 || p[0] != '/'
        || (size_t)n >= cap)
        return 0;
    p[n] = '\0';
    strcpy(buf, p);
    return 1;
#endif
}

/* The --out that is not a regular file, opened for the last write as the
 * file checked before the run (fstat for descriptors, stat otherwise).  A name changed
 * since, such as a FIFO swapped for a link to the ROM, is refused before
 * anything is cut or written: the open has no O_TRUNC, and only the
 * checked file, when stdout's file reached through /dev/stdout is a
 * regular one, is emptied (Qodo on #1337). */
static FILE *open_checked_out(const char *path, dev_t dev, ino_t ino)
{
    struct stat st;
    FILE *f;
    int fd = open(path, O_WRONLY | O_NOCTTY);

    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0 || st.st_dev != dev || st.st_ino != ino)
    {
        fprintf(stderr, "vjbench: '%s' is not the file checked before "
                        "the run; nothing written to it\n", path);
        close(fd);
        return NULL;
    }
    /* Darwin duplicates the descriptor with its current offset.
     * Truncating alone would leave a zero-filled gap before the JSON. */
    if (S_ISREG(st.st_mode)
        && (lseek(fd, 0, SEEK_SET) < 0 || ftruncate(fd, 0) != 0))
    {
        close(fd);
        return NULL;
    }
    f = fdopen(fd, "w");
    if (!f)
        close(fd);
    return f;
}
#endif

/* Copy what was written to the temp file `src` into `dst`, which is
 * closed unless it is stdout.  Returns 1 when every byte was written. */
static int copy_stream(FILE *src, FILE *dst)
{
    char buf[4096];
    size_t got;
    int ok;

    rewind(src);
    ok = 1;
    while ((got = fread(buf, 1, sizeof(buf), src)) > 0)
        if (fwrite(buf, 1, got, dst) != got)
        {
            ok = 0;
            break;
        }
    if (ferror(src) || ferror(dst))
        ok = 0;
    if (dst == stdout)
    {
        if (fflush(dst) != 0)
            ok = 0;
    }
    else if (fclose(dst) != 0)
        ok = 0;
    return ok;
}

/* 1 when paths `a` and `b` name the same file: the same text, the same
 * existing file (device and inode, so "./x" and "x" and links match), or,
 * when neither exists yet, the same name in the same directory. */
static int same_destination(const char *a, const char *b)
{
    struct stat sa, sb;
    char da[1024], db[1024];
    const char *ba, *bb;
    int ea, eb;

    if (!strcmp(a, b))
        return 1;
    ea = stat(a, &sa) == 0;
    eb = stat(b, &sb) == 0;
    if (ea && eb)
        return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
    if (ea || eb)
        return 0;
    ba = strrchr(a, '/');
    bb = strrchr(b, '/');
    ba = ba ? ba + 1 : a;
    bb = bb ? bb + 1 : b;
    if (strcmp(ba, bb))
        return 0;
    if (!parent_dir(a, da, sizeof(da)) || !parent_dir(b, db, sizeof(db)))
        return 0;
    if (stat(da, &sa) != 0 || stat(db, &sb) != 0)
        return 0;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* Read the hot-spot report back: one JSON object whose window must be the
 * measured frames exactly.  Returns a malloc'd copy with trailing white
 * space removed, or NULL with a message on stderr. */
static char *read_hotspots(const char *path, unsigned warmup, unsigned frames)
{
    FILE *f = fopen(path, "rb");
    char *buf = NULL;
    const char *win;
    double first = 0.0, n = 0.0;
    long len;
    size_t end;

    if (!f)
    {
        fprintf(stderr, "vjbench: the core wrote no hot-spot report to "
                        "'%s' -- it needs a core with the hot-spot profiler "
                        "(docs/profiling.md)\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) > 0
        && fseek(f, 0, SEEK_SET) == 0)
    {
        buf = (char *)malloc((size_t)len + 1);
        if (buf && fread(buf, 1, (size_t)len, f) == (size_t)len)
            buf[len] = '\0';
        else
        {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    if (!buf)
    {
        fprintf(stderr, "vjbench: cannot read the hot-spot report '%s'\n",
                path);
        return NULL;
    }
    end = strlen(buf);
    while (end > 0 && (buf[end - 1] == '\n' || buf[end - 1] == '\r'
                       || buf[end - 1] == ' '))
        buf[--end] = '\0';
    win = strstr(buf, "\"window\":{");
    if (buf[0] != '{' || end == 0 || buf[end - 1] != '}' || !win
        || !json_num(win, NULL, "first_frame", &first)
        || !json_num(win, NULL, "frames", &n))
    {
        fprintf(stderr, "vjbench: the hot-spot report is not in the "
                        "documented format\n");
        free(buf);
        return NULL;
    }
    if ((unsigned)first != warmup + 1 || (unsigned)n != frames)
    {
        fprintf(stderr, "vjbench: the hot-spot report covers frames %u+%u, "
                        "expected %u+%u\n", (unsigned)first, (unsigned)n,
                warmup + 1, frames);
        free(buf);
        return NULL;
    }
    return buf;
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
    fprintf(out, "},\n  \"events\":");
    /* Only when every measured frame carried them: a partial sum would
     * read as a lower rate. */
    if (bt->ev_frames == bt->frames)
    {
        double acc = bt->ev[E_ROW_HITS] + bt->ev[E_PAGE_MISSES];

        fprintf(out, "{");
        for (c = 0; c < E__N; c++)
            fprintf(out, "%s\"%s\":%.0f", c ? "," : "", ev_names[c],
                    bt->ev[c]);
        fprintf(out, "},\"dram_page_miss_pct\":%.3f",
                acc > 0.0 ? bt->ev[E_PAGE_MISSES] * 100.0 / acc : 0.0);
    }
    else
        fprintf(out, "null,\"dram_page_miss_pct\":null");
    fprintf(out, "}");
}

/* The directory part of `path` ("." when it has none) into buf. */
static void dir_part(const char *path, char *buf, size_t cap)
{
    const char *slash = strrchr(path, '/');
    size_t n;

    if (!slash)
    {
        snprintf(buf, cap, ".");
        return;
    }
    n = (size_t)(slash - path);
    if (n == 0)
        n = 1;   /* "/name": the root */
    if (n >= cap)
        n = cap - 1;
    memcpy(buf, path, n);
    buf[n] = '\0';
}

/* Same name in the same directory (by device and inode). */
static int same_dir_entry(const char *a, const char *b)
{
    char da[1024], db[1024];
    struct stat sa, sb;
    const char *na = strrchr(a, '/'), *nb = strrchr(b, '/');

    na = na ? na + 1 : a;
    nb = nb ? nb + 1 : b;
    if (strcmp(na, nb) != 0 || !na[0])
        return 0;
    dir_part(a, da, sizeof(da));
    dir_part(b, db, sizeof(db));
    if (stat(da, &sa) != 0 || stat(db, &sb) != 0)
        return 0;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* Whether two paths name the same file: the same text, or (both
 * existing) the same device and inode, or (one not written yet) the same
 * name in the same directory.  Used for the bus trace path, which is
 * checked before the run; --dump-hw uses dump_same_file() below. */
static int same_path(const char *a, const char *b)
{
    struct stat sa, sb;

    if (!a || !b || !a[0] || !b[0])
        return 0;
    if (!strcmp(a, b))
        return 1;
    if (stat(a, &sa) == 0 && stat(b, &sb) == 0)
        return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
    /* One does not exist (yet): two spellings of one path still name one
     * file once it is written ($D/./p.txt and $D/p.txt), so compare the
     * directories and the names in them. */
    return same_dir_entry(a, b);
}

/* Whether the directory holding `path` is /dev or /proc, or under one,
 * also when reached through a linked directory (/tmp/d/1 with /tmp/d a
 * link to /proc/self/fd) or a bind mount of /proc: a name there is a
 * device or a descriptor's file, not one to replace. */
static int special_dir(const char *path)
{
    char dir[1024];
    char *r;
    struct stat sd, sp, sr;
    int hit = 0;

    dir_part(path, dir, sizeof(dir));
    r = realpath(dir, NULL);
    if (r)
    {
        hit = !strcmp(r, "/dev") || !strncmp(r, "/dev/", 5)
              || !strcmp(r, "/proc") || !strncmp(r, "/proc/", 6);
        /* /dev/shm holds ordinary files (a tmpfs), replaced like any
         * other (Qodo on #1337). */
        if (!strcmp(r, "/dev/shm") || !strncmp(r, "/dev/shm/", 9))
            hit = 0;
        free(r);
    }
    /* Only where /proc is a mount of its own: else every directory on
     * the root file system would match. */
    if (!hit && stat(dir, &sd) == 0 && stat("/proc", &sp) == 0
        && stat("/", &sr) == 0 && sp.st_dev != sr.st_dev
        && sd.st_dev == sp.st_dev)
        hit = 1;
    return hit;
}

/* Where a write through `path` lands when it is a symbolic link, the
 * links followed (at most 8), into buf: 1, 0 when `path` is not a link,
 * or -1 when it is one whose end cannot be worked out (a longer chain, a
 * link that cannot be read, a path too long), which a caller that must
 * know the destination treats as unsafe.  The target need not exist: a
 * dangling --out link still names the file the JSON is written to.
 * `special`, when given, is set when the path or a link on the way is
 * under /dev or /proc (/dev/stdout, /proc/self/fd/N), whose end is a
 * descriptor's file rather than a name to replace.  That is judged by
 * where each one really sits (special_dir), not only by its spelling, so
 * a linked directory leading into /proc counts too (Qodo on #1337). */
static int link_target(const char *path, char *buf, size_t cap,
                       int *special)
{
    char cur[1024], tgt[1024], dir[1024];
    struct stat st;
    ssize_t n;
    size_t dl;
    int depth, linked = 0;

    if (special)
        *special = 0;
    if (strlen(path) >= sizeof(cur))
        return lstat(path, &st) == 0 && S_ISLNK(st.st_mode) ? -1 : 0;
    strcpy(cur, path);
    for (depth = 0;; depth++)
    {
        if (special && !*special
            && ((!strncmp(cur, "/dev/", 5) && strncmp(cur, "/dev/shm/", 9))
                || !strncmp(cur, "/proc/", 6) || special_dir(cur)))
            *special = 1;
        if (lstat(cur, &st) != 0 || !S_ISLNK(st.st_mode))
            break;
        if (depth == 8)
            return -1;
        n = readlink(cur, tgt, sizeof(tgt) - 1);
        if (n <= 0 || (size_t)n >= sizeof(tgt) - 1)
            return -1;
        tgt[n] = '\0';
        if (tgt[0] == '/')
            strcpy(cur, tgt);
        else
        {
            dir_part(cur, dir, sizeof(dir));
            dl = strlen(dir);
            if (dl + 1 + (size_t)n >= sizeof(cur))
                return -1;
            memcpy(cur, dir, dl);
            cur[dl] = '/';
            memcpy(cur + dl + 1, tgt, (size_t)n + 1);
        }
        linked = 1;
    }
    if (!linked)
        return 0;
    if (strlen(cur) >= cap)
        return -1;
    strcpy(buf, cur);
    return 1;
}

/* Whether the trace path names `other`, also through a link `other` is
 * (which may point at a trace file not written yet). */
static int trace_clash(const char *trace, const char *other)
{
    char tgt[1024];

    if (same_path(trace, other))
        return 1;
    return other && link_target(other, tgt, sizeof(tgt), NULL) > 0
           && same_path(trace, tgt);
}

/* Whether `path` is an existing entry in directory `dir` or below it:
 * the core reads its BIOS images from the system directory and named
 * sub-directories of it, so the trace must not replace one there.  The
 * directories are compared by device and inode, walking up with "..". */
static int existing_under_dir(const char *path, const char *dir)
{
    char cur[1024];
    struct stat st, sd, sc, sp;
    size_t len;
    int depth;

    if (!path || !dir || !dir[0] || lstat(path, &st) != 0
        || stat(dir, &sd) != 0)
        return 0;
    dir_part(path, cur, sizeof(cur));
    if (stat(cur, &sc) != 0)
        return 0;
    for (depth = 0; depth < 64; depth++)
    {
        if (sc.st_dev == sd.st_dev && sc.st_ino == sd.st_ino)
            return 1;
        len = strlen(cur);
        if (len + 4 > sizeof(cur))
            return 0;
        memcpy(cur + len, "/..", 4);
        if (stat(cur, &sp) != 0
            || (sp.st_dev == sc.st_dev && sp.st_ino == sc.st_ino))
            return 0;   /* the root */
        sc = sp;
    }
    return 0;
}

/* Whether the trace path names a BIOS image the core looks up in the
 * system directory `dir` (the harness gives /tmp when --system-dir is
 * not set): the names and sub-directories load_external_cart_boot_rom,
 * load_external_cd_bios and the Model-M boot ROM search in libretro.c.
 * trace_clash() also catches a link there to a file elsewhere. */
static int bios_clash(const char *trace, const char *dir)
{
    static const char *const names[] = {
        "jagboot.rom", "boot.rom", "boot0.rom", "jagboot_m.rom",
        "[BIOS] Atari Jaguar (World).j64",
        "[BIOS] Atari Jaguar Stubulator '94 (World).j64",
        "[BIOS] Atari Jaguar Stubulator '93 (World).j64",
        "[BIOS] Atari Jaguar CD (World).j64",
        "[BIOS] Atari Jaguar CD (World).rom",
        "[BIOS] Atari Jaguar CD (World).bin",
        "[BIOS] Atari Jaguar Developer CD (World).j64",
        "[BIOS] Atari Jaguar Developer CD (World).rom",
        "[BIOS] Atari Jaguar Developer CD (World).bin",
        "jaguarcd_bios.bin", "jagcd_bios.bin", "jaguarcd.bin", "jagcd.bin",
        "Jaguar CD BIOS.rom", "Jaguar CD BIOS.bin",
        NULL
    };
    static const char *const subs[] = {
        "", "Atari - Jaguar/", "Atari - Jaguar CD/", "jaguar/", "jaguarcd/",
        NULL
    };
    char path[1200];
    int n, d;

    for (d = 0; subs[d]; d++)
        for (n = 0; names[n]; n++)
        {
            snprintf(path, sizeof(path), "%s/%s%s", dir, subs[d], names[n]);
            if (trace_clash(trace, path))
                return 1;
        }
    return 0;
}

/* The trace file's access lines (everything that is not a # comment),
 * and whether its closing "# end:" line says the count was reached.
 * Returns -1 when the file cannot be read. */
static long count_trace_lines(const char *path, int *complete)
{
    FILE *f = fopen(path, "r");
    char line[512];
    long n = 0;
    int at_start = 1;

    *complete = 0;
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f))
    {
        if (at_start && line[0] != '#' && line[0] != '\n')
            n++;
        if (at_start && !strncmp(line, "# end: ", 7))
            *complete = 1;
        at_start = strchr(line, '\n') != NULL;
    }
    fclose(f);
    return n;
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

/* Nonzero when A and B name the same file, or would once created: the
 * timeline checks, made before either file exists.  (dump_same_file() below
 * is the --dump-hw one, which matches a not-yet-created file by string
 * only and asks again once the dump exists.) */
static int same_target(const char *a, const char *b)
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
    const char *tl_csv = NULL, *tl_json = NULL, *tl_lines = NULL;
    unsigned tl_frame = 0;
    const char *itrace_path = NULL, *itrace_cpu = "both";
    char itrace_frames[32] = "";
    unsigned itrace_start = 0, itrace_count = 0;
    char itrace_part[ITRACE_PATH_MAX + sizeof(ITRACE_PART_SUFFIX)];
    long itrace_rows = -1;
    const char *trace_spec = NULL, *trace_out = NULL, *env_trace;
    const char *inh_trace = NULL;   /* a VJ_BUS_TRACE the core keeps */
    long trace_lines = 0;
    int trace_complete = 0;
    const char *dump_path = NULL;
    const char *system_dir = NULL;
    const char *tmpdir;
    char profile_path[1024], advisor_path[1024], advisor_dest[1024];
    char *advisor_line = NULL;
    char hs_path[1024], hs_dest[1024], num[32], out_tmp[1100];
    char *hotspots = NULL;
    const char *env_hs;
    unsigned hs_top = 0;
    int want_hs = 0, own_hs = 0, own_out = 0;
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
    int stale_profile = 0;
    struct stat st;
    /* Files the run reads or writes besides the trace: the trace path
     * must not name one (it is removed, then written by the core). */
    const char *other_files[16];
    char out_link[1024];
    const char *out_dest = NULL, *fault = NULL;
    int out_direct = 0, out_linked = 0, out_special = 0, out_fd = -1;
    dev_t out_dev = 0;
    ino_t out_ino = 0;
    int num_other = 0, k;
    int want_advisor = 0, own_advisor = 0;
    const char *env_advisor;
    const char *adv_env;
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
        if (!strcmp(arg, "--advisor"))
        {
            want_advisor = 1;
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
            if (num_other < (int)(sizeof(other_files) / sizeof(other_files[0])))
                other_files[num_other++] = arg;
            continue;
        }
        /* Every other flag takes a value.  The harness skips a flag it
         * does not know and drops one with no value, so a typo would
         * still print a result, of a different run: refuse it here. */
        if (strcmp(arg, "--warmup") && strcmp(arg, "--out")
            && strcmp(arg, "--frames") && strcmp(arg, "--press")
            && strcmp(arg, "--option") && strcmp(arg, "--load-state")
            && strcmp(arg, "--system-dir") && strcmp(arg, "--hotspots")
            && strcmp(arg, "--timeline-frame")
            && strcmp(arg, "--timeline-csv") && strcmp(arg, "--timeline-json")
            && strcmp(arg, "--timeline-lines")
            && strcmp(arg, "--instr-trace")
            && strcmp(arg, "--instr-trace-cpu")
            && strcmp(arg, "--instr-trace-frames")
            && strcmp(arg, "--bus-trace") && strcmp(arg, "--bus-trace-out")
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
        /* The timeline flags are ours alone: the core reads them from
         * the environment, set below. */
        if (!strcmp(arg, "--timeline-frame"))
        {
            if (!parse_count(val, strlen(val), 1, &tl_frame))
            {
                fprintf(stderr, "vjbench: bad --timeline-frame '%s'\n", val);
                rc = 2;
                goto done;
            }
            continue;
        }
        if (!strcmp(arg, "--timeline-csv") || !strcmp(arg, "--timeline-json"))
        {
            if (!val[0])
            {
                fprintf(stderr, "vjbench: %s needs a file name\n", arg);
                rc = 2;
                goto done;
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
                || hi < lo || hi > 1023)
            {
                /* The core clamps a line past 1023 (the last line the
                 * 11-bit halfline counter reaches) without a word. */
                fprintf(stderr, "vjbench: bad --timeline-lines '%s' (want "
                                "FIRST:LAST, lines 0-1023)\n", val);
                rc = 2;
                goto done;
            }
            tl_lines = val;
            continue;
        }
        if (!strcmp(arg, "--hotspots"))
        {
            if (!parse_count(val, strlen(val), 1, &hs_top)
                || hs_top > HOTSPOT_MAX_TOP)
            {
                fprintf(stderr, "vjbench: bad --hotspots '%s' (want 1-%d)\n",
                        val, HOTSPOT_MAX_TOP);
                rc = 2;
                goto done;
            }
            want_hs = 1;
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
        if ((!strcmp(arg, "--load-state") || !strcmp(arg, "--system-dir"))
            && num_other < (int)(sizeof(other_files) / sizeof(other_files[0])))
            other_files[num_other++] = val;
        if (!strcmp(arg, "--system-dir"))
            system_dir = val;
        if (!strcmp(arg, "--bus-trace"))
        {
            /* The core checks the grammar and says no by writing no
             * file (checked after the load); refuse the obvious here. */
            if (val[0] < '1' || val[0] > '9'
                || strspn(val, "0123456789@+,:gpuds") != strlen(val)
                || strlen(val) > 64)
            {
                fprintf(stderr, "vjbench: bad --bus-trace '%s' (want "
                                "N[@FRAME][+CLK][,gpudsp[:WINDOW]])\n", val);
                rc = 2;
                goto done;
            }
            trace_spec = val;
            continue;
        }
        if (!strcmp(arg, "--bus-trace-out"))
        {
            if (!val[0])
            {
                fprintf(stderr, "vjbench: empty --bus-trace-out\n");
                rc = 2;
                goto done;
            }
            trace_out = val;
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
            if (num_other < (int)(sizeof(other_files) / sizeof(other_files[0])))
                other_files[num_other++] = val;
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

    /* The bus timeline, like the bus profile below, is configured from
     * the environment before the core reads its options. */
    if ((tl_csv || tl_json || tl_lines) && !tl_frame)
    {
        fprintf(stderr, "vjbench: --timeline-csv/-json/-lines need "
                        "--timeline-frame\n");
        rc = 2;
        goto done;
    }
    if (tl_frame && !tl_csv && !tl_json)
    {
        fprintf(stderr, "vjbench: --timeline-frame needs --timeline-csv "
                        "and/or --timeline-json\n");
        rc = 2;
        goto done;
    }
    /* One file for both: the JSON would overwrite the CSV, and both
     * would still pass for written. */
    if (tl_csv && tl_json && same_target(tl_csv, tl_json))
    {
        fprintf(stderr, "vjbench: --timeline-csv and --timeline-json name "
                        "the same file\n");
        rc = 2;
        goto done;
    }
    /* Nor the report's: it is written last and would replace the
     * timeline after the check that the core wrote it. */
    if (out_path && ((tl_csv && same_target(tl_csv, out_path))
                     || (tl_json && same_target(tl_json, out_path))))
    {
        fprintf(stderr, "vjbench: --out names a timeline file\n");
        rc = 2;
        goto done;
    }
    /* Nor the dump's: the timeline replaces its file after the run, and
     * would drop the dump written during it. */
    if (want_dump && dump_path
        && ((tl_csv && same_target(tl_csv, dump_path))
            || (tl_json && same_target(tl_json, dump_path))))
    {
        fprintf(stderr, "vjbench: --dump-hw-out names a timeline file\n");
        rc = 2;
        goto done;
    }
    if (!tl_frame)
    {
        /* One left in the caller's environment would record a frame
         * nobody asked this run for. */
        unsetenv("VJ_BUS_TIMELINE_FRAME");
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
        snprintf(profile_path, sizeof(profile_path), "%s", env_profile);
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
        /* Removed below, once the trace path has been checked against it
         * (a removed file has no inode to compare). */
        stale_profile = 1;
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
        /* One left unset, the core would read the caller's value: another
         * frame, or a path it would write in place of the temp file. */
        if (setenv("VJ_BUS_TIMELINE_FRAME", num, 1) != 0
            || setenv("VJ_BUS_TIMELINE_CSV",
                      tl_csv_tmp ? tl_csv_tmp : "", 1) != 0
            || setenv("VJ_BUS_TIMELINE_JSON",
                      tl_json_tmp ? tl_json_tmp : "", 1) != 0
            || setenv("VJ_BUS_TIMELINE_LINES",
                      tl_lines ? tl_lines : "", 1) != 0)
        {
            fprintf(stderr, "vjbench: cannot set the bus timeline "
                            "environment: %s\n", strerror(errno));
            goto fail;
        }
    }

    /* Hot-spot report.  A VJ_HOTSPOT_PROFILE path the caller set turns it
     * on.  The core always writes to a temp file of ours, so this run's
     * report is the only one read back.  A path the caller set is replaced
     * only once the run has succeeded (the temp sits beside it so the
     * rename stays on one filesystem): a run that fails leaves it as it
     * was. */
    /* Without --bus-trace, a VJ_BUS_TRACE the caller set stays theirs
     * and the core writes it: the run's other outputs must keep off it
     * just as off one --bus-trace names. */
    if (!trace_spec)
    {
        env_trace = getenv("VJ_BUS_TRACE");
        if (env_trace && env_trace[0])
            inh_trace = env_trace;
    }

    env_hs = getenv("VJ_HOTSPOT_PROFILE");
    hs_path[0] = '\0';
    hs_dest[0] = '\0';
    if (env_hs && env_hs[0] && strlen(env_hs) + 16 >= sizeof(hs_dest))
    {
        fprintf(stderr, "vjbench: VJ_HOTSPOT_PROFILE is too long (%lu "
                        "bytes, at most %lu)\n", (unsigned long)strlen(env_hs),
                (unsigned long)(sizeof(hs_dest) - 17));
        if (own_profile)
            remove(profile_path);
        rc = 2;
        goto done;
    }
    if (env_hs && env_hs[0])
    {
        struct stat st;

        want_hs = 1;
        snprintf(hs_dest, sizeof(hs_dest), "%s", env_hs);
        /* The report is a file: a directory here is the caller's, and
         * must neither be replaced nor removed. */
        if (stat(hs_dest, &st) == 0 && S_ISDIR(st.st_mode))
        {
            fprintf(stderr, "vjbench: VJ_HOTSPOT_PROFILE '%s' is a "
                            "directory, not a file\n", hs_dest);
            if (own_profile)
                remove(profile_path);
            rc = 2;
            goto done;
        }
        /* The report replaces what is at its path once the run succeeds:
         * it must not be the core, the ROM or another input, the bus
         * profile, a VJ_ADVISOR report, a VJ_BUS_TRACE the caller set, a
         * timeline file, a file already in the system
         * directory, or a BIOS image the core loads from there (or from
         * /tmp by default), also through a link. */
        for (k = 0; k < num_other; k++)
            if (trace_clash(hs_dest, other_files[k]))
                break;
        if (k < num_other || trace_clash(hs_dest, profile_path)
            || trace_clash(hs_dest, getenv("VJ_ADVISOR"))
            || trace_clash(hs_dest, inh_trace)
            || (tl_csv && trace_clash(hs_dest, tl_csv))
            || (tl_json && trace_clash(hs_dest, tl_json))
            || existing_under_dir(hs_dest, system_dir)
            || bios_clash(hs_dest, system_dir ? system_dir : "/tmp"))
        {
            fprintf(stderr, "vjbench: VJ_HOTSPOT_PROFILE '%s' is an input "
                            "or another output of the run: give it its "
                            "own path\n", hs_dest);
            if (own_profile)
                remove(profile_path);
            rc = 2;
            goto done;
        }
        /* --out would truncate the report it names: keep them apart. */
        if (out_path && same_destination(out_path, hs_dest))
        {
            fprintf(stderr, "vjbench: --out and VJ_HOTSPOT_PROFILE name "
                            "the same file ('%s'): give them different "
                            "paths\n", out_path);
            if (own_profile)
                remove(profile_path);
            rc = 2;
            goto done;
        }
    }
    if (want_hs)
    {
        if (hs_dest[0])
            snprintf(hs_path, sizeof(hs_path), "%s.vjbench-XXXXXX", hs_dest);
        else
        {
            tmpdir = getenv("TMPDIR");
            if (!tmpdir || !tmpdir[0] || strlen(tmpdir) > 900)
                tmpdir = "/tmp";
            snprintf(hs_path, sizeof(hs_path), "%s/vjbench-hs-XXXXXX",
                     tmpdir);
        }
        fd = mkstemp(hs_path);
        if (fd < 0)
        {
            fprintf(stderr, "vjbench: cannot create a temp file for the "
                            "hot-spot report ('%s')\n", hs_path);
            goto fail;
        }
        close(fd);
        /* The core writes the report only at the end of the window: an
         * empty file left here would read as a broken report. */
        remove(hs_path);
        own_hs = 1;
        setenv("VJ_HOTSPOT_PROFILE", hs_path, 1);
    }

    /* The bus trace, like the profile, is configured when the core reads
     * its options.  Without --bus-trace, a VJ_BUS_TRACE the caller set
     * stays theirs: the core traces, and the JSON says nothing of it. */
    if (trace_spec)
    {
        env_trace = getenv("VJ_BUS_TRACE");
        if (!trace_out)
            trace_out = (env_trace && env_trace[0]) ? env_trace
                                                    : DEFAULT_TRACE_FILE;
        if (strlen(trace_out) >= 1000)
        {
            fprintf(stderr, "vjbench: --bus-trace-out path too long\n");
            goto fail;
        }
        /* Removed below and written by the core: refuse a path that is
         * also the bus profile (the core would write both to one file),
         * the JSON output (also through a link to it), the core, the
         * ROM, another input, or a file already in the system directory
         * (a BIOS image the core loads from there) or a BIOS the core
         * would load through a link there, or from /tmp by default.  A
         * VJ_ADVISOR file the caller set is refused too: the adviser's
         * report replaces it once the run succeeds.  So is a
         * VJ_HOTSPOT_PROFILE file the caller set, for the same reason. */
        for (k = 0; k < num_other; k++)
            if (trace_clash(trace_out, other_files[k]))
                break;
        if (itrace_path)
            snprintf(itrace_part, sizeof(itrace_part), "%s%s", itrace_path,
                     ITRACE_PART_SUFFIX);
        if (k < num_other || trace_clash(trace_out, profile_path)
            || trace_clash(trace_out, getenv("VJ_ADVISOR"))
            || (hs_dest[0] && trace_clash(trace_out, hs_dest))
            || trace_clash(trace_out, out_path)
            || (tl_csv && trace_clash(trace_out, tl_csv))
            || (tl_json && trace_clash(trace_out, tl_json))
            || (itrace_path && (trace_clash(trace_out, itrace_path)
                                || trace_clash(trace_out, itrace_part)))
            || existing_under_dir(trace_out, system_dir)
            || bios_clash(trace_out, system_dir ? system_dir : "/tmp"))
        {
            fprintf(stderr, "vjbench: the bus trace path '%s' is also "
                            "another file of this run\n", trace_out);
            goto fail;
        }
        /* Only a file (or a link, which remove() takes away, not what it
         * points to) is replaced: never a directory, a device or a
         * pipe. */
        if (lstat(trace_out, &st) == 0 && !S_ISREG(st.st_mode)
            && !S_ISLNK(st.st_mode))
        {
            fprintf(stderr, "vjbench: the bus trace path '%s' is not a "
                            "regular file\n", trace_out);
            goto fail;
        }
    }
    /* The JSON written over the trace the caller asked for, or a timeline
     * replacing it, would leave no trace and still exit 0. */
    else if (inh_trace
             && (trace_clash(inh_trace, out_path)
                 || (want_dump && trace_clash(inh_trace, dump_path))
                 || (tl_csv && trace_clash(inh_trace, tl_csv))
                 || (tl_json && trace_clash(inh_trace, tl_json))))
    {
        fprintf(stderr, "vjbench: VJ_BUS_TRACE '%s' is also another file "
                        "of this run\n", inh_trace);
        if (own_profile)
            remove(profile_path);
        if (own_hs)
            remove(hs_path);
        rc = 2;
        goto done;
    }

    /* The adviser's report replaces this file once the run succeeds:
     * it must not be --out, the --dump-hw-out file, the bus profile,
     * the hot-spot report, a VJ_BUS_TRACE the caller set, a timeline
     * file, an input, a file in the system directory
     * or a BIOS image the core loads, also through a link. */
    adv_env = getenv("VJ_ADVISOR");
    for (k = 0; adv_env && adv_env[0] && k < num_other; k++)
        if (trace_clash(adv_env, other_files[k]))
            break;
    if (adv_env && adv_env[0]
        && (k < num_other || trace_clash(adv_env, out_path)
            || (want_dump && trace_clash(adv_env, dump_path))
            || trace_clash(adv_env, profile_path)
            || (hs_dest[0] && trace_clash(adv_env, hs_dest))
            || trace_clash(adv_env, inh_trace)
            || (tl_csv && trace_clash(adv_env, tl_csv))
            || (tl_json && trace_clash(adv_env, tl_json))
            || existing_under_dir(adv_env, system_dir)
            || bios_clash(adv_env, system_dir ? system_dir : "/tmp")))
    {
        fprintf(stderr, "vjbench: VJ_ADVISOR '%s' is an input or "
                        "another output of the run: give it its own "
                        "path\n", adv_env);
        if (own_profile)
            remove(profile_path);
        if (own_hs)
            remove(hs_path);
        rc = 2;
        goto done;
    }

    /* An --out that is a link is written through, not replaced: what it
     * points to, also when that does not exist yet, must not be an
     * input, a BIOS image, a file in the system directory or another
     * output of the run (the instruction trace and the timeline files
     * included, which the run makes after this check).  A link whose end
     * cannot be worked out is refused too: it cannot be checked. */
    if (out_path)
    {
        char fdp[1024];
        struct stat fs;

        out_linked = link_target(out_path, out_link, sizeof(out_link),
                                 &out_special);
        out_fd = fd_of_name(out_linked > 0 ? out_link : out_path);
        if (out_fd < 0 && out_linked > 0)
            out_fd = fd_of_name(out_path);
        /* A descriptor's name (--out /dev/fd/3, or a link ending at one)
         * ends, on macOS, at the fdesc node rather than the file: the
         * checks below then use the path of the file the descriptor has
         * open, and a regular file whose path cannot be found is refused
         * (Qodo on #1342).  On Linux the links already end there. */
        if (out_fd >= 0 && out_linked >= 0)
        {
            struct stat named;

            if (fstat(out_fd, &fs) != 0)
                out_linked = -1;
            else
            {
                /* Pin the identity now, while checking for input aliases.
                 * Never refresh it from a reused descriptor at publish. */
                out_dev = fs.st_dev;
                out_ino = fs.st_ino;
                if (fd_path(out_fd, fdp, sizeof(fdp))
                    && stat(fdp, &named) == 0 && named.st_dev == out_dev
                    && named.st_ino == out_ino)
                {
                    strcpy(out_link, fdp);
                    out_linked = 1;
                    out_special = 1;
                }
                else if (S_ISREG(fs.st_mode))
                    out_linked = -1;
            }
        }
    }
    if (out_path && out_linked != 0)
    {
        if (itrace_path)
            snprintf(itrace_part, sizeof(itrace_part), "%s%s", itrace_path,
                     ITRACE_PART_SUFFIX);
        for (k = 0; k < num_other; k++)
            if (out_linked > 0 && trace_clash(out_link, other_files[k]))
                break;
        if (out_linked < 0 || k < num_other
            || trace_clash(out_link, profile_path)
            || (want_dump && trace_clash(out_link, dump_path))
            || (hs_dest[0] && trace_clash(out_link, hs_dest))
            || (adv_env && adv_env[0] && trace_clash(out_link, adv_env))
            || (trace_spec && trace_clash(out_link, trace_out))
            || trace_clash(out_link, inh_trace)
            || (itrace_path && (trace_clash(out_link, itrace_path)
                                || trace_clash(out_link, itrace_part)))
            || (tl_csv && trace_clash(out_link, tl_csv))
            || (tl_json && trace_clash(out_link, tl_json))
            || existing_under_dir(out_link, system_dir)
            || bios_clash(out_link, system_dir ? system_dir : "/tmp"))
        {
            if (out_linked < 0)
                fprintf(stderr, "vjbench: --out '%s' is a link (or a "
                                "descriptor) whose file cannot be worked "
                                "out (more than 8 links, or unreadable): "
                                "give it its own path\n", out_path);
            else
                fprintf(stderr, "vjbench: --out '%s' links to an input or "
                                "another output of the run: give it its "
                                "own path\n", out_path);
            if (own_profile)
                remove(profile_path);
            if (own_hs)
                remove(hs_path);
            rc = 2;
            goto done;
        }
    }

    /* A profile left by an earlier run must not be read back as this
     * run's if the core turns out to write none.  Like the trace, only a
     * file or a link is removed. */
    if (stale_profile && lstat(profile_path, &st) == 0
        && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
    {
        fprintf(stderr, "vjbench: the bus profile path '%s' is not a "
                        "regular file\n", profile_path);
        goto fail;
    }
    if (stale_profile && remove(profile_path) != 0 && errno != ENOENT)
    {
        fprintf(stderr, "vjbench: cannot replace the bus profile at "
                        "'%s'\n", profile_path);
        goto fail;
    }

    if (trace_spec)
    {
        /* An old file must not be read back as this run's. */
        if (remove(trace_out) != 0 && errno != ENOENT)
        {
            fprintf(stderr, "vjbench: cannot replace the bus trace at "
                            "'%s'\n", trace_out);
            goto fail;
        }
        setenv("VJ_BUS_TRACE", trace_out, 1);
        setenv("VJ_BUS_TRACE_SPEC", trace_spec, 1);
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
    /* The hot-spot report replaces its destination after the dump has
     * been written: keep them apart too. */
    if (want_dump && dump_path && hs_dest[0]
        && same_destination(dump_path, hs_dest))
    {
        fprintf(stderr, "vjbench: --dump-hw-out and VJ_HOTSPOT_PROFILE name "
                        "the same file ('%s'): give them different paths\n",
                dump_path);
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
        const char *taken[7], *what[7];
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
        taken[n_taken] = getenv("VJ_ADVISOR"); what[n_taken++] = "VJ_ADVISOR";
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

        /* Nor a BIOS image the core loads from the system directory (or
         * from /tmp by default), any file already there, the hot-spot
         * report, a VJ_BUS_TRACE the caller set, a timeline file, or
         * another input given on the command line. */
        for (k = 0; k < num_other; k++)
            if (trace_clash(itrace_path, other_files[k])
                || trace_clash(itrace_part, other_files[k]))
                break;
        if (k < num_other
            || (hs_dest[0] && (trace_clash(itrace_path, hs_dest)
                               || trace_clash(itrace_part, hs_dest)))
            || trace_clash(itrace_path, inh_trace)
            || trace_clash(itrace_part, inh_trace)
            || (tl_csv && (trace_clash(itrace_path, tl_csv)
                           || trace_clash(itrace_part, tl_csv)))
            || (tl_json && (trace_clash(itrace_path, tl_json)
                            || trace_clash(itrace_part, tl_json)))
            || existing_under_dir(itrace_path, system_dir)
            || existing_under_dir(itrace_part, system_dir)
            || bios_clash(itrace_path, system_dir ? system_dir : "/tmp")
            || bios_clash(itrace_part, system_dir ? system_dir : "/tmp"))
        {
            fprintf(stderr, "vjbench: --instr-trace '%s' is an input or "
                            "another output of the run, or a BIOS image: "
                            "give it its own path\n", itrace_path);
            if (own_profile)
                remove(profile_path);
            if (own_hs)
                remove(hs_path);
            { rc = 2; goto done; }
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

    /* The Performance Adviser: one report covering exactly the measured
     * frames.  Like the bus profile it must be in the environment before
     * the ROM loads; a VJ_ADVISOR path the caller set also turns it on.
     * The core always writes to a temp file of ours, so this run's report
     * is the only one read back.  A path the caller set is replaced only
     * once the run has succeeded (the temp sits beside it so the rename
     * stays on one filesystem): a run that fails leaves it as it was. */
    advisor_dest[0] = '\0';
    env_advisor = getenv("VJ_ADVISOR");
    if (env_advisor && env_advisor[0])
    {
        /* Room for the temp file's ".vjbench-XXXXXX" beside it.  A path
         * too long for that is refused, never swapped for another. */
        if (strlen(env_advisor) + 16 > sizeof(advisor_dest))
        {
            fprintf(stderr, "vjbench: the VJ_ADVISOR path is too long "
                            "(at most %u bytes)\n",
                    (unsigned)(sizeof(advisor_dest) - 16));
            if (own_profile)
                remove(profile_path);
            rc = 2;
            goto done;
        }
        want_advisor = 1;
        snprintf(advisor_dest, sizeof(advisor_dest), "%s", env_advisor);
    }
    if (want_advisor)
    {
        if (advisor_dest[0])
            snprintf(advisor_path, sizeof(advisor_path),
                     "%s.vjbench-XXXXXX", advisor_dest);
        else
        {
            tmpdir = getenv("TMPDIR");
            if (!tmpdir || !tmpdir[0] || strlen(tmpdir) > 900)
                tmpdir = "/tmp";
            snprintf(advisor_path, sizeof(advisor_path),
                     "%s/vjbench-adv-XXXXXX", tmpdir);
        }
        fd = mkstemp(advisor_path);
        if (fd < 0)
        {
            fprintf(stderr, "vjbench: cannot create a temp file for the "
                            "adviser report ('%s')\n", advisor_path);
            goto fail;
        }
        close(fd);
        /* Kept, not removed: the core reopens this file of ours with
         * fopen("w"), so no other process can put a symlink in its place
         * between the two.  Left empty, it means the core wrote no
         * report. */
        own_advisor = 1;
        /* Unchecked, a failed update would leave a caller's VJ_ADVISOR in
         * place: the core would write there, and the empty temp file
         * would then replace that report. */
        if (setenv("VJ_ADVISOR", advisor_path, 1) != 0)
        {
            fprintf(stderr, "vjbench: cannot set VJ_ADVISOR\n");
            goto fail;
        }
    }
    if (want_advisor)
    {
        char num[16];
        snprintf(num, sizeof(num), "%u", cfg.frames);
        if (setenv("VJ_ADVISOR_EVERY", num, 1) != 0)
        {
            fprintf(stderr, "vjbench: cannot set VJ_ADVISOR_EVERY\n");
            goto fail;
        }
        snprintf(num, sizeof(num), "%u", warmup);
        if (setenv("VJ_ADVISOR_SKIP", num, 1) != 0)
        {
            fprintf(stderr, "vjbench: cannot set VJ_ADVISOR_SKIP\n");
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

    /* One hot-spot window, exactly the measured frames.  The core reads
     * these when the game loads. */
    if (want_hs)
    {
        snprintf(num, sizeof(num), "%u", warmup);
        setenv("VJ_HOTSPOT_SKIP", num, 1);
        snprintf(num, sizeof(num), "%u", cfg.frames);
        setenv("VJ_HOTSPOT_FRAMES", num, 1);
        if (hs_top)
        {
            snprintf(num, sizeof(num), "%u", hs_top);
            setenv("VJ_HOTSPOT_TOP", num, 1);
        }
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
    /* The core opens the trace and writes its header while loading; no
     * file now means it refused the spec or the path, or predates #1311.
     * Say so before spending the run. */
    if (trace_spec)
    {
        FILE *tf = fopen(trace_out, "r");

        if (!tf)
        {
            fprintf(stderr, "vjbench: the core opened no bus trace at '%s' "
                            "-- a spec it refused (see its log), a path it "
                            "cannot write, or a core without the bus "
                            "trace\n", trace_out);
            harness_shutdown(&cfg);
            goto fail;
        }
        fclose(tf);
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
    own_profile = 0;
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
    if (trace_spec)
    {
        trace_lines = count_trace_lines(trace_out, &trace_complete);
        if (trace_lines < 0)
        {
            fprintf(stderr, "vjbench: cannot read the bus trace '%s'\n",
                    trace_out);
            goto fail;
        }
    }
    if (want_hs)
    {
        hotspots = read_hotspots(hs_path, warmup, cfg.frames);
        if (!hotspots)
            goto fail;
        /* A report for the caller stays in the temp file until the
         * benchmark output below has been written. */
        if (!hs_dest[0])
        {
            remove(hs_path);
            own_hs = 0;
        }
    }
    if (want_advisor)
    {
        if (!read_advisor_report(advisor_path, &advisor_line))
            fprintf(stderr, "vjbench: the adviser wrote no complete report "
                            "(\"advisor\" is null)\n");
        /* A caller's VJ_ADVISOR file is replaced only after the JSON has
         * been written (below): a run whose --out fails keeps it. */
        if (!advisor_dest[0])
        {
            remove(advisor_path);
            own_advisor = 0;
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
        goto fail;
    }

    /* The JSON is staged in a temp file and reaches stdout, or replaces
     * --out, only once every step that can fail has succeeded, so a run
     * that exits 1 prints no result and leaves an earlier --out file as
     * it was.  An --out that exists and is not a regular file (a symlink,
     * /dev/stdout, /dev/null, a FIFO) is staged in an unnamed temp file
     * and copied into it at the end instead: a rename would replace it,
     * or fail where no temp file can be made next to it.  A link to an
     * existing regular file (not one reached through /dev or /proc) is
     * staged beside that file and renamed over it, like a plain --out,
     * so a failed write never leaves it truncated; so is a dangling link,
     * whose file the rename makes.  A link to a directory is refused
     * here, before any report is published (Codex on #1337). */
    if (out_path)
    {
        struct stat st, sf;
        mode_t mask;
        int have = 0;

        out = NULL;
        out_dest = out_path;
        errno = 0;
        if (stat(out_path, &sf) == 0)
            have = 1;
        if (out_linked > 0 && !out_special
            && (have ? S_ISREG(sf.st_mode) : errno == ENOENT))
            out_dest = out_link;
        /* A descriptor's own name (/dev/fd/1) is written through too:
         * macOS lists it as the file it reaches, maybe a regular one, but
         * a temp file beside it cannot be made, nor renamed over it. */
        if (out_dest == out_path && have && !S_ISDIR(sf.st_mode)
                && ((lstat(out_path, &st) == 0
                     && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
                    || out_fd >= 0))
        {
            out = tmpfile();
            out_direct = 1;
            if (out_fd < 0)
            {
                out_dev = sf.st_dev;
                out_ino = sf.st_ino;
            }
        }
        /* Never a temp file renamed over the link itself: a link left
         * here (one whose end under /dev or /proc is missing) fails. */
        else if (!(out_linked > 0 && out_dest == out_path)
                && !(stat(out_dest, &st) == 0 && S_ISDIR(st.st_mode))
                && (size_t)snprintf(out_tmp, sizeof(out_tmp),
                                    "%s.vjbench-XXXXXX", out_dest)
                       < sizeof(out_tmp)
                && (fd = mkstemp(out_tmp)) >= 0)
        {
            own_out = 1;
            /* mkstemp() makes the file 0600: give it the mode fopen()
             * would have. */
            mask = umask(0);
            umask(mask);
            fchmod(fd, 0666 & ~mask);
            out = fdopen(fd, "w");
            if (!out)
                close(fd);
        }
    }
    else
        out = tmpfile();
    if (!out)
    {
        fprintf(stderr, "vjbench: cannot write '%s'\n",
                out_path ? out_path : "a temp file for the output");
        goto fail;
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
    fprintf(out, "\"video_hash\":\"%016llx\",\"timeline_frame\":",
            (unsigned long long)vs.run_hash);
    if (tl_frame)
        fprintf(out, "%u,\n", tl_frame);
    else
        fprintf(out, "null,\n");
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
    fprintf(out, ",\n\"bus_trace\":");
    if (trace_spec)
    {
        fprintf(out, "{\"spec\":");
        json_string(out, trace_spec);
        fprintf(out, ",\"file\":");
        json_string(out, trace_out);
        fprintf(out, ",\"lines\":%ld,\"complete\":%s}", trace_lines,
                trace_complete ? "true" : "false");
    }
    else
        fprintf(out, "null");
    if (want_advisor)
        fprintf(out, ",\n\"advisor\":%s",
                advisor_line ? advisor_line : "null");
    if (hotspots)
        fprintf(out, ",\n\"hotspots\":%s", hotspots);
    fprintf(out, ",\n\"host\":{\"deterministic\":false,"
                 "\"retro_run_ms_avg\":%.3f,\"retro_run_ms_p50\":%.3f,"
                 "\"retro_run_ms_p95\":%.3f,\"retro_run_ms_worst\":%.3f,"
                 "\"host_fps\":%.1f}}\n",
            ms_sum / (double)cfg.frames,
            percentile(sorted, cfg.frames, 0.50),
            percentile(sorted, cfg.frames, 0.95), ms_worst,
            ms_sum > 0.0 ? (double)cfg.frames * 1000.0 / ms_sum : 0.0);
    if ((!out_path || out_direct) && (fflush(out) != 0 || ferror(out)))
    {
        fprintf(stderr, "vjbench: error writing the output\n");
        goto fail;
    }
    if (out_path && !out_direct && fclose(out) != 0)
    {
        fprintf(stderr, "vjbench: error writing '%s'\n", out_path);
        goto fail;
    }
    /* Only now, with the output written, does the caller's earlier
     * report give way to this run's. */
    /* VJBENCH_TEST_FAIL_PUBLISH is for vjbench_test.sh only: it makes the
     * hot-spot install fail, or with "out" the last write of the JSON, so
     * the test can check what a failure leaves. */
    fault = getenv("VJBENCH_TEST_FAIL_PUBLISH");
    if (own_hs)
    {
        if ((fault && fault[0] && strcmp(fault, "out"))
            || !install_file(hs_path, hs_dest))
        {
            fprintf(stderr, "vjbench: cannot replace the hot-spot "
                            "report at '%s'\n", hs_dest);
            goto fail;
        }
        own_hs = 0;
    }
    /* The adviser's report too.  The JSON is not out yet, so a failure
     * here leaves no JSON and keeps an earlier --out file. */
    if (own_advisor && !replace_file(advisor_path, advisor_dest))
    {
        fprintf(stderr, "vjbench: cannot replace the adviser report "
                        "at '%s'\n", advisor_dest);
        goto fail;
    }
    own_advisor = 0;
    /* The output last: a failure here keeps the earlier --out file. */
    if (own_out)
    {
        if ((fault && !strcmp(fault, "out"))
            || !install_file(out_tmp, out_dest))
        {
            fprintf(stderr, "vjbench: cannot write '%s'\n", out_path);
            goto fail;
        }
        own_out = 0;
    }
    /* Every report is in place: only now does the staged JSON reach
     * stdout or the --out that is not a regular file. */
    if (!out_path || out_direct)
    {
        FILE *dst = out_path ? open_checked_out(out_path, out_dev, out_ino)
                             : stdout;

        if (!dst || !copy_stream(out, dst)
            || (fault && !strcmp(fault, "out")))
        {
            fprintf(stderr, "vjbench: error writing %s%s%s\n",
                    out_path ? "'" : "the output",
                    out_path ? out_path : "", out_path ? "'" : "");
            rc = 1;
        }
        fclose(out);
        out = NULL;
    }
    goto done;

fail:
    if (out_direct && out)
        fclose(out);
    if (own_profile)
        remove(profile_path);
    if (own_hs)
        remove(hs_path);
    if (own_out)
        remove(out_tmp);
    if (own_advisor)
        remove(advisor_path);
    rc = 1;
done:
    /* Every exit frees what main allocated, so a sanitizer build with
     * leak checking reports the exit code the caller expects.  A
     * timeline temp file still held here was never renamed into place. */
    tl_tmp_drop();
    free(ms);
    free(sorted);
    free(hargv);
    free(hotspots);
    free(advisor_line);
    return rc;
}
