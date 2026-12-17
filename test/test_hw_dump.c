/*
 * test/test_hw_dump.c -- the hardware-state dump (issue #1324):
 * src/debug/hwdump.c, reached the way the app and vjbench reach it, through
 * vj_debug_iface.hw_dump (docs/hw-state-dump.md).
 *
 * Plays the frontend (private HELLO with VJ_CAP_DEBUG) on the public test
 * ROM yarc.j64.
 *
 *   A) snprintf contract: a size query (NULL, 0) gives the length; a big
 *      enough buffer gets exactly that many bytes plus the NUL; a short one
 *      is cut and still NUL-terminated; text and JSON both.
 *   B) shape: every section is present in both formats, the JSON parses as
 *      one balanced object, the frame number is frame_number().
 *   C) values: the dumped 68000 / GPU / DSP registers (both banks) equal
 *      get_regs(); TOM border colour, background and the blitter's A1_BASE
 *      poked through the debug interface come back decoded.
 *   D) the display-list walk on crafted lists: a branch looping onto itself
 *      and a two-bitmap cycle are found and marked (loop_edges), a run of 600
 *      GPU objects stops at the 512-object limit (truncated), and an OLP
 *      that points at no memory is reported unreadable, not followed.
 *      Bitmap DEPTH 5 and 6 report 24 and 0 bits per pixel.  A zero OLP or
 *      zero link ends the list (no object read at address 0), and undefined
 *      types 5-7 continue at the next phrase like the OP, stop ends it.
 *   G) MEMCON1/2, OBF and the OB0-OB3 phrase poked through the debug
 *      interface come back decoded into named fields, raw values kept.
 *   L) under a decimal-comma LC_NUMERIC (when one is installed) the JSON
 *      numbers keep a '.' radix and the caller's locale is untouched.
 *   E) read-only: a save state taken before a dump is byte-identical to one
 *      taken after it (text and JSON).
 *   F) zero effect on the emulation: 120 frames with a text AND a JSON dump
 *      after every frame end in the same chain of frame hashes and the same
 *      main-RAM hash as 120 frames with no debug interface at all.
 *
 * Needs a TEST_EXPORTS=1 core (jaguarMainRAM).
 *
 * Build:  cc -O2 -Wall -std=c99 $(INCFLAGS) -o test/test_hw_dump \
 *           test/test_hw_dump.c test/harness/harness.c -ldl -lm
 * Run:    ./test/test_hw_dump ./virtualjaguar_libretro.so test/roms/yarc.j64
 */
#include "harness/harness.h"
#include "vj_frontend_ext.h"
#include "vj_debug_iface.h"

#include <stddef.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0, g_checks = 0;
#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_fail++;                                                          \
            fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

/* ---- the fake frontend -------------------------------------------------- */
static unsigned g_caps;
static const struct vj_debug_iface *g_if;

static bool env_hook(unsigned cmd, void *data)
{
    if (cmd == VJ_ENV_HELLO) {
        struct vj_env_hello *h = (struct vj_env_hello *)data;
        if (!g_caps || !h)
            return false;
        h->caps_out = g_caps;
        return true;
    }
    if (cmd == VJ_ENV_SET_DEBUG_IFACE) {
        g_if = (const struct vj_debug_iface *)data;
        return true;
    }
    if (cmd == VJ_ENV_EVENT)
        return true;
    return false;
}

static int start(harness_config *cfg, int argc, char **argv, unsigned caps)
{
    harness_config fresh = HARNESS_CONFIG_DEFAULT;
    *cfg = fresh;
    cfg->frames = 1;
    cfg->quiet = 1;
    cfg->want_fb_hash = 1;
    g_caps = caps;
    g_if = NULL;
    harness_set_env_hook(env_hook);
    if (!harness_init_from_args(cfg, argc, argv))
        return 0;
    return harness_load_rom(cfg) ? 1 : 0;
}

static int have_dump(void)
{
    return g_if && g_if->size >= offsetof(struct vj_debug_iface, hw_dump) + sizeof(g_if->hw_dump)
           && g_if->hw_dump;
}

/* The whole dump in a malloc'ed string (NULL on failure). */
static char *dump(unsigned flags)
{
    int n = g_if->hw_dump(NULL, 0, flags);
    char *buf;

    if (n <= 0)
        return NULL;
    buf = (char *)malloc((size_t)n + 1);
    if (!buf)
        return NULL;
    if (g_if->hw_dump(buf, (unsigned)n + 1, flags) != n || strlen(buf) != (size_t)n) {
        free(buf);
        return NULL;
    }
    return buf;
}

static uint32_t fnv(const unsigned char *p, size_t n)
{
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

/* Is `s` one balanced JSON object (strings honoured), nothing after it but
 * whitespace?  Not a full parser: enough to catch a missing comma-free
 * brace, an unclosed array or text before/after the object. */
static int json_balanced(const char *s)
{
    int depth = 0, in_str = 0, started = 0;
    const char *p;

    while (*s == ' ' || *s == '\n')
        s++;
    if (*s != '{')
        return 0;
    for (p = s; *p; p++) {
        char c = *p;
        if (in_str) {
            if (c == '\\' && p[1]) p++;
            else if (c == '"') in_str = 0;
            continue;
        }
        if (c == '"') in_str = 1;
        else if (c == '{' || c == '[') { depth++; started = 1; }
        else if (c == '}' || c == ']') {
            if (--depth < 0) return 0;
            if (depth == 0) { p++; break; }
        }
        else if (c == ',' && (p[1] == '}' || p[1] == ']')) return 0;   /* trailing comma */
    }
    if (!started || depth != 0)
        return 0;
    while (*p == ' ' || *p == '\n')
        p++;
    return *p == '\0';
}

/* JSON: the text right after `"key":` inside the object that starts at
 * `"section":{`.  Good enough for the fixed field order the dump uses. */
static const char *jfind(const char *doc, const char *section, const char *key)
{
    char pat[96];
    const char *sec;

    snprintf(pat, sizeof pat, "\"%s\":{", section);
    sec = strstr(doc, pat);
    if (!sec)
        return NULL;
    snprintf(pat, sizeof pat, "\"%s\":", key);
    sec = strstr(sec, pat);
    return sec ? sec + strlen(pat) : NULL;
}

static long jnum(const char *doc, const char *section, const char *key)
{
    const char *p = jfind(doc, section, key);
    return p ? strtol(p, NULL, 10) : -999999;
}

/* Reads `n` numbers of the JSON array at `"key":[` after `"section":{`. */
static int jarray(const char *doc, const char *section, const char *key, unsigned *out, int n)
{
    const char *p = jfind(doc, section, key);
    int i;

    if (!p || *p != '[')
        return 0;
    p++;
    for (i = 0; i < n; i++) {
        char *end;
        out[i] = (unsigned)strtoul(p, &end, 10);
        if (end == p)
            return 0;
        p = end;
        if (*p == ',') p++;
    }
    return *p == ']';
}

/* ---- A / B: contract and shape ------------------------------------------- */
static void partAB(harness_config *cfg)
{
    static const char *const text_secs[] = {
        "[meta]", "[tom]", "[op_list]", "[blitter]", "[jerry]", "[interrupts]",
        "[gpu]", "[dsp]", "[m68k]"
    };
    static const char *const json_keys[] = {
        "\"meta\":{", "\"tom\":{", "\"op_list\":{", "\"blitter\":{", "\"jerry\":{",
        "\"interrupts\":{", "\"gpu\":{", "\"dsp\":{", "\"m68k\":{", "\"video\":{",
        "\"timing\":{", "\"line_rate_hz\":", "\"field_rate_hz\":", "\"timer1\":{",
        "\"i2s\":{", "\"sample_rate_hz\":", "\"a1\":{", "\"a2\":{", "\"command\":{",
        "\"list\":[", "\"bank0\":[", "\"bank1\":["
    };
    unsigned fl;
    size_t k;

    for (fl = 0; fl <= VJ_DBG_HWDUMP_JSON; fl++) {
        int n = g_if->hw_dump(NULL, 0, fl);
        char small[100];
        char one[1] = { 'x' };
        char *full;

        CHECK(n > 1000);
        memset(small, 'x', sizeof small);
        CHECK(g_if->hw_dump(small, sizeof small, fl) == n);
        CHECK(small[sizeof small - 1] == '\0' && strlen(small) == sizeof small - 1);
        CHECK(g_if->hw_dump(one, 1, fl) == n && one[0] == '\0');
        full = dump(fl);
        CHECK(full != NULL);
        if (!full)
            continue;
        CHECK(strncmp(full, small, sizeof small - 1) == 0);
        /* Same machine, same dump. */
        {
            char *again = dump(fl);
            CHECK(again && !strcmp(again, full));
            free(again);
        }
        if (fl & VJ_DBG_HWDUMP_JSON) {
            CHECK(json_balanced(full));
            for (k = 0; k < sizeof json_keys / sizeof json_keys[0]; k++)
                if (!strstr(full, json_keys[k])) {
                    fprintf(stderr, "  JSON lacks %s\n", json_keys[k]);
                    CHECK(0);
                }
            CHECK(jnum(full, "meta", "frame") == (long)g_if->frame_number());
            CHECK(jnum(full, "meta", "format_version") == 1);
        } else {
            for (k = 0; k < sizeof text_secs / sizeof text_secs[0]; k++)
                if (!strstr(full, text_secs[k])) {
                    fprintf(stderr, "  text lacks %s\n", text_secs[k]);
                    CHECK(0);
                }
            CHECK(strstr(full, "line_rate_hz") != NULL);
            CHECK(strchr(full, '{') == NULL);
        }
        free(full);
    }
}

/* ---- C: values -------------------------------------------------------------- */
static void partC(harness_config *cfg)
{
    static const unsigned char bord1[2] = { 0x12, 0x34 };   /* green $12, red $34 */
    static const unsigned char bg[2] = { 0xAB, 0xCD };
    static const unsigned char a1base[4] = { 0x00, 0x12, 0x34, 0x50 };
    struct vj_debug_regs r;
    unsigned arr[32];
    const char *m;
    char *j;
    int t;

    CHECK(g_if->poke(0xF0002A, bord1, 2, VJ_DBG_POKE_REGS) == 2);
    CHECK(g_if->poke(0xF00058, bg, 2, VJ_DBG_POKE_REGS) == 2);
    CHECK(g_if->poke(0xF02200, a1base, 4, VJ_DBG_POKE_REGS | VJ_DBG_POKE_DANGEROUS) == 4);

    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (!j)
        return;
    CHECK(jnum(j, "border", "bord1") == 0x1234);
    CHECK(jnum(j, "border", "red") == 0x34);
    CHECK(jnum(j, "border", "green") == 0x12);
    CHECK(jnum(j, "border", "bg") == 0xABCD);
    CHECK(jnum(j, "a1", "base") == 0x123450);

    CHECK(g_if->get_regs(VJ_DBG_TARGET_M68K, &r) == 1);
    /* "interrupts" has an "m68k" sub-object too: anchor on the section. */
    m = strstr(j, "\"m68k\":{\"pc\"");
    CHECK(m != NULL);
    if (m) {
        CHECK(jnum(m, "m68k", "pc") == (long)r.pc);
        CHECK(jnum(m, "m68k", "sr") == (long)(r.sr & 0xFFFF));
        CHECK(jnum(m, "m68k", "usp") == (long)r.usp);
        CHECK(jnum(m, "m68k", "ssp") == (long)r.ssp);
        CHECK(jarray(m, "m68k", "d", arr, 8) && !memcmp(arr, r.d, sizeof r.d));
        CHECK(jarray(m, "m68k", "a", arr, 8) && !memcmp(arr, r.a, sizeof r.a));
    }

    for (t = VJ_DBG_TARGET_GPU; t <= VJ_DBG_TARGET_DSP; t++) {
        /* "interrupts" has "gpu"/"dsp" sub-objects too: anchor on the
         * processor section, whose first member is "running". */
        const char *name = t == VJ_DBG_TARGET_GPU ? "gpu" : "dsp";
        char pat[32];
        const char *p;

        CHECK(g_if->get_regs(t, &r) == 1);
        snprintf(pat, sizeof pat, "\"%s\":{\"running\"", name);
        p = strstr(j, pat);
        CHECK(p != NULL);
        if (!p)
            continue;
        CHECK(jnum(p, name, "pc") == (long)r.risc_pc);
        /* The dump shows G_FLAGS / D_FLAGS as a read returns them: the live
         * Z/C/N merged in, the write-only interrupt-clear bits 9-13 as 0.
         * get_regs() gives the stored word, clear bits and all. */
        CHECK((jnum(p, name, "flags") & ~7L) == (long)(r.flags & 0xFFFFC1F8u));
        CHECK(jnum(p, name, "ctrl") == (long)r.ctrl);
        CHECK(jnum(p, name, "active_bank") == (long)r.cur_bank);
        CHECK(jarray(p, name, "bank0", arr, 32) && !memcmp(arr, r.bank0, sizeof r.bank0));
        CHECK(jarray(p, name, "bank1", arr, 32) && !memcmp(arr, r.bank1, sizeof r.bank1));
    }
    free(j);
}

/* ---- D: display-list walk ---------------------------------------------------- */
static void put_phrase(unsigned addr, unsigned hi, unsigned lo)
{
    unsigned char b[8];
    int i;
    for (i = 0; i < 4; i++) {
        b[i]     = (unsigned char)(hi >> (24 - 8 * i));
        b[4 + i] = (unsigned char)(lo >> (24 - 8 * i));
    }
    CHECK(g_if->poke(addr, b, 8, 0) == 8);
}

/* Link field (bits 24-42) of an object's first phrase. */
static unsigned link_hi(unsigned link) { return ((link >> 3) >> 8) & 0x7FF; }
static unsigned link_lo(unsigned link) { return ((link >> 3) & 0xFF) << 24; }

static void set_olp(unsigned olp)
{
    /* OLP is read word-swapped: the word at $F00022 is the high half. */
    unsigned char b[4];
    b[0] = (unsigned char)(olp >> 8);  b[1] = (unsigned char)olp;
    b[2] = (unsigned char)(olp >> 24); b[3] = (unsigned char)(olp >> 16);
    CHECK(g_if->poke(0xF00020, b, 4, VJ_DBG_POKE_REGS | VJ_DBG_POKE_DANGEROUS) == 4);
}

static void partD(harness_config *cfg)
{
    char *j, *t;
    unsigned i;
    const unsigned base = 0x100000;

    /* D1: branch (cc 0, ypos 100) whose taken arm loops onto itself; its
     * fall-through is a stop object. */
    put_phrase(base, link_hi(base), link_lo(base) | (0u << 14) | (100u << 3) | 3u);
    put_phrase(base + 8, 0, 4u | 8u);   /* stop, interrupt flag */
    set_olp(base);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(jnum(j, "op_list", "olp") == (long)base);
        CHECK(jnum(j, "op_list", "objects") == 2);
        CHECK(jnum(j, "op_list", "loop_edges") == 1);
        CHECK(strstr(j, "\"truncated\":false") != NULL);
        CHECK(strstr(j, "\"type\":\"branch\",\"ypos\":100,\"cc\":0,\"condition\":\"ypos==vc\","
                        "\"next\":1048584,\"next_obj\":1,\"next_loop\":false,"
                        "\"link\":1048576,\"link_obj\":0,\"link_loop\":true") != NULL);
        CHECK(strstr(j, "\"type\":\"stop\",\"interrupt\":true") != NULL);
        CHECK(strstr(t, "#1 address=$100008 type=stop") != NULL);
    }
    free(j);
    free(t);

    /* D1b: cc 0 with YPOS $7FF is taken on every line (op.c), so its
     * condition is "always", not "ypos==vc" (Qodo review on #1328). */
    put_phrase(base + 0x80, link_hi(base + 0x88), link_lo(base + 0x88) | (0u << 14) | (0x7FFu << 3) | 3u);
    put_phrase(base + 0x88, 0, 4u);
    set_olp(base + 0x80);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(strstr(j, "\"type\":\"branch\",\"ypos\":2047,\"cc\":0,\"condition\":\"always\",") != NULL);
        CHECK(strstr(j, "\"condition\":\"ypos==vc\"") == NULL);
    }
    free(j);

    /* D2: two bitmaps linking to each other. */
    put_phrase(base + 0x100, link_hi(base + 0x110), link_lo(base + 0x110) | (20u << 14) | (40u << 3) | 0u);
    put_phrase(base + 0x108, 0, (3u << 12) | 5u);           /* depth 3 (8 bpp), xpos 5 */
    put_phrase(base + 0x110, link_hi(base + 0x100), link_lo(base + 0x100) | (10u << 14) | (60u << 3) | 0u);
    put_phrase(base + 0x118, 0, (4u << 12) | 0xFFFu);       /* depth 4, xpos -1 */
    set_olp(base + 0x100);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(jnum(j, "op_list", "objects") == 2);
        CHECK(jnum(j, "op_list", "loop_edges") == 2);
        CHECK(strstr(j, "\"type\":\"bitmap\",\"ypos\":40,\"height\":20") != NULL);
        CHECK(strstr(j, "\"xpos\":5,\"depth\":3,\"bpp\":8") != NULL);
        CHECK(strstr(j, "\"xpos\":-1,\"depth\":4,\"bpp\":16") != NULL);
    }
    free(j);

    /* D2b: DEPTH codes 5 and 6 (Qodo review on #1328): 5 is 24-bit RGB,
     * not 1 << 5; 6 is no depth the OP renders (op.c has no path) -> 0.
     * A bitmap at depth 5 links to a scaled bitmap at depth 6, then a stop. */
    put_phrase(base + 0x200, link_hi(base + 0x210), link_lo(base + 0x210) | (8u << 14) | (30u << 3) | 0u);
    put_phrase(base + 0x208, 0, (5u << 12) | 7u);           /* depth 5, xpos 7 */
    put_phrase(base + 0x210, link_hi(base + 0x228), link_lo(base + 0x228) | (8u << 14) | (31u << 3) | 1u);
    put_phrase(base + 0x218, 0, (6u << 12) | 9u);           /* depth 6, xpos 9 */
    put_phrase(base + 0x220, 0, 0x2020u);                   /* hscale/vscale 1.0 */
    put_phrase(base + 0x228, 0, 4u);
    set_olp(base + 0x200);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(jnum(j, "op_list", "objects") == 3);
        CHECK(strstr(j, "\"type\":\"bitmap\",\"ypos\":30") != NULL);
        CHECK(strstr(j, "\"xpos\":7,\"depth\":5,\"bpp\":24") != NULL);
        CHECK(strstr(j, "\"type\":\"scaled\",\"ypos\":31") != NULL);
        CHECK(strstr(j, "\"xpos\":9,\"depth\":6,\"bpp\":0") != NULL);
        CHECK(strstr(j, "\"bpp\":32") == NULL);
        CHECK(strstr(t, " depth=5 bpp=24 ") != NULL);
        CHECK(strstr(t, " depth=6 bpp=0 ") != NULL);
    }
    free(j);
    free(t);

    /* D3: 600 GPU objects in a row, then a stop: the walk stops at 512. */
    for (i = 0; i < 600; i++)
        put_phrase(base + 0x1000 + i * 8, 0, 2u);
    put_phrase(base + 0x1000 + 600 * 8, 0, 4u);
    set_olp(base + 0x1000);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(jnum(j, "op_list", "objects") == 512);
        CHECK(jnum(j, "op_list", "limit") == 512);
        CHECK(strstr(j, "\"truncated\":true") != NULL);
        CHECK(jnum(j, "op_list", "loop_edges") == 0);
        CHECK(json_balanced(j));
    }
    free(j);

    /* D5: OLP zero is an empty list (OPProcessList: while (op_pointer)):
     * no object, and nothing read from address 0 (Qodo review on #1328). */
    set_olp(0);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(jnum(j, "op_list", "olp") == 0);
        CHECK(jnum(j, "op_list", "objects") == 0);
        CHECK(jnum(j, "op_list", "loop_edges") == 0);
        CHECK(strstr(j, "\"list\":[]") != NULL);
        CHECK(strstr(j, "\"address\":0,") == NULL);
        CHECK(strstr(t, "address=$000000") == NULL);
        CHECK(json_balanced(j));
    }
    free(j);
    free(t);

    /* D6: a zero successor ends the list too: a bitmap whose link is 0 and
     * a branch whose taken link is 0 (fall-through: a stop).  The link
     * keeps its address in the output, resolved to no object. */
    put_phrase(base + 0x300, 0, (4u << 14) | (50u << 3) | 0u);   /* bitmap, link 0 */
    put_phrase(base + 0x308, 0, (3u << 12) | 1u);
    set_olp(base + 0x300);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(jnum(j, "op_list", "objects") == 1);
        CHECK(strstr(j, "\"link\":0,\"link_obj\":-1,\"link_loop\":false") != NULL);
        CHECK(strstr(t, "type=bitmap") != NULL);
        CHECK(json_balanced(j));
    }
    free(j);
    free(t);
    put_phrase(base + 0x340, 0, (0u << 14) | (70u << 3) | 3u);   /* branch, link 0 */
    put_phrase(base + 0x348, 0, 4u);
    set_olp(base + 0x340);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(jnum(j, "op_list", "objects") == 2);
        CHECK(strstr(j, "\"next\":1049416,\"next_obj\":1,\"next_loop\":false,"
                        "\"link\":0,\"link_obj\":-1,\"link_loop\":false") != NULL);
        CHECK(strstr(j, "\"type\":\"stop\"") != NULL);
    }
    free(j);

    /* D7: an undefined type (5-7) is skipped by the OP, which goes on at the
     * next phrase (op.c: default case), so what follows it is walked: type 5,
     * type 7, a bitmap, then the stop its link names.  A stop stays the end. */
    put_phrase(base + 0x400, 0, (11u << 3) | 5u);
    put_phrase(base + 0x408, 0, (12u << 3) | 7u);
    put_phrase(base + 0x410, link_hi(base + 0x420), link_lo(base + 0x420) | (2u << 14) | (90u << 3) | 0u);
    put_phrase(base + 0x418, 0, (3u << 12) | 3u);
    put_phrase(base + 0x420, 0, 4u);
    put_phrase(base + 0x428, 0, 2u);   /* after the stop: never reached */
    set_olp(base + 0x400);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(jnum(j, "op_list", "objects") == 4);
        CHECK(strstr(j, "\"type\":\"undefined\",\"ypos\":11,"
                        "\"next\":1049608,\"next_obj\":1,\"next_loop\":false") != NULL);
        CHECK(strstr(j, "\"type\":\"undefined\",\"ypos\":12,"
                        "\"next\":1049616,\"next_obj\":2,\"next_loop\":false") != NULL);
        CHECK(strstr(j, "\"type\":\"bitmap\",\"ypos\":90") != NULL);
        CHECK(strstr(j, "\"type\":\"gpu\"") == NULL);
        CHECK(strstr(t, "#3 address=$100420 type=stop") != NULL);
        CHECK(json_balanced(j));
    }
    free(j);
    free(t);

    /* D4: OLP at the TOM registers: nothing the OP could fetch from. */
    set_olp(0xF00000);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(jnum(j, "op_list", "objects") == 1);
        CHECK(strstr(j, "\"type\":\"unreadable\"") != NULL);
    }
    free(j);
}

/* ---- L: numbers under a decimal-comma locale --------------------------------- */
/* Is the JSON value at "key": a plain number with a '.' radix? */
static int jdecimal(const char *doc, const char *section, const char *key)
{
    const char *p = jfind(doc, section, key);
    int digits = 0, dot = 0;

    if (!p)
        return 0;
    if (*p == '-')
        p++;
    for (; *p; p++) {
        if (*p >= '0' && *p <= '9')
            digits++;
        else if (*p == '.' && !dot && digits)
            dot = 1;
        else
            break;
    }
    return digits && dot && (*p == ',' || *p == '}');
}

static void partL(void)
{
    static const char *const names[] = {
        "de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8", "fr_FR.utf8", "fr_FR",
        "nl_NL.UTF-8", "ru_RU.UTF-8", "German_Germany.1252", "German"
    };
    char probe[16];
    char *j, *t;
    size_t k;
    const char *got = NULL;

    for (k = 0; k < sizeof names / sizeof names[0] && !got; k++)
        if (setlocale(LC_NUMERIC, names[k])) {
            snprintf(probe, sizeof probe, "%.1f", 1.5);
            if (strcmp(probe, "1.5") != 0)
                got = names[k];
        }
    if (!got) {
        setlocale(LC_NUMERIC, "C");
        printf("hw_dump: L skipped (no decimal-comma locale installed)\n");
        return;
    }
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(json_balanced(j));
        CHECK(jdecimal(j, "timing", "line_rate_hz"));
        CHECK(jdecimal(j, "timing", "halfline_us"));
        CHECK(jdecimal(j, "timing", "field_rate_hz"));
        CHECK(jdecimal(j, "i2s", "sample_rate_hz"));
        CHECK(strstr(t, "line_rate_hz") != NULL);
    }
    free(j);
    free(t);
    /* the dump left the caller's locale alone */
    snprintf(probe, sizeof probe, "%.1f", 1.5);
    CHECK(strcmp(probe, "1.5") != 0);
    setlocale(LC_NUMERIC, "C");
    printf("hw_dump: L ran under %s\n", got);
}

/* ---- G: MEMCON1/2, OBF and the OB0-3 phrase decoded ------------------------- */
static void poke16(unsigned addr, unsigned v)
{
    unsigned char b[2];
    b[0] = (unsigned char)(v >> 8);
    b[1] = (unsigned char)v;
    CHECK(g_if->poke(addr, b, 2, VJ_DBG_POKE_REGS | VJ_DBG_POKE_DANGEROUS) == 2);
}

/* OB0 $F00010 = phrase[15:0] .. OB3 $F00016 = phrase[63:48] (op.c,
 * OPSetCurrentObject). */
static void set_ob(unsigned hi, unsigned lo)
{
    poke16(0xF00010, lo & 0xFFFF);
    poke16(0xF00012, lo >> 16);
    poke16(0xF00014, hi & 0xFFFF);
    poke16(0xF00016, hi >> 16);
}

static void partG(harness_config *cfg)
{
    char *j, *t;
    char want[160];
    unsigned hi, lo;
    unsigned long long data;

    /* MEMCON1 $48CD: ROMHI, ROMWIDTH 2, ROMSPEED 1, DRAMSPEED 2, FASTROM,
     * IOSPEED 1, CPU32.  MEMCON2 $152D: COLS0 1, DWIDTH0 3, COLS1 2,
     * DWIDTH1 0, REFRATE 5, BIGEND, not HILO. */
    poke16(0xF00000, 0x48CD);
    poke16(0xF00002, 0x152D);
    poke16(0xF00026, 0x0001);
    /* A GPU object: YPOS 77, DATA = phrase bits 14-63. */
    hi = 0x12345678u;
    lo = 0x9ABC0000u | (77u << 3) | 2u;
    set_ob(hi, lo);
    j = dump(VJ_DBG_HWDUMP_JSON);
    t = dump(0);
    CHECK(j && t);
    if (j && t) {
        CHECK(json_balanced(j));
        CHECK(strstr(j, "\"memory\":{\"memcon1\":18637,\"romhi\":true,\"romwidth\":2,"
                        "\"rom_width_bits\":32,\"romspeed\":1,\"dramspeed\":2,"
                        "\"fastrom\":true,\"rom_clocks\":2,\"iospeed\":1,\"cpu32\":true,"
                        "\"memcon2\":5421,\"cols0\":1,\"dram0_columns\":512,\"dwidth0\":3,"
                        "\"dram0_width_bits\":64,\"cols1\":2,\"dram1_columns\":1024,"
                        "\"dwidth1\":0,\"dram1_width_bits\":8,\"refrate\":5,"
                        "\"bigend\":true,\"hilo\":false}") != NULL);
        CHECK(strstr(j, "\"obf\":1,\"obf_flag\":true") != NULL);
        data = ((((unsigned long long)hi) << 32) | lo) >> 14;
        snprintf(want, sizeof want,
                 "\"current_object\":\"0x%08X%08X\",\n\"current_object_decoded\":{"
                 "\"type\":\"gpu\",\"ypos\":77,\"data\":\"0x%016llX\"}",
                 hi, lo, data);
        CHECK(strstr(j, want) != NULL);
        CHECK(strstr(t, "memcon1          $48CD") != NULL);
        CHECK(strstr(t, "rom_clocks       2") != NULL);
        CHECK(strstr(t, "current_object_decoded:") != NULL);
        CHECK(strstr(t, "obf_flag         yes") != NULL);
    }
    free(j);
    free(t);

    /* FASTROM off: ROMSPEED 1 costs 8 clocks.  OBF clear.  A bitmap phrase
     * 0: HEIGHT 20, YPOS 40, DATA $123450, LINK $100110. */
    poke16(0xF00000, 0x484D);
    poke16(0xF00026, 0x0000);
    hi = link_hi(0x100110) | ((0x123450u >> 3) << 11);
    lo = link_lo(0x100110) | (20u << 14) | (40u << 3) | 0u;
    set_ob(hi, lo);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j) {
        CHECK(strstr(j, "\"fastrom\":false,\"rom_clocks\":8,") != NULL);
        CHECK(strstr(j, "\"obf\":0,\"obf_flag\":false") != NULL);
        CHECK(strstr(j, "\"current_object_decoded\":{\"type\":\"bitmap\",\"ypos\":40,"
                        "\"height\":20,\"data\":1193040,\"link\":1048848}") != NULL);
    }
    free(j);

    /* A stop object with its interrupt flag: no YPOS. */
    set_ob(0, 8u | 4u);
    j = dump(VJ_DBG_HWDUMP_JSON);
    CHECK(j != NULL);
    if (j)
        CHECK(strstr(j, "\"current_object_decoded\":{\"type\":\"stop\",\"interrupt\":true}") != NULL);
    free(j);
}

/* ---- E: a dump leaves the save state alone ---------------------------------- */
static void partE(harness_config *cfg)
{
    size_t (*ssize)(void);
    bool (*ser)(void *, size_t);
    unsigned char *a, *b;
    size_t n;
    char *d;

    *(void **)&ssize = harness_dlsym(cfg, "retro_serialize_size");
    *(void **)&ser = harness_dlsym(cfg, "retro_serialize");
    CHECK(ssize && ser);
    if (!ssize || !ser)
        return;
    n = ssize();
    CHECK(n > 0);
    a = (unsigned char *)malloc(n);
    b = (unsigned char *)malloc(n);
    CHECK(a && b);
    if (a && b && n) {
        CHECK(ser(a, n));
        d = dump(0);
        free(d);
        d = dump(VJ_DBG_HWDUMP_JSON);
        free(d);
        CHECK(ser(b, n));
        CHECK(memcmp(a, b, n) == 0);
    }
    free(a);
    free(b);
}

/* ---- F: 120 frames, dumps every frame vs none --------------------------------- */
static void run_digest(int argc, char **argv, int with_dump, uint32_t *fb, uint32_t *ram)
{
    harness_config cfg;
    unsigned char **pram;
    uint32_t chain = 2166136261u;
    unsigned f;

    CHECK(start(&cfg, argc, argv, with_dump ? (VJ_CAP_EVENTS | VJ_CAP_DEBUG) : 0));
    CHECK(!with_dump || have_dump());
    for (f = 0; f < 120; f++) {
        harness_step(&cfg);
        chain = (chain ^ cfg.last_fb_hash) * 16777619u;
        if (with_dump && have_dump()) {
            free(dump(0));
            free(dump(VJ_DBG_HWDUMP_JSON));
        }
    }
    pram = (unsigned char **)harness_dlsym(&cfg, "jaguarMainRAM");
    *fb = chain;
    *ram = (pram && *pram) ? fnv(*pram, 0x200000) : 0;
    harness_shutdown(&cfg);
}

static void partF(int argc, char **argv)
{
    uint32_t fb0, ram0, fb1, ram1;

    run_digest(argc, argv, 0, &fb0, &ram0);
    run_digest(argc, argv, 1, &fb1, &ram1);
    CHECK(ram0 != 0);
    CHECK(fb0 == fb1);
    CHECK(ram0 == ram1);
    if (fb0 != fb1 || ram0 != ram1)
        fprintf(stderr, "  fb chain %08x vs %08x, ram %08x vs %08x\n",
                (unsigned)fb0, (unsigned)fb1, (unsigned)ram0, (unsigned)ram1);
}

int main(int argc, char **argv)
{
    harness_config cfg;
    unsigned f;

    if (!start(&cfg, argc, argv, VJ_CAP_EVENTS | VJ_CAP_DEBUG) || !have_dump()) {
        fprintf(stderr, "hw_dump: core did not load, or has no hw_dump\n");
        return 1;
    }
    for (f = 0; f < 90; f++)
        harness_step(&cfg);
    partAB(&cfg);
    partE(&cfg);
    partC(&cfg);
    partD(&cfg);
    partG(&cfg);
    partL();
    harness_shutdown(&cfg);

    partF(argc, argv);

    harness_set_env_hook(NULL);
    printf("hw_dump: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
