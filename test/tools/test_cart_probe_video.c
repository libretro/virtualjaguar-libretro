/* Synthetic pictures must not disappear when shifted off a sampling grid. */
#define main cart_probe_main
#include "cart_boot_probe.c"
#undef main
#include <assert.h>

/* Inspect host masking and verify the guest word survives conversion. */
static void expect_pixel(void (*scan)(uint8_t *, bool), uint8_t *line, bool visible)
{
    uint8_t *pixel = line + 64 * 2;
    uint8_t hi = pixel[0], lo = pixel[1];
    assert(hi || lo);
    scan(line, false);
    assert(pixel[0] == (visible ? hi : 0) && pixel[1] == (visible ? lo : 0));
    scan(line, true);
    assert(pixel[0] == hi && pixel[1] == lo);
}

static void test_blends_and_guest_writes(harness_config *cfg, uint8_t *ram,
        uint8_t *tom, void (*capture)(const uint8_t *, uint32_t, uint32_t,
                                      uint32_t, uint32_t))
{
    const unsigned data = 0x60000, offset = 0x1800 + 64 * 2;
    const uint64_t stale = (uint64_t)data << 40;
    const uint64_t fresh = (uint64_t)(data + 8) << 40;
    const uint64_t bitmap = 0x1000c040, blend = bitmap | ((uint64_t)1 << 46);
    uint8_t *line = tom + 0x1800;
    void (*draw)(uint64_t, uint64_t, bool) = harness_dlsym(cfg, "OPProcessFixedBitmap");
    void (*scan)(uint8_t *, bool) = harness_dlsym(cfg, "OPBootVideoScanout");
    void (*byte)(uint32_t, uint8_t, uint32_t) = harness_dlsym(cfg, "TOMWriteByte");
    void (*word)(uint32_t, uint16_t, uint32_t) = harness_dlsym(cfg, "TOMWriteWord");
    assert(draw && scan && byte && word);
    memset(ram + data, 0x11, 8);
    memset(ram + data + 8, 0, 8);
    capture(ram, 8, 2 * 1024 * 1024, 0, 0);

    draw(stale, bitmap, true);
    draw(fresh, blend, true); /* zero contributes nothing */
    expect_pixel(scan, line, false);
    draw(stale, blend, true);
    expect_pixel(scan, line, false);
    memset(ram + data + 8, 1, 8);
    draw(fresh, blend, true);
    expect_pixel(scan, line, true);
    draw(fresh, bitmap, true);
    draw(stale, blend, true);
    expect_pixel(scan, line, true);

    draw(stale, bitmap, true);
    byte(0xf00000 + offset + 1, tom[offset + 1], 0);
    expect_pixel(scan, line, true);
    draw(stale, bitmap, true);
    word(0xf00000 + offset, (tom[offset] << 8) | tom[offset + 1], 0);
    expect_pixel(scan, line, true);
    scan(line, false);
    assert(!tom[offset + 2] && !tom[offset + 3]); /* untouched neighbour */
    scan(line, true);

    /* A single 24-bpp phrase at X=719 straddles the 720-word BG fill.
     * Background generation clears tags only where it overwrites TOM RAM. */
    {
        void (*clear_background)(void) = harness_dlsym(cfg, "OPBootVideoClear");
        const unsigned edge = 719 * 2;
        const uint8_t black[8] = {0};
        assert(clear_background);
        draw(stale, 0x1000d000u | 719u, true);
        assert(!memcmp(line + edge, ram + data, 8));
        scan(line, false);
        assert(!memcmp(line + edge, black, 8));
        scan(line, true);
        assert(!memcmp(line + edge, ram + data, 8));
        clear_background();
        scan(line, false);
        assert(!memcmp(line + edge, ram + data, 2));
        assert(!memcmp(line + edge + 2, black, 6));
        scan(line, true);
        word(0xf01800 + edge + 4, 0x1111, 0);
        scan(line, false);
        assert(line[edge + 4] == 0x11 && line[edge + 5] == 0x11);
        assert(!line[edge + 6] && !line[edge + 7]);
        scan(line, true);
    }
}

/* Drive an actual bitmap through TOM twice with identical CPU-visible
 * pixels: once as startup RAM, once as a RAM-loaded asset. A guest write
 * after the capture must also become visible. */
static void test_reset_picture(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    static uint8_t reference[2 * 1024 * 1024];
    static uint32_t row[2048];
    const unsigned data = 0x60000, list = 0x50000;
    /* Fixed 16-bpp bitmap at $50000, source $60000, X=64, two consecutive phrases.
     * Its link points to the STOP immediately after the two phrases. */
    const uint8_t bitmap[] = {
        0x06, 0x00, 0x00, 0xa0, 0x02, 0xff, 0xc0, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0xc0, 0x40,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04
    };
    uint8_t *tom, *ram, **ram_symbol, **ref;
    void (*capture)(const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);
    void (*halfline)(uint16_t, bool);
    void (*set_buffer)(uint32_t *);
    void (*set_pitch)(uint32_t);
    unsigned i, pass, lit, one_phrase_lit = 0;

    cfg.frames = 2;
    assert(harness_init_from_args(&cfg, argc, argv));
    cfg.rom_path = "test/roms/yarc.j64";
    assert(harness_load_rom(&cfg));
    harness_run(&cfg);
    tom = harness_dlsym(&cfg, "tomRam8");
    ram_symbol = harness_dlsym(&cfg, "jaguarMainRAM");
    ref = harness_dlsym(&cfg, "vjtrace_boot_video_reference");
    capture = harness_dlsym(&cfg, "OPBootVideoCapture");
    halfline = harness_dlsym(&cfg, "TOMExecHalfline");
    set_buffer = harness_dlsym(&cfg, "JaguarSetScreenBuffer");
    set_pitch = harness_dlsym(&cfg, "JaguarSetScreenPitch");
    assert(tom && ram_symbol && *ram_symbol && ref && capture && halfline && set_buffer && set_pitch);
    ram = *ram_symbol;
    *ref = reference;
    set_buffer(row);
    set_pitch(sizeof(row) / sizeof(row[0]));
    /* An active, non-interlaced scanline at output row zero. */
    tom[0x46] = 0; tom[0x47] = 100;
    tom[0x48] = 1; tom[0x49] = 200;
    tom[0x3f] |= 1;
    memset(tom + 0x2a, 0, 4);
    memset(tom + 0x58, 0, 2);
    memset(ram + data, 0xff, 8);
    memset(ram + data + 8, 0, 8);
    capture(ram, 8, sizeof(reference), 0, 0);
    for (pass = 0; pass < 4; pass++) {
        if (pass == 1)
            memset(ram + data + 8, 0xdd, 8);
        if (pass == 2)
            memset(ram + data, 0xee, 8);
        if (pass == 3)
            capture(ram, 8, sizeof(reference), data, data + 16);
        memcpy(ram + list, bitmap, sizeof(bitmap));
        tom[0x20] = 0; tom[0x21] = 0;
        tom[0x22] = 0; tom[0x23] = 5;
        memset(tom + 0x1800, 0, 1440);
        memset(row, 0, sizeof(row));
        halfline(100, true);
        assert(!memcmp(tom + 0x1800 + 64 * 2, ram + data, 8));
        lit = 0;
        for (i = 0; i < sizeof(row) / sizeof(row[0]); i++)
            if (row[i] & 0xffffffu)
                lit++;
        if (pass == 0)
            assert(lit == 0);
        else if (pass == 1) {
            assert(lit > 0);
            one_phrase_lit = lit;
        } else
            assert(lit == 2 * one_phrase_lit);
    }
    test_blends_and_guest_writes(&cfg, ram, tom, capture);
    *ref = NULL;
    harness_shutdown(&cfg);
}

int main(int argc, char **argv)
{
    uint32_t pixels[8][12];
    probe_video_pair pair;
    unsigned axis, phase, x, y;

    for (axis = 0; axis < 2; axis++)
    {
        for (phase = 0; phase < 4; phase++)
        {
            memset(&pair, 0, sizeof(pair));
            /* Bright row padding must not count as part of the picture. */
            memset(pixels, 0xFF, sizeof(pixels));
            for (y = 0; y < 8; y++)
                for (x = 0; x < 8; x++)
                    pixels[y][x] = ((axis ? y : x) % 4 == phase)
                        ? 0xFF123456u : 0xFF000000u;
            probe_video_cb(&pair, pixels, 8, 8, sizeof(pixels[0]));
            assert(pair.whole.max_nonblack_pct == 25.0);
            assert(pair.whole.lit_frames == 1);
            assert(pair.scored.max_nonblack_pct == 25.0);
            /* A colour change at an otherwise unsampled pixel is motion. */
            pixels[1][1] = 0xFFABCDEFu;
            probe_video_cb(&pair, pixels, 8, 8, sizeof(pixels[0]));
            assert(pair.whole.distinct_hashes == 1);
        }
    }
    memset(&pair, 0, sizeof(pair));
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++)
            pixels[y][x] = 0xFF000000u;
    probe_video_cb(&pair, pixels, 8, 8, sizeof(pixels[0]));
    assert(pair.whole.max_nonblack_pct == 0);
    assert(pair.whole.lit_frames == 0);
    /* A demo's configured 0.5% must not secretly require 1% in this probe. */
    memset(&pair, 0, sizeof(pair));
    probe_video_track(&pair.whole, 100, 100, 75, 1);
    assert(pair.whole.lit_frames == 0);
    probe_lit_percent = 0.5;
    probe_video_track(&pair.whole, 100, 100, 75, 2);
    assert(pair.whole.lit_frames == 1);
    probe_video_track(&pair.whole, 100, 100, 0, 3);
    assert(pair.whole.lit_frames == 1);
    /* Peak fractions retain their own frame dimensions. */
    probe_video_track(&pair.whole, 10, 10, 50, 4);
    probe_video_track(&pair.whole, 100, 100, 100, 5);
    assert(pair.whole.max_nonblack_pct == 50.0);
    test_reset_picture(argc, argv);
    puts("cart probe video: stripe phases, pitch, motion, peak and power-on RAM passed");
    return 0;
}
