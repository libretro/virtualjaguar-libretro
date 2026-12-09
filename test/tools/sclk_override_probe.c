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
 * Reports, per window of frames: left and right RMS of the core's
 * output, I2S word strobes per frame (DACGetI2SWriteCount, which counts
 * one frame) and resample resyncs.  --raw FILE also writes the output as
 * raw 48 kHz stereo s16 (host order) for listening or for comparing two
 * arms.  Pair it with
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
#include <math.h>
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
    unsigned frame;          /* frame now being run */
    unsigned shot_at[16];
    const char *shot_path[16];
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
    if (g.raw)
        fwrite(data, sizeof(int16_t) * 2, frames, g.raw);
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
        if (g.shot_at[i] != g.frame || !(f = fopen(g.shot_path[i], "wb")))
            continue;
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (y = 0; y < h; y++)
        {
            const uint32_t *row = (const uint32_t *)((const uint8_t *)data + y * pitch);
            for (x = 0; x < w; x++)
            {
                uint8_t rgb[3] = { (uint8_t)(row[x] >> 16), (uint8_t)(row[x] >> 8), (uint8_t)row[x] };
                fwrite(rgb, 1, 3, f);
            }
        }
        fclose(f);
    }
}

static void report_window(unsigned end)
{
    uint32_t r = g.resyncs ? g.resyncs() : 0;
    double n = g.samples ? (double)g.samples : 1.0;
    printf("frames %4u-%4u  rmsL %8.1f  rmsR %8.1f  strobes/frame %8.1f  resyncs %u\n",
           g.win_start, end - 1, sqrt(g.sum_l / n), sqrt(g.sum_r / n),
           (double)g.win_strobes / (double)(end - g.win_start),
           (unsigned)(r - g.last_resyncs));
    g.win_strobes = 0;
    g.sum_l = g.sum_r = 0;
    g.samples = 0;
    g.last_resyncs = r;
    g.win_start = end;
}

static bool on_frame(void *ud, unsigned frame)
{
    (void)ud;
    if (g.strobes)
        g.win_strobes += g.strobes();
    if (g.sclk >= 0 && frame == g.sclk_at && g.dac_write_word)
    {
        g.dac_write_word(SCLK_WORD, (uint16_t)g.sclk, 0 /* UNKNOWN */);
        printf("frame %u: SCLK <- %d\n", frame, g.sclk);
    }
    if (g.window && frame + 1 >= g.win_start + g.window)
        report_window(frame + 1);
    g.frame = frame + 1;
    return true;
}

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    void (*set_batch)(audio_batch_fn);
    const char *raw_path = NULL;
    int a, n = 0;
    char **rest = calloc((size_t)argc + 1, sizeof *rest);

    g.sclk = -1;
    g.sclk_at = 2;
    g.window = 120;
    cfg.frames = 1200;
    cfg.quiet = 1;

    /* Strip this tool's flags, hand the rest to the harness. */
    rest[n++] = argv[0];
    for (a = 1; a < argc; a++)
    {
        if (!strcmp(argv[a], "--sclk") && a + 1 < argc)
            g.sclk = atoi(argv[++a]);
        else if (!strcmp(argv[a], "--sclk-at") && a + 1 < argc)
            g.sclk_at = (unsigned)atoi(argv[++a]);
        else if (!strcmp(argv[a], "--window") && a + 1 < argc)
            g.window = (unsigned)atoi(argv[++a]);
        else if (!strcmp(argv[a], "--raw") && a + 1 < argc)
            raw_path = argv[++a];
        else if (!strcmp(argv[a], "--shot") && a + 1 < argc && g.nshots < 16)
        {
            char *colon = strchr(argv[++a], ':');
            if (!colon)
            {
                fprintf(stderr, "--shot takes FRAME:FILE.ppm\n");
                return 1;
            }
            *colon = 0;
            g.shot_at[g.nshots] = (unsigned)atoi(argv[a]);
            g.shot_path[g.nshots++] = colon + 1;
        }
        else
            rest[n++] = argv[a];
    }
    if (g.sclk > 255)
    {
        fprintf(stderr, "--sclk takes 0..255 (or -1 to leave it alone)\n");
        return 1;
    }
    if (!harness_init_from_args(&cfg, n, rest)) return 1;
    if (!cfg.rom_path)
    {
        fprintf(stderr, "usage: sclk_override_probe [core] <rom> [--sclk N] "
                        "[--sclk-at FRAME] [--window W] [--raw FILE] [--shot FRAME:FILE.ppm] [harness flags]\n");
        return 1;
    }
    if (!harness_load_rom(&cfg))   return 1;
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
    if (raw_path && !(g.raw = fopen(raw_path, "wb")))
    {
        perror(raw_path);
        return 1;
    }
    /* The harness installed its own callback in harness_load_rom(); the
     * core keeps whichever was set last (as in audio_wav_dump.c). */
    set_batch(on_audio);
    cfg.frame_callback = on_frame;
    cfg.frame_callback_data = NULL;
    if (g.nshots)
        cfg.video_callback = on_video;

    harness_run(&cfg);
    trace_probe_finish(&cfg);
    harness_shutdown(&cfg);
    if (g.raw)
        fclose(g.raw);
    free(rest);
    return 0;
}
