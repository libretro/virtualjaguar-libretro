/*
 * almanac_timing.h -- published Atari Jaguar bus timing figures, used by
 * test_almanac_timing.c to pin the bus timing model (src/core/bus_arbiter.c).
 *
 * Source:    Budfolk's Atari Jaguar Almanac, https://atari-jaguar.com/
 * Licence:   CC BY 4.0 (https://creativecommons.org/licenses/by/4.0/).  The
 *            site's footer reads "Texts and measurements: CC BY 4.0, please
 *            credit Budfolk's Atari Jaguar Almanac."; its "Use and credit"
 *            section (/sources/index.html) says the same of "Texts,
 *            measurements and own diagrams of this site".
 * Retrieved: 2026-12-16
 * Content:   measurements only, no code.  The numbers are transcribed from
 *            the pages named per entry (the tables of
 *            /hardware/measurements.html are also served as
 *            /ai/measurements.json); the conditions are shortened from the
 *            source's own wording.  Nothing here comes from the site's
 *            emulator or tools.
 *
 * Source's stated conditions for /hardware/measurements.html: "Most numbers
 * on this page come from one German console running at 60 Hz", 54 of the
 * test programs repeated on a first-edition NTSC console "with the same
 * timings within a few percent"; "System clocks (26.59 MHz) unless noted;
 * quiet bus unless a load is named."
 *
 * kind "measured": the source presents the figure as measured on a console.
 * kind "stated":   the source states the figure without calling it a
 *                  measurement (the DRAM page figures illustrate "Atari's
 *                  timing, not a measurement", and equal the JTRM MEMCON1
 *                  table this repository already uses, so they are not
 *                  independent evidence).
 *
 * These figures are one independent source.  They do not override the
 * project's own references (JTRM, docs/jtrm-*.md, the hardware probe data
 * behind DRAM Timing = measured).  See docs/almanac-timing-tests.md.
 */
#ifndef ALMANAC_TIMING_H
#define ALMANAC_TIMING_H

struct almanac_point
{
    const char *id;
    double lo;            /* published value, or low end of a range */
    double hi;            /* high end of the range (== lo for one value) */
    double aux;           /* second published number, see aux_what; 0 if none */
    const char *aux_what;
    const char *units;
    const char *kind;     /* "measured" or "stated", see above */
    const char *page;     /* path on https://atari-jaguar.com */
    const char *cond;     /* conditions as the source states them */
};

enum
{
    ALM_LINE_SYSCLKS,
    ALM_DRAM_PAGE_PHRASE,
    ALM_DRAM_ROW_CHANGE,
    ALM_DRAM_PAGE_BYTES,
    ALM_CART_TEXEL_10,
    ALM_CART_TEXEL_8,
    ALM_CART_TEXEL_6,
    ALM_CART_TEXEL_5,
    ALM_CART_TEXEL_2,
    ALM_CART_COMMERCIAL,
    ALM_M68K_NOP,
    ALM_M68K_ADD_L,
    ALM_M68K_DRAM_READ,
    ALM_M68K_DRAM_WRITE,
    ALM_M68K_READ_VC,
    ALM_M68K_CART_WORD,
    ALM_M68K_CART_LONG,
    ALM_OP_PHRASE_16BPP,
    ALM_OP_LINE_320_16BPP,
    ALM_TOM_DRAM_LOAD,
    ALM_TOM_DRAM_LOAD_68K,
    ALM_TOM_DRAM_STORE,
    ALM_TOM_CART_LOAD,
    ALM_COUNT
};

#define ALM_SYSCLK "system clocks"
#define ALM_PAGE_BUS  "/hardware/bus.html"
#define ALM_PAGE_MEAS "/hardware/measurements.html"

static const struct almanac_point almanac_timing[ALM_COUNT] =
{
    [ALM_LINE_SYSCLKS] = {
        "line_sysclks", 1690, 1690, 0, "",
        ALM_SYSCLK " per scanline", "stated", ALM_PAGE_BUS,
        "\"a line's 1690 ticks\"; the home page: 1 scanline = 1690 ticks = "
        "63.6 us, a 60 Hz field has 262 of them" },
    [ALM_DRAM_PAGE_PHRASE] = {
        "dram_page_phrase", 2, 2, 0, "",
        ALM_SYSCLK " per 64-bit phrase", "stated", ALM_PAGE_BUS,
        "a phrase that hits the open DRAM row" },
    [ALM_DRAM_ROW_CHANGE] = {
        "dram_row_change", 3, 7, 0, "",
        ALM_SYSCLK " added", "stated", ALM_PAGE_BUS,
        "a row change, on top of the 2 of the phrase" },
    [ALM_DRAM_PAGE_BYTES] = {
        "dram_page_bytes", 2048, 2048, 0, "",
        "bytes", "stated", ALM_PAGE_BUS,
        "\"the same 2 KB page\" (design advice, not labelled as measured)" },

    /* Table "Blitter cycles per pixel, by cartridge setting", column
     * "texture, 16 or 8 bpp".  aux = the cartridge read time of the row. */
    [ALM_CART_TEXEL_10] = {
        "cart_texel_16bit_10", 13.30, 13.30, 10, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "16 bit, 10 cycles; display off, quiet bus, Tom code in local RAM" },
    [ALM_CART_TEXEL_8] = {
        "cart_texel_16bit_8", 11.26, 11.26, 8, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "16 bit, 8; display off, quiet bus, Tom code in local RAM" },
    [ALM_CART_TEXEL_6] = {
        "cart_texel_16bit_6", 9.22, 9.22, 6, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "16 bit, 6; display off, quiet bus, Tom code in local RAM" },
    [ALM_CART_TEXEL_5] = {
        "cart_texel_16bit_5", 8.20, 8.20, 5, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "16 bit, 5 (Skunkboard); display off, quiet bus, Tom code in local RAM" },
    [ALM_CART_TEXEL_2] = {
        "cart_texel_16bit_2", 5.14, 5.14, 2, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "16 bit, 2 (FASTROM); display off, quiet bus, Tom code in local RAM" },
    [ALM_CART_COMMERCIAL] = {
        "cart_texel_32bit_10", 13.30, 13.30, 10, "cartridge read time, clocks",
        ALM_SYSCLK " per textured pixel", "measured", ALM_PAGE_MEAS "#cart",
        "32 bit, 10 (commercial cartridges, GameDrive); display off, quiet bus" },

    /* Table "Instruction timing" (bus "quiet apart from the display", "68000
     * code in DRAM"), column "quiet": the display off, as
     * /emulator/accuracy.html words the same nop figure ("on a quiet bus,
     * display off").  aux = the table's "nominal" column (the MC68000
     * datasheet cycles, in system clocks). */
    [ALM_M68K_NOP] = {
        "m68k_nop", 10.3, 10.3, 8, "nominal",
        ALM_SYSCLK " per instruction", "measured", ALM_PAGE_MEAS "#m68k",
        "nop / move.l d0,d1; column \"quiet\"; 68000 code in DRAM" },
    [ALM_M68K_ADD_L] = {
        "m68k_add_l", 18.5, 18.5, 16, "nominal",
        ALM_SYSCLK " per instruction", "measured", ALM_PAGE_MEAS "#m68k",
        "add.l d0,d1; column \"quiet\"; 68000 code in DRAM" },
    [ALM_M68K_DRAM_READ] = {
        "m68k_dram_read", 40.9, 40.9, 24, "nominal",
        ALM_SYSCLK " per instruction", "measured", ALM_PAGE_MEAS "#m68k",
        "move.l (a0)+,d1 (DRAM read); column \"quiet\"; 68000 code in DRAM" },
    [ALM_M68K_DRAM_WRITE] = {
        "m68k_dram_write", 45.0, 45.0, 24, "nominal",
        ALM_SYSCLK " per instruction", "measured", ALM_PAGE_MEAS "#m68k",
        "move.l d1,(a0)+ (DRAM write); column \"quiet\"; 68000 code in DRAM" },
    [ALM_M68K_READ_VC] = {
        "m68k_read_vc", 41.1, 41.1, 32, "nominal",
        ALM_SYSCLK " per instruction", "measured", ALM_PAGE_MEAS "#m68k",
        "move.w VC,d1; column \"quiet\"; 68000 code in DRAM" },

    /* Table "Blitter, Object Processor, 68000", row "68000 reads from the
     * cartridge, 32-bit at 10 cycles (MEMCON1 $1865)". */
    [ALM_M68K_CART_WORD] = {
        "m68k_cart_word", 53.6, 53.6, 0, "",
        ALM_SYSCLK " per word read", "measured", ALM_PAGE_MEAS "#details",
        "68000 reads from the cartridge, 32-bit at 10 cycles, MEMCON1 $1865; "
        "quiet bus" },
    [ALM_M68K_CART_LONG] = {
        "m68k_cart_long", 72.1, 72.1, 0, "",
        ALM_SYSCLK " per long word read", "measured", ALM_PAGE_MEAS "#details",
        "68000 reads from the cartridge, 32-bit at 10 cycles, MEMCON1 $1865; "
        "quiet bus" },

    /* Table "OP cost per NTSC line". */
    [ALM_OP_PHRASE_16BPP] = {
        "op_phrase_16bpp", 3, 3, 0, "",
        ALM_SYSCLK " per phrase", "measured", ALM_PAGE_MEAS "#op",
        "Data, 16 bpp unscaled: 3 per phrase (0.75 / px); NTSC line, bus "
        "quiet otherwise" },
    [ALM_OP_LINE_320_16BPP] = {
        "op_line_320x16bpp", 260, 260, 0, "",
        ALM_SYSCLK " per line", "measured", ALM_PAGE_BUS,
        "\"about 260 of a line's 1690 ticks\": a 320-pixel 16-bpp frame "
        "buffer" },

    /* Table "Tom (GPU) cycles per access, by load"; Tom code in local RAM. */
    [ALM_TOM_DRAM_LOAD] = {
        "tom_dram_load", 16.3, 16.3, 18.3, "alternating pages",
        ALM_SYSCLK " per access", "measured", ALM_PAGE_MEAS "#bus",
        "DRAM load, same page; column \"none\" (no other load on the bus)" },
    [ALM_TOM_DRAM_LOAD_68K] = {
        "tom_dram_load_68k_runs", 25.3, 26.0, 0, "",
        ALM_SYSCLK " per access", "measured", ALM_PAGE_MEAS "#bus",
        "DRAM load, same page; column \"68000 runs\"" },
    [ALM_TOM_DRAM_STORE] = {
        "tom_dram_store", 4.2, 4.2, 0, "",
        ALM_SYSCLK " per access", "measured", ALM_PAGE_MEAS "#bus",
        "DRAM store; column \"none\"" },
    [ALM_TOM_CART_LOAD] = {
        "tom_cart_load", 24.4, 24.4, 5, "cartridge read time, clocks",
        ALM_SYSCLK " per access", "measured", ALM_PAGE_MEAS "#bus",
        "Cartridge load (long), column \"none\"; a 16-bit Skunkboard at 5 "
        "clocks (" ALM_PAGE_BUS ")" }
};

/* /hardware/bus.html, "During active display the order, highest first".
 * The page adds that the blitter's and the GPU's high-priority modes rank
 * above the Object Processor and are in practice used only in the vertical
 * blank.  Stated, not labelled as measured. */
static const char *const almanac_bus_priority[] =
{
    "DRAM refresh",
    "Object Processor",
    "Jerry (DSP)",
    "the 68000 inside an interrupt handler",
    "Tom (GPU)",
    "blitter",
    "the 68000 outside interrupts"
};
#define ALM_BUS_PRIORITY_COUNT \
    ((int)(sizeof(almanac_bus_priority) / sizeof(almanac_bus_priority[0])))

#endif /* ALMANAC_TIMING_H */
