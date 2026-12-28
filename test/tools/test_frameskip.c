/* Compare fresh core sessions at the same emulated frame. */
#include "../harness/harness.h"
#include <stdio.h>

static unsigned callbacks, skips;
static int last_skipped;

static void video(void *user, const void *data, unsigned w, unsigned h, size_t pitch)
{
    (void)user;
    (void)w;
    (void)h;
    (void)pitch;
    callbacks++;
    last_skipped = data == NULL;
    skips += last_skipped;
}

static int run(const char *core, const char *rom, int enabled, uint32_t *hash)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    unsigned frame;
    int ok = 0;

    cfg.core_path = core;
    cfg.rom_path = rom;
    cfg.accept_audio_buf_cb = 1;
    cfg.video_callback = video;
    cfg.want_fb_hash = 1;
    harness_set_option(&cfg, "virtualjaguar_frameskip", enabled ? "auto" : "disabled");
    callbacks = skips = 0;
    if (!harness_load_core(&cfg) || !harness_load_rom(&cfg))
        return 0;

    for (frame = 1; frame <= 600; frame++) {
        /* Drive isolated underruns, leaving every fourth frame rendered. */
        int low = frame % 4 == 2;
        if (cfg.audio_buf_cb)
            cfg.audio_buf_cb(true, low ? 5 : 90, low);
        else if (enabled) {
            fprintf(stderr, "No audio buffer callback registered\n");
            goto done;
        }
        harness_step(&cfg);
        if (callbacks != frame || last_skipped != (enabled && low)) {
            fprintf(stderr, "frameskip mode=%d frame=%u callbacks=%u skipped=%d\n",
                    enabled, frame, callbacks, last_skipped);
            goto done;
        }
    }
    *hash = cfg.last_fb_hash;
    printf("auto=%d skipped=%u frame=600 hash=%08x\n", enabled, skips, (unsigned)*hash);
    ok = 1;
done:
    harness_shutdown(&cfg);
    return ok;
}

int main(int argc, char **argv)
{
    uint32_t baseline, automatic;
    if (argc != 3 || !run(argv[1], argv[2], 0, &baseline) ||
        !run(argv[1], argv[2], 1, &automatic))
        return 1;
    return baseline != automatic;
}
