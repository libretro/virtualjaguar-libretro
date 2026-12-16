/*
 * test_open_boot_rom.c -- 'Cart BIOS Type' = Open (budboot).
 *
 * budboot is a free boot ROM by Budfolk (src/bios/budboot/).  It is a
 * different image from the Atari boot ROMs, so the staging code and the
 * reset code each have one thing to get right for it, and a cartridge has
 * to come up behind it.  Four arms, none of which needs a private ROM:
 *
 *   1. open_boot_rom_staged.  test/roms/yarc.j64 + 'BIOS (Cartridges)' =
 *      Real + type 'open'.  The 128 KB window at $E00000 holds the budboot
 *      code followed by $FF padding, the reset vectors in RAM are
 *      budboot's own, and vectors 2-255 are parked on budboot's BRA.S *
 *      (not $E005DC, which is $FF padding in this image).
 *   2. open_boot_rom_starts_cart.  Same load, run on: the 68K leaves the
 *      boot ROM window, reaches cartridge space, and is not sitting in the
 *      halt loop at the end.
 *   3. open_gpu_only_falls_back.  A cart too small to hold a 68K program
 *      (the GPU-only/jagcrypt shape) with type 'open' gets Series K
 *      instead: budboot never runs a boot block's GPU program.
 *   4. open_no_entry_vector_uses_hle.  A raw-layout cart: code at $800000
 *      and, where the header's start address would be, the long $3BE800F0
 *      (the Rayman Demo value src/core/file.c documents).  budboot jumps
 *      through that long unchecked and would park at $E002C8, so the core
 *      boots this cart through HLE, which enters it at $800000.
 *
 * The budboot image is linked into THIS binary (src/bios/budboot/budboot.c)
 * purely as independent comparison data, the way test_cart_bios_loader.c
 * links the Atari images; the core under test is only ever the dlopen'd
 * library.
 *
 * Build:  make TEST_EXPORTS=1 test/test_open_boot_rom
 * Run:    ./test/test_open_boot_rom ./virtualjaguar_libretro.so --quiet
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "harness/harness.h"
#include "../src/bios/budboot/budboot.h"

#define PUBLIC_CART          "test/roms/yarc.j64"
#define ATARI_ROM_PARK_PC    0x00E005DCu
#define BUDBOOT_RESET_SSP    0x001FFFF0u
#define GPU_ONLY_CART_SIZE   0x2000u
#define RUN_FRAMES           300u
#define RAW_CART_SIZE        0x100000u
#define RAW_CART_FRAMES      30u
#define M68K_REG_PC          16      /* UAE core register index, as in
                                      * test/tools/cart_boot_probe.c */

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint8_t *core_ram(harness_config *cfg)
{
    uint8_t *(*get_ram)(void);

    get_ram = (uint8_t *(*)(void))harness_dlsym(cfg, "GetRamPtr");
    return get_ram ? get_ram() : NULL;
}

static unsigned count_unparked(const uint8_t *ram, uint32_t want)
{
    unsigned v;
    unsigned bad = 0;

    for (v = 2; v <= 255; v++)
        if (be32(ram + v * 4) != want)
            bad++;
    return bad;
}

static int check_staged(harness_config *cfg, char *detail, size_t n)
{
    uint8_t *space = (uint8_t *)harness_dlsym(cfg, "jagMemSpace");
    const uint8_t *code = budbootCode;
    uint8_t *ram   = core_ram(cfg);
    const uint8_t *rom;
    unsigned i;
    unsigned bad;

    if (!space || !ram) {
        snprintf(detail, n, "jagMemSpace/GetRamPtr not exported");
        return 0;
    }
    rom = space + 0xE00000u;
    if (memcmp(rom, code, BUDBOOT_CODE_SIZE) != 0) {
        snprintf(detail, n, "boot ROM window does not hold the budboot code");
        return 0;
    }
    for (i = BUDBOOT_CODE_SIZE; i < BUDBOOT_ROM_SIZE; i++) {
        if (rom[i] != 0xFFu) {
            snprintf(detail, n, "boot ROM[$%05X] = $%02X, want $FF padding",
                     i, rom[i]);
            return 0;
        }
    }
    /* The park address must be a real BRA.S * inside the staged code. */
    i = (unsigned)(BUDBOOT_PARK_PC - 0xE00000u);
    if (i + 1 >= BUDBOOT_CODE_SIZE || rom[i] != 0x60u || rom[i + 1] != 0xFEu) {
        snprintf(detail, n, "BUDBOOT_PARK_PC $%08lX is not a BRA.S *",
                 (unsigned long)BUDBOOT_PARK_PC);
        return 0;
    }
    if (be32(ram) != BUDBOOT_RESET_SSP || be32(ram + 4) != be32(rom + 4)
        || be32(ram + 4) < 0xE00000u
        || be32(ram + 4) >= 0xE00000u + BUDBOOT_CODE_SIZE) {
        snprintf(detail, n, "reset vectors SSP=$%08X PC=$%08X are not budboot's",
                 be32(ram), be32(ram + 4));
        return 0;
    }
    bad = count_unparked(ram, (uint32_t)BUDBOOT_PARK_PC);
    if (bad) {
        snprintf(detail, n, "%u of vectors 2-255 not parked at $%08lX",
                 bad, (unsigned long)BUDBOOT_PARK_PC);
        return 0;
    }
    snprintf(detail, n, "budboot at $E00000, vectors 2-255 parked at $%08lX",
             (unsigned long)BUDBOOT_PARK_PC);
    return 1;
}

static int check_starts_cart(harness_config *cfg, char *detail, size_t n)
{
    unsigned int (*get_reg)(void *, int);
    unsigned long pc = 0;
    unsigned f;
    int left_rom = -1;
    int in_cart = -1;

    get_reg = (unsigned int (*)(void *, int))harness_dlsym(cfg, "m68k_get_reg");
    if (!get_reg) {
        snprintf(detail, n, "m68k_get_reg not exported");
        return 0;
    }
    for (f = 0; f < RUN_FRAMES; f++) {
        harness_step(cfg);
        pc = get_reg(NULL, M68K_REG_PC) & 0xFFFFFFul;
        if (left_rom < 0 && (pc < 0xE00000ul || pc > 0xE3FFFFul))
            left_rom = (int)f;
        if (in_cart < 0 && pc >= 0x800000ul && pc < 0xE00000ul)
            in_cart = (int)f;
    }
    if (left_rom < 0 || in_cart < 0 || pc == BUDBOOT_PARK_PC) {
        snprintf(detail, n, "left_rom=%d in_cart=%d final_pc=$%06lX",
                 left_rom, in_cart, pc);
        return 0;
    }
    snprintf(detail, n, "68K in cartridge space from frame %d, final pc=$%06lX",
             in_cart, pc);
    return 1;
}

static int write_gpu_only_cart(const char *path)
{
    uint8_t *buf = (uint8_t *)calloc(1, GPU_ONLY_CART_SIZE);
    FILE *f;
    size_t nw;

    if (!buf)
        return 0;
    buf[0x400] = 0x04;
    buf[0x401] = 0x04;
    buf[0x402] = 0x04;
    buf[0x403] = 0x04;
    f = fopen(path, "wb");
    if (!f) {
        free(buf);
        return 0;
    }
    nw = fwrite(buf, 1, GPU_ONLY_CART_SIZE, f);
    fclose(f);
    free(buf);
    return nw == GPU_ONLY_CART_SIZE;
}

static int check_fallback(harness_config *cfg, char *detail, size_t n)
{
    uint8_t *space = (uint8_t *)harness_dlsym(cfg, "jagMemSpace");
    uint8_t *k     = (uint8_t *)harness_dlsym(cfg, "jaguarBootROM");
    uint8_t *ram   = core_ram(cfg);
    unsigned bad;

    if (!space || !k || !ram) {
        snprintf(detail, n, "jagMemSpace/jaguarBootROM/GetRamPtr not exported");
        return 0;
    }
    if (memcmp(space + 0xE00000u, k, BUDBOOT_ROM_SIZE) != 0) {
        snprintf(detail, n, "GPU-only cart did not get the Series K boot ROM");
        return 0;
    }
    bad = count_unparked(ram, ATARI_ROM_PARK_PC);
    if (bad) {
        snprintf(detail, n, "%u of vectors 2-255 not parked at $%08X",
                 bad, ATARI_ROM_PARK_PC);
        return 0;
    }
    snprintf(detail, n, "GPU-only cart booted Series K, vectors at $%08X",
             ATARI_ROM_PARK_PC);
    return 1;
}

/* 1 MiB, no header: NOP / NOP / BRA.S back to $800000 at offset 0, and
 * instruction bytes at $400-$407 whose second long is not an address. */
static int write_raw_layout_cart(const char *path)
{
    static const uint8_t loop[6]   = { 0x4E, 0x71, 0x4E, 0x71, 0x60, 0xFA };
    static const uint8_t at400[8]  = { 0x23, 0xFC, 0x00, 0x00,
                                       0x3B, 0xE8, 0x00, 0xF0 };
    uint8_t *buf = (uint8_t *)calloc(1, RAW_CART_SIZE);
    FILE *f;
    size_t nw;

    if (!buf)
        return 0;
    memcpy(buf, loop, sizeof(loop));
    memcpy(buf + 0x400, at400, sizeof(at400));
    f = fopen(path, "wb");
    if (!f) {
        free(buf);
        return 0;
    }
    nw = fwrite(buf, 1, RAW_CART_SIZE, f);
    fclose(f);
    free(buf);
    return nw == RAW_CART_SIZE;
}

static int check_raw_layout_uses_hle(harness_config *cfg, char *detail,
                                     size_t n)
{
    unsigned int (*get_reg)(void *, int);
    unsigned long pc = 0;
    unsigned f;
    int in_rom = 0;

    get_reg = (unsigned int (*)(void *, int))harness_dlsym(cfg, "m68k_get_reg");
    if (!get_reg) {
        snprintf(detail, n, "m68k_get_reg not exported");
        return 0;
    }
    for (f = 0; f < RAW_CART_FRAMES; f++) {
        harness_step(cfg);
        pc = get_reg(NULL, M68K_REG_PC) & 0xFFFFFFul;
        if (pc >= 0xE00000ul && pc <= 0xE3FFFFul)
            in_rom++;
    }
    if (in_rom || pc < 0x800000ul || pc > 0x800004ul) {
        snprintf(detail, n, "final_pc=$%06lX, %d frames ended in the boot ROM",
                 pc, in_rom);
        return 0;
    }
    snprintf(detail, n, "HLE entered the cart at $800000, final pc=$%06lX", pc);
    return 1;
}

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    harness_result results[4];
    char detail[4][160];
    char gpu_cart_path[64];
    char raw_cart_path[64];
    unsigned nres = 0;
    int ok = 1;
    int staged;

    snprintf(gpu_cart_path, sizeof(gpu_cart_path),
             "/tmp/vj_open_gpu_only_%ld.j64", (long)getpid());
    snprintf(raw_cart_path, sizeof(raw_cart_path),
             "/tmp/vj_open_raw_layout_%ld.j64", (long)getpid());

    /* Arms 1 and 2: a real public cartridge behind budboot. */
    if (!harness_init_from_args(&cfg, argc, argv))
        return 1;
    cfg.use_bios = 1;
    cfg.rom_path = PUBLIC_CART;
    harness_set_option(&cfg, "virtualjaguar_bios_type", "open");
    if (!harness_load_rom(&cfg)) {
        fprintf(stderr, "FAIL: cannot load %s\n", PUBLIC_CART);
        harness_shutdown(&cfg);
        return 1;
    }
    staged = check_staged(&cfg, detail[nres], sizeof(detail[nres]));
    results[nres].status = staged ? "PASS" : "FAIL";
    results[nres].name   = "open_boot_rom_staged";
    results[nres].detail = detail[nres];
    ok &= staged;
    nres++;

    if (staged) {
        int started = check_starts_cart(&cfg, detail[nres],
                                        sizeof(detail[nres]));
        results[nres].status = started ? "PASS" : "FAIL";
        results[nres].name   = "open_boot_rom_starts_cart";
        results[nres].detail = detail[nres];
        ok &= started;
        nres++;
    }
    harness_shutdown(&cfg);

    /* Arm 3: budboot cannot start a GPU-only cart; Series K takes over. */
    if (!harness_init_from_args(&cfg, argc, argv))
        return 1;
    cfg.use_bios = 1;
    cfg.rom_path = gpu_cart_path;
    harness_set_option(&cfg, "virtualjaguar_bios_type", "open");
    if (!write_gpu_only_cart(gpu_cart_path) || !harness_load_rom(&cfg)) {
        fprintf(stderr, "FAIL: cannot write or load %s\n", gpu_cart_path);
        harness_shutdown(&cfg);
        remove(gpu_cart_path);
        return 1;
    }
    {
        int fell_back = check_fallback(&cfg, detail[nres],
                                       sizeof(detail[nres]));
        results[nres].status = fell_back ? "PASS" : "FAIL";
        results[nres].name   = "open_gpu_only_falls_back";
        results[nres].detail = detail[nres];
        ok &= fell_back;
        nres++;
    }
    harness_shutdown(&cfg);
    remove(gpu_cart_path);

    /* Arm 4: no start address at $800404; HLE starts this cart. */
    if (!harness_init_from_args(&cfg, argc, argv))
        return 1;
    cfg.use_bios = 1;
    cfg.rom_path = raw_cart_path;
    harness_set_option(&cfg, "virtualjaguar_bios_type", "open");
    if (!write_raw_layout_cart(raw_cart_path) || !harness_load_rom(&cfg)) {
        fprintf(stderr, "FAIL: cannot write or load %s\n", raw_cart_path);
        harness_shutdown(&cfg);
        remove(raw_cart_path);
        return 1;
    }
    {
        int used_hle = check_raw_layout_uses_hle(&cfg, detail[nres],
                                                 sizeof(detail[nres]));
        results[nres].status = used_hle ? "PASS" : "FAIL";
        results[nres].name   = "open_no_entry_vector_uses_hle";
        results[nres].detail = detail[nres];
        ok &= used_hle;
        nres++;
    }
    harness_report(&cfg, results, nres);
    harness_shutdown(&cfg);
    remove(raw_cart_path);

    return ok ? 0 : 1;
}
