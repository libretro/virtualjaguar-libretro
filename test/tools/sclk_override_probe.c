/* test/tools/sclk_override_probe.c -- force JERRY's I2S serial clock
 * divider (SCLK, $F1A150) to a fixed value after boot and report what
 * reaches each output channel.
 *
 * Some titles (Super Burnout) never write SCLK: they set SMODE, pace
 * their mixer from the JPIT timers, and run with whatever divider the
 * chip powers up with.  A community fix sets SCLK once (0 for the
 * fastest word clock, or a large value for a very slow one).  This
 * probe applies that fix at register level, so it needs no ROM bytes:
 * the game never writes SCLK again, so one write after the game has set
 * SMODE stays in force.
 *
 * Reports, per window of frames (numbered from 1, as the harness runs
 * them): left and right RMS of the core's output, I2S word strobes per
 * frame (DACGetI2SWriteCount, which counts one frame) and resample
 * resyncs.  A run that ends mid-window reports the rest as a short
 * window.  --raw FILE also writes the output as raw stereo s16 (host
 * order) at the core's own output rate, which it prints (about 48044 Hz
 * NTSC, not exactly 48 kHz), for listening or for comparing two arms.
 * Pair it with
 *   --watch 0xF1A148:8:w --trace-out F
 * (handled by the harness) to count the DSP's LTXD/RTXD writes per frame
 * with test/tools/trace_dump.
 *
 * Build:
 *   cc -O2 -Wall -std=c99 -I. -I./libretro-common/include -o test/tools/sclk_override_probe \
 *      test/tools/sclk_override_probe.c test/harness/harness.c test/harness/trace_probe.c -ldl -lm
 * Run:
 *   ./test/tools/sclk_override_probe ./virtualjaguar_libretro.dylib rom.jag \
 *      --sclk 0 --sclk-at 2 --frames 1200 --window 120 [--raw out.s16] \
 *      [--shot 900:race.ppm]
 *   (--sclk -1, the default, leaves SCLK alone: the control arm.)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include "libretro.h"
#include "../harness/harness.h"
#include "../harness/trace_probe.h"

#define SCLK_WORD 0xF1A152u   /* low word of SCLK; DACWriteWord's key */

typedef size_t (*audio_batch_fn)(const int16_t *, size_t);

typedef struct {
    int      sclk;           /* -1 = leave alone */
    unsigned sclk_at;
    unsigned window;
    FILE    *raw;
    void     (*dac_write_word)(uint32_t, uint16_t, uint32_t);
    uint32_t (*strobes)(void);
    uint32_t (*resyncs)(void);
    uint64_t win_strobes;    /* DACGetI2SWriteCount resets every frame */
    uint32_t last_resyncs;
    unsigned win_start;
    double   sum_l, sum_r;   /* this window's output, sum of squares */
    uint64_t samples;
    const harness_config *cfg;  /* current_frame = the frame being run */
    int      applied;        /* SCLK write happened */
    int      failed;         /* a capture could not be written */
    unsigned shot_at[16];
    const char *shot_path[16];
    int      shot_done[16];
    unsigned nshots;
} probe;

static probe g;               /* the audio callback has no userdata */

static size_t on_audio(const int16_t *data, size_t frames)
{
    size_t i;
    for (i = 0; i < frames; i++)
    {
        g.sum_l += (double)data[2 * i] * data[2 * i];
        g.sum_r += (double)data[2 * i + 1] * data[2 * i + 1];
    }
    g.samples += frames;
    if (g.raw && !g.failed && fwrite(data, sizeof(int16_t) * 2, frames, g.raw) != frames)
    {
        perror("--raw write");
        g.failed = 1;
    }
    return frames;
}

/* --shot FRAME:FILE.ppm writes that frame's picture, to check where a
 * scripted run actually got to. */
static void on_video(void *ud, const void *data, unsigned w, unsigned h, size_t pitch)
{
    unsigned i, x, y;
    (void)ud;
    if (!data)
        return;
    for (i = 0; i < g.nshots; i++)
    {
        FILE *f;
        if (g.shot_at[i] != g.cfg->current_frame)
            continue;
        if (!(f = fopen(g.shot_path[i], "wb")))
        {
            perror(g.shot_path[i]);
            g.failed = 1;
            continue;
        }
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (y = 0; y < h; y++)
        {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)data + y * pitch);
            for (x = 0; x < w; x++)
            {
                uint8_t rgb[3];
                rgb[0] = (uint8_t)(row[x] >> 16);
                rgb[1] = (uint8_t)(row[x] >> 8);
                rgb[2] = (uint8_t)row[x];
                fwrite(rgb, 1, 3, f);
            }
        }
        if (ferror(f) | fclose(f))
        {
            perror(g.shot_path[i]);
            g.failed = 1;
        }
        else
            g.shot_done[i] = 1;
    }
}

/* Frames win_start..last, inclusive.  A counter the core does not
 * export prints as n/a, never as a measured zero. */
static void report_window(unsigned last)
{
    uint32_t r = g.resyncs ? g.resyncs() : 0;
    double n = g.samples ? (double)g.samples : 1.0;
    char strobes[32], resyncs[32];
    if (g.strobes)
        snprintf(strobes, sizeof strobes, "%8.1f",
                 (double)g.win_strobes / (double)(last - g.win_start + 1));
    else
        snprintf(strobes, sizeof strobes, "%8s", "n/a");
    if (g.resyncs)
        snprintf(resyncs, sizeof resyncs, "%u", (unsigned)(r - g.last_resyncs));
    else
        snprintf(resyncs, sizeof resyncs, "n/a");
    printf("frames %4u-%4u  rmsL %8.1f  rmsR %8.1f  strobes/frame %s  resyncs %s\n",
           g.win_start, last, sqrt(g.sum_l / n), sqrt(g.sum_r / n), strobes, resyncs);
    g.win_strobes = 0;
    g.sum_l = g.sum_r = 0;
    g.samples = 0;
    g.last_resyncs = r;
    g.win_start = last + 1;
}

/* frame is the harness's 1-based number of the frame that just ran. */
static bool on_frame(void *ud, unsigned frame)
{
    (void)ud;
    if (g.strobes)
        g.win_strobes += g.strobes();
    if (g.sclk >= 0 && frame == g.sclk_at)
    {
        g.dac_write_word(SCLK_WORD, (uint16_t)g.sclk, 0 /* UNKNOWN */);
        g.applied = 1;
        printf("frame %u: SCLK <- %d\n", frame, g.sclk);
    }
    if (frame - g.win_start + 1 >= g.window)
        report_window(frame);
    return true;
}

/* Whole string, in [lo, hi]. */
static int parse_long(const char *flag, const char *s, long lo, long hi, long *out)
{
    char *end;
    long v;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < lo || v > hi)
    {
        fprintf(stderr, "%s: '%s' is not a number in %ld..%ld\n", flag, s, lo, hi);
        return 0;
    }
    *out = v;
    return 1;
}

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    void (*set_batch)(audio_batch_fn);
    const char *raw_path = NULL;
    int a, n = 0;
    long v;
    char **rest = calloc((size_t)argc + 1, sizeof *rest);

    if (!rest)
    {
        perror("calloc");
        return 1;
    }

    g.sclk = -1;
    g.sclk_at = 2;
    g.window = 120;
    g.win_start = 1;
    g.cfg = &cfg;
    cfg.frames = 1200;

    /* Strip this tool's flags, hand the rest to the harness. */
    rest[n++] = argv[0];
    for (a = 1; a < argc; a++)
    {
        if (!strcmp(argv[a], "--sclk") && a + 1 < argc)
        {
            if (!parse_long("--sclk", argv[++a], -1, 255, &v)) return 1;
            g.sclk = (int)v;
        }
        else if (!strcmp(argv[a], "--sclk-at") && a + 1 < argc)
        {
            if (!parse_long("--sclk-at", argv[++a], 1, INT_MAX, &v)) return 1;
            g.sclk_at = (unsigned)v;
        }
        else if (!strcmp(argv[a], "--window") && a + 1 < argc)
        {
            if (!parse_long("--window", argv[++a], 1, INT_MAX, &v)) return 1;
            g.window = (unsigned)v;
        }
        else if (!strcmp(argv[a], "--raw") && a + 1 < argc)
            raw_path = argv[++a];
        else if (!strcmp(argv[a], "--shot"))
        {
            char *colon;
            if (a + 1 >= argc || g.nshots >= 16)
            {
                fprintf(stderr, "--shot takes FRAME:FILE.ppm, at most 16 times\n");
                return 1;
            }
            colon = strchr(argv[++a], ':');
            if (!colon)
            {
                fprintf(stderr, "--shot takes FRAME:FILE.ppm\n");
                return 1;
            }
            *colon = 0;
            if (!parse_long("--shot", argv[a], 1, INT_MAX, &v)) return 1;
            g.shot_at[g.nshots] = (unsigned)v;
            g.shot_path[g.nshots++] = colon + 1;
        }
        else
            rest[n++] = argv[a];
    }
    if (!harness_init_from_args(&cfg, n, rest)) return 1;
    if (g.sclk >= 0 && g.sclk_at > (unsigned)cfg.frames)
    {
        fprintf(stderr, "--sclk-at %u is past the last frame (%u)\n", g.sclk_at, cfg.frames);
        return 1;
    }
    if (!cfg.rom_path)
    {
        fprintf(stderr, "usage: sclk_override_probe [core] <rom> [--sclk N] "
                        "[--sclk-at FRAME] [--window W] [--raw FILE] [--shot FRAME:FILE.ppm] [harness flags]\n");
        return 1;
    }
    if (!harness_load_rom(&cfg))   return 1;
    /* Before trace_probe_attach(): it chains whatever frame callback is
     * set, so --field-csv / --snap / --mark keep working. */
    cfg.frame_callback = on_frame;
    cfg.frame_callback_data = NULL;
    if (g.nshots)
        cfg.video_callback = on_video;
    if (!trace_probe_attach(&cfg)) return 1;

    *(void **)&g.dac_write_word = harness_dlsym(&cfg, "DACWriteWord");
    *(void **)&g.strobes        = harness_dlsym(&cfg, "DACGetI2SWriteCount");
    *(void **)&g.resyncs        = harness_dlsym(&cfg, "DACGetI2SResyncCount");
    *(void **)&set_batch        = harness_dlsym(&cfg, "retro_set_audio_sample_batch");
    if (g.sclk >= 0 && !g.dac_write_word)
    {
        fprintf(stderr, "DACWriteWord not exported: build with make TEST_EXPORTS=1\n");
        return 1;
    }
    if (!set_batch)
    {
        fprintf(stderr, "retro_set_audio_sample_batch not found\n");
        return 1;
    }
    if (!g.strobes || !g.resyncs)
        fprintf(stderr, "DAC counters not exported (TEST_EXPORTS=1 build?): "
                        "their columns print n/a\n");
    {
        void (*av)(struct retro_system_av_info *);
        struct retro_system_av_info info;
        *(void **)&av = harness_dlsym(&cfg, "retro_get_system_av_info");
        if (av)
        {
            memset(&info, 0, sizeof info);
            av(&info);
            fprintf(stderr, "core audio rate %.1f Hz\n", info.timing.sample_rate);
        }
    }
    if (raw_path && !(g.raw = fopen(raw_path, "wb")))
    {
        perror(raw_path);
        return 1;
    }
    /* The harness installed its own callback in harness_load_rom(); the
     * core keeps whichever was set last (as in audio_wav_dump.c). */
    set_batch(on_audio);

    harness_run(&cfg);
    if (g.win_start <= (unsigned)cfg.current_frame)
        report_window((unsigned)cfg.current_frame);   /* short last window */
    trace_probe_finish(&cfg);
    harness_shutdown(&cfg);
    if (g.raw && fclose(g.raw))
    {
        perror(raw_path);
        g.failed = 1;
    }
    free(rest);
    if (g.sclk >= 0 && !g.applied)
    {
        fprintf(stderr, "SCLK was never written (run stopped before frame %u)\n", g.sclk_at);
        return 1;
    }
    for (a = 0; a < (int)g.nshots; a++)
        if (!g.shot_done[a])
        {
            fprintf(stderr, "--shot %u: %s not written\n", g.shot_at[a], g.shot_path[a]);
            g.failed = 1;
        }
    return g.failed ? 1 : 0;
}
