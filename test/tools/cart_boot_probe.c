/*
 * test/tools/cart_boot_probe.c — one-ROM cartridge boot probe for the
 * cartridge compatibility matrix (test/tools/cart_boot_matrix.sh).
 *
 * Runs a cartridge headlessly for N frames and emits one machine-parseable
 * line the sweep script classifies:
 *
 *   CARTPROBE rom="<path>" frames=<rendered> w=<W> h=<H> pc_valid=<0|1> \
 *       pc=$<FINALPC> \
 *       nonblack_max_pct=<peak %% of any frame lit> lit_frames=<frames meeting --lit-percent (default 1)> \
 *       motion=<distinct sampled frame hashes> \
 *       audio_nonsilent=<samples> audio_onset=<frame|-1> \
 *       bios_ran=<0|1> handoff=<frame|-1> final_op=$<WORD> halt_frames=<n> halt_pc=$<PC> \
 *       scored_from=<frame> scored_frames=<n> scored_lit_frames=<n> \
 *       scored_motion=<n> scored_audio_nonsilent=<samples> \
 *       trap_frames=<n> trap_pc=$<PC> trap_handler=$<PC> \
 *       size=<bytes> crc32=$<CRC> hdr_byte0=$<XX> filedb=<0|1> \
 *       [filedb_flags=$<FLAGS> filedb_name="<name>" filedb_verified_sibling=$<CRC>]
 *
 * The first block of fields covers the whole run.  The last block is the
 * image's identity (probe_identity below, issue #976); the sweep copies it
 * into the row's `<!-- id: ... -->` stamp for the site generator.  The second block is the
 * BOOT-ROM-RELATIVE view (issue #852): under --bios the Jaguar boot ROM plays
 * a ~490-frame logo animation + jingle before it hands the 68K to the cart,
 * and that animation is identical for every title, so scoring it as the
 * title's "video moving" / "audio" is meaningless.  The probe therefore finds
 * the handoff itself and restarts the scored counters there:
 *
 *   bios_ran     1 if --bios was given AND the 68K was executing in the boot
 *                ROM window ($E00000-$E3FFFF) at the end of frame 1.  Headerless
 *                RAM-loaded executables (e.g. .jag homebrew) never run the boot
 *                ROM even under --bios: bios_ran=0 and nothing is excluded.
 *   handoff      frame at whose end the 68K (or, via the pcQueue ring, one of
 *                its last 1024 instructions) was in cartridge space
 *                ($800000-$DFFFFF); 0 when bios_ran=0 (no boot phase); -1 when
 *                the boot ROM ran but no handoff was ever seen.
 *   final_op     the opcode word at the final PC.  $60FE is BRA.S * -- the boot
 *                ROM's own halt loop (it executes ILLEGAL, NOP, BRA.S * when it
 *                rejects the cartridge).
 *   halt_frames  consecutive frames the 68K has been parked on a $60FE loop:
 *                the final PC is one, or (the frame ended inside an interrupt
 *                handler, which a slow bus timing makes the usual case) one of
 *                the last 1024 instructions in the pcQueue ring was.
 *   halt_pc      that loop's address (0 when halt_frames is 0).
 *   scored_*     the counters restarted at the handoff (== whole-run values
 *                whenever there is no boot phase or no handoff was seen).
 *   trap_frames  consecutive frames, up to the last one, that ended with the
 *                68K stuck in an exception loop (issue #975): every PC in the
 *                pcQueue ring is either inside an exception handler that is
 *                an RTE or a BRA.S * and that one of vectors 2-11 points at,
 *                or one single other PC (the instruction that keeps
 *                faulting).  Two shapes: parked in the loader's ILLEGAL guard
 *                ($1000: BRA.S *, vector 4), and an RTE ping-pong between a
 *                faulting PC and the HLE RTE stub.  The final PC alone is
 *                in RAM or cart space for both, so it scored GAME_CODE.
 *   trap_pc      the faulting PC.  For a parked guard it is the PC saved in
 *                the exception frame at SP+2 (the guard never pops it).
 *   trap_handler the handler the ring sits in.
 *
 * With --post-handoff N the run stops N frames after the handoff, with
 * --frames as the hard cap, and stops early once the boot ROM has sat in its
 * halt loop for PROBE_PARK_FRAMES frames (a rejected cart never gets better).
 * Crash-watchdog signatures are not handoff-relative (see cart_classify.sh).
 *
 * Deliberately does NOT classify.  The stage taxonomy, the crash-watchdog
 * signature greps, and the honesty rules ("boots headlessly" is not
 * "completed the game") live in one place: the sweep script.  Watchdog
 * signatures reach the script through this probe's stderr because the
 * harness forwards core WARN/ERR log lines by default.
 *
 * The wide test ABI (make TEST_EXPORTS=1) exposes m68k_get_reg and the
 * reset-fill observer. The latter masks host pixels sourced from
 * undrawn nonzero RAM before either video counter sees the frame.
 *
 * Build:
 *   cc -O2 -Wall -std=c99 -I. -I./src -I./libretro-common/include \
 *      -o test/tools/cart_boot_probe test/tools/cart_boot_probe.c \
 *      test/harness/harness.c -ldl -lm
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../harness/harness.h"
#include "../../src/core/filedb.h"   /* struct RomIdentifier: the identity fields (#976) */

/* src/m68000/m68kinterface.h: D0-D7, A0-A7, then PC.  The enum is part of
 * the UAE core's stable interface; 16 is M68K_REG_PC.  (Same pattern as
 * test/tools/cd_wedge_probe.c.) */
#define PROBE_M68K_REG_PC 16
#define PROBE_M68K_REG_A7 15

/* 68K address windows.  The boot ROM lives at $E00000 (the core maps the
 * embedded image there); cartridge space is $800000-$DFFFFF. */
#define PROBE_BOOT_LO  0xE00000u
#define PROBE_BOOT_HI  0xE3FFFFu
#define PROBE_CART_LO  0x800000u
#define PROBE_CART_HI  0xDFFFFFu
/* BRA.S * -- the boot ROM's halt loop after it rejects the cartridge. */
#define PROBE_OP_HALT  0x60FEu
/* Consecutive frames parked on PROBE_OP_HALT before the probe calls it a
 * rejected cart and stops.  cart_boot_matrix.sh requires the same count. */
#define PROBE_PARK_FRAMES 30u
/* pcQueue (src/core/jaguar.c) is a 1024-entry ring of the last 68K PCs. */
#define PROBE_PCQ_LEN 0x400u
/* RTE: the HLE exception stub returns to the faulting instruction. */
#define PROBE_OP_RTE  0x4E73u
/* Vectors 2-11: bus error, address error, illegal instruction, zero divide,
 * CHK, TRAPV, privilege violation, trace, line A, line F. */
#define PROBE_VEC_FIRST 2u
#define PROBE_VEC_LAST  11u

typedef struct {
    double max_nonblack_pct;     /* peak percentage at each frame's own resolution */
    unsigned lit_frames;         /* frames with >~1%% non-black pixels */
    unsigned last_w, last_h;
    unsigned frames;             /* frames with a non-duped video callback */
    unsigned distinct_hashes;    /* frames whose sampled hash differed from
                                    the previous frame's — motion evidence */
    uint32_t prev_hash;
    int      have_prev;
} probe_video_state;

/* Whole-run and since-handoff views of the same stream. */
typedef struct {
    probe_video_state whole;
    probe_video_state scored;
} probe_video_pair;

/* The demo suite supplies its configured visibility threshold. Cartridge
 * matrix callers retain the default one-percent criterion. */
static double probe_lit_percent = 1.0;

static void probe_video_track(probe_video_state *st, unsigned width,
                              unsigned height, unsigned nonblack,
                              uint32_t hash)
{
    double pct = 100.0 * nonblack / ((double)width * height);
    if (pct > st->max_nonblack_pct)
        st->max_nonblack_pct = pct;
    if (nonblack && pct >= probe_lit_percent)
        st->lit_frames++;
    st->frames++;
    st->last_w = width;
    st->last_h = height;
    if (st->have_prev && hash != st->prev_hash)
        st->distinct_hashes++;
    st->prev_hash = hash;
    st->have_prev = 1;
}

static void probe_video_cb(void *userdata, const void *data,
                           unsigned width, unsigned height, size_t pitch)
{
    probe_video_pair *pair = (probe_video_pair *)userdata;
    const uint8_t *rows;
    uint32_t hash;
    unsigned nonblack, x, y;

    if (!data || !width || !height)
        return;

    rows = (const uint8_t *)data;
    hash = 2166136261u;
    nonblack = 0;
    /* Inspect every pixel: a fixed sampling grid can land entirely on dark
     * stripes (tj_julia after the visible-window shift) and report a black
     * screen even while the picture animates. Respect the frontend pitch. */
    for (y = 0; y < height; y++) {
        const uint32_t *px = (const uint32_t *)(rows + y * pitch);
        for (x = 0; x < width; x++) {
            uint32_t v = px[x] & 0x00FFFFFFu;
            if (v != 0)
                nonblack++;
            hash ^= v;
            hash *= 16777619u;
        }
    }
    probe_video_track(&pair->whole, width, height, nonblack, hash);
    probe_video_track(&pair->scored, width, height, nonblack, hash);
}

/* Boot-ROM handoff tracking, driven from the per-frame callback. */
typedef struct {
    harness_config *cfg;
    probe_video_pair *video;
    unsigned int (*get_reg)(void *, int);
    const uint8_t *memspace;     /* jagMemSpace: big-endian bytes */
    const uint32_t *pc_queue;    /* last PROBE_PCQ_LEN 68K PCs */
    unsigned post_handoff;       /* 0 = run to --frames */
    int      bios_ran;
    int      handoff;            /* -1 unseen, else frame */
    unsigned scored_from;
    unsigned audio_base;         /* cfg.audio.total_nonsilent at handoff */
    unsigned long final_pc;
    unsigned final_op;
    unsigned halt_frames;
    unsigned long halt_pc;
    unsigned trap_frames;        /* consecutive frames ending in a trap loop */
    unsigned long trap_pc;
    unsigned long trap_handler;
} probe_boot_state;

static int probe_in_cart(unsigned long pc)
{
    return pc >= PROBE_CART_LO && pc <= PROBE_CART_HI;
}

static void probe_mark_handoff(probe_boot_state *b, unsigned frame, int fresh)
{
    b->handoff = (int)frame;
    b->scored_from = frame;
    if (fresh) {
        /* Restart the scored counters: frames after this one are the title's. */
        memset(&b->video->scored, 0, sizeof(b->video->scored));
        b->audio_base = b->cfg->audio.total_nonsilent;
    }
}

static unsigned probe_op_at(const uint8_t *mem, unsigned long addr)
{
    return (unsigned)((mem[addr] << 8) | mem[addr + 1]);
}

/* 1 when the 68K is parked on a BRA.S * below the cartridge: at the final
 * PC, or interrupted out of one within the last 1024 instructions.  The
 * boot ROM keeps its video interrupt running while it sits in the reject
 * halt, so a frame can end inside the handler; the end-of-frame PC alone
 * then never shows the halt. */
static int probe_halt_loop(const probe_boot_state *b, unsigned long pc,
                           unsigned long *halt)
{
    unsigned i;

    if (b->final_op == PROBE_OP_HALT) {
        *halt = pc;
        return 1;
    }
    if (!b->pc_queue || !b->memspace)
        return 0;
    for (i = 0; i < PROBE_PCQ_LEN; i++) {
        unsigned long q = b->pc_queue[i] & 0xFFFFFFu;

        if (q + 1 < PROBE_BOOT_HI && !probe_in_cart(q)
            && probe_op_at(b->memspace, q) == PROBE_OP_HALT) {
            *halt = q;
            return 1;
        }
    }
    return 0;
}

/* 1 when the pcQueue ring shows the 68K stuck in an exception loop (see
 * trap_frames above).  *fault gets the faulting PC (the handler itself when
 * the ring holds nothing else), *handler the handler. */
static int probe_trap_loop(const probe_boot_state *b, unsigned long *fault,
                           unsigned long *handler)
{
    unsigned long uniq[4];
    unsigned nuniq = 0, i, j, v, others;
    unsigned long other = 0;

    if (!b->memspace || !b->pc_queue)
        return 0;
    for (i = 0; i < PROBE_PCQ_LEN; i++) {
        unsigned long pc = b->pc_queue[i] & 0xFFFFFFu;

        for (j = 0; j < nuniq && uniq[j] != pc; j++)
            ;
        if (j == nuniq) {
            if (nuniq == 4)
                return 0;           /* a real loop, not a trap */
            uniq[nuniq++] = pc;
        }
    }
    for (v = PROBE_VEC_FIRST; v <= PROBE_VEC_LAST; v++) {
        const uint8_t *p = b->memspace + v * 4u;
        unsigned long h = (((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16)
                           | ((unsigned long)p[2] << 8) | p[3]) & 0xFFFFFFu;
        unsigned long end;

        if ((h & 1u) || h + 4u > 0xFFFFFFu)
            continue;
        /* The handler is an RTE or a BRA.S *, or the HLE long-frame stub
         * (ADDQ #8,SP then RTE): every handler PC lies in [h, h+4). */
        if (probe_op_at(b->memspace, h) != PROBE_OP_HALT
            && probe_op_at(b->memspace, h) != PROBE_OP_RTE
            && probe_op_at(b->memspace, h + 2) != PROBE_OP_RTE)
            continue;
        end = h + 4u;
        for (j = 0; j < nuniq && (uniq[j] < h || uniq[j] >= end); j++)
            ;
        if (j == nuniq)
            continue;               /* the ring never entered this handler */
        others = 0;
        for (j = 0; j < nuniq; j++)
            if (uniq[j] < h || uniq[j] >= end) {
                others++;
                other = uniq[j];
            }
        if (others > 1)
            continue;
        /* A lone RTE with nothing faulting is not a loop. */
        if (others == 0 && probe_op_at(b->memspace, h) != PROBE_OP_HALT)
            continue;
        *fault = others ? other : h;
        if (!others && b->get_reg) {
            /* Parked: the group-1/2 exception frame (SR, then PC) is still
             * on the stack. */
            unsigned long sp = b->get_reg(NULL, PROBE_M68K_REG_A7) & 0xFFFFFFu;

            if (sp + 6u <= 0x200000u)
                *fault = (((unsigned long)b->memspace[sp + 2] << 24)
                          | ((unsigned long)b->memspace[sp + 3] << 16)
                          | ((unsigned long)b->memspace[sp + 4] << 8)
                          | b->memspace[sp + 5]) & 0xFFFFFFu;
        }
        *handler = h;
        return 1;
    }
    return 0;
}

static bool probe_frame_cb(void *userdata, unsigned frame)
{
    probe_boot_state *b = (probe_boot_state *)userdata;
    unsigned long pc = b->get_reg(NULL, PROBE_M68K_REG_PC) & 0xFFFFFFu;

    b->final_pc = pc;
    b->final_op = (pc + 1 < PROBE_BOOT_HI && b->memspace)
        ? (unsigned)((b->memspace[pc] << 8) | b->memspace[pc + 1]) : 0xFFFFu;

    if (frame == 1) {
        b->bios_ran = b->cfg->use_bios &&
                      pc >= PROBE_BOOT_LO && pc <= PROBE_BOOT_HI;
        if (!b->bios_ran)
            probe_mark_handoff(b, 0, 0);   /* no boot phase: score it all */
    }

    if (b->handoff < 0) {
        int in_cart = probe_in_cart(pc);
        unsigned long halt = 0;
        unsigned i;

        /* A title that copies itself to RAM straight away could be missed by
         * an end-of-frame PC check; the pcQueue ring widens the window to
         * its last 1024 instructions. */
        for (i = 0; !in_cart && b->pc_queue && i < PROBE_PCQ_LEN; i++)
            if (probe_in_cart(b->pc_queue[i] & 0xFFFFFFu))
                in_cart = 1;
        if (in_cart) {
            probe_mark_handoff(b, frame, 1);
        } else if (probe_halt_loop(b, pc, &halt)) {
            if (b->halt_frames && b->halt_pc == halt)
                b->halt_frames++;
            else
                b->halt_frames = 1;
            b->halt_pc = halt;
            if (b->halt_frames >= PROBE_PARK_FRAMES)
                return false;   /* rejected: the boot ROM halted itself */
        } else {
            b->halt_frames = 0;
        }
    }

    {
        unsigned long fault = 0, handler = 0;

        if (probe_trap_loop(b, &fault, &handler)) {
            if (!b->trap_frames || fault != b->trap_pc)
                b->trap_frames = 0;
            b->trap_frames++;
            b->trap_pc = fault;
            b->trap_handler = handler;
        } else {
            b->trap_frames = 0;
        }
    }

    if (b->post_handoff && b->handoff >= 0 &&
        frame >= (unsigned)b->handoff + b->post_handoff)
        return false;
    return true;
}

/* Identity of the image under test (issue #976), read from the core right
 * after the load so the site generator can say WHY the boot ROM rejected
 * a file instead of "not yet verified":
 *
 *   size          bytes of the image the core kept (a prepended copier
 *                 header, when the loader strips one, is not counted)
 *   crc32         the core's jaguarMainROMCRC32 -- the CRC filedb is keyed
 *                 on (whole image, or image minus a universal header)
 *   hdr_byte0     the byte at $800000 as the boot ROM sees it: $F6..$FE
 *                 is the negated RSA boot-block count of a signed
 *                 cartridge ($F6 = Atari's 10-block header, $F7..$FE the
 *                 2..9-block jagcrypt carts; see JaguarCartNeedsBIOS in
 *                 src/core/file.c, issues #784/#785); anything else is an
 *                 image the boot ROM cannot authenticate (an Alpine image
 *                 reads the loader's $FF fill, a RAM-loaded executable
 *                 the untouched slot, $00)
 *   filedb        1 when the CRC is in src/core/filedb.c, then
 *   filedb_flags  its FileFlags (FF_BAD_DUMP $40, FF_VERIFIED $80, ...),
 *   filedb_name   its name (quoted; filedb names carry no quotes), and
 *   filedb_verified_sibling  the CRC of a verified filedb entry of the
 *                 same name ($00000000 when there is none)
 *
 * Every field is omitted when the core does not export the symbols (a
 * core built without TEST_EXPORTS=1 exports none of them). */
typedef struct {
    int have;
    uint32_t size;
    uint32_t crc32;
    unsigned hdr_byte0;
    const struct RomIdentifier *entry;
    uint32_t sibling_crc;
} probe_identity_t;

static void probe_identity(harness_config *cfg, probe_identity_t *id)
{
    const uint32_t *crc_p = (const uint32_t *)harness_dlsym(cfg, "jaguarMainROMCRC32");
    const uint32_t *size_p = (const uint32_t *)harness_dlsym(cfg, "jaguarROMSize");
    const uint8_t *memspace = (const uint8_t *)harness_dlsym(cfg, "jagMemSpace");
    const struct RomIdentifier *(*find_rom)(uint32_t) =
        (const struct RomIdentifier *(*)(uint32_t))harness_dlsym(cfg, "FindRomIdentifier");
    const struct RomIdentifier *(*find_verified)(const struct RomIdentifier *) =
        (const struct RomIdentifier *(*)(const struct RomIdentifier *))
        harness_dlsym(cfg, "FindVerifiedRomVariant");
    const struct RomIdentifier *sib;

    if (!crc_p || !size_p || !memspace)
        return;
    id->have = 1;
    id->size = *size_p;
    id->crc32 = *crc_p;
    id->hdr_byte0 = memspace[PROBE_CART_LO];
    id->entry = find_rom ? find_rom(id->crc32) : NULL;
    sib = (id->entry && find_verified) ? find_verified(id->entry) : NULL;
    id->sibling_crc = sib ? sib->crc32 : 0;
}

static void probe_print_identity(const probe_identity_t *id)
{
    if (!id->have)
        return;
    printf(" size=%lu crc32=$%08lX hdr_byte0=$%02X filedb=%d",
           (unsigned long)id->size, (unsigned long)id->crc32,
           id->hdr_byte0, id->entry ? 1 : 0);
    if (id->entry)
        printf(" filedb_flags=$%03lX filedb_name=\"%s\" filedb_verified_sibling=$%08lX",
               (unsigned long)id->entry->flags, id->entry->name,
               (unsigned long)id->sibling_crc);
}

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    probe_video_pair vpair;
    probe_boot_state boot;
    probe_identity_t ident;
    probe_video_state *vstate = &vpair.whole;
    probe_video_state *sstate = &vpair.scored;
    unsigned int (*get_reg)(void *, int) = NULL;
    unsigned long final_pc = 0;
    int pc_valid = 0;
    unsigned i;
    static uint8_t reset_ram[2 * 1024 * 1024];
    uint8_t **reference;
    harness_result res;

    memset(&vpair, 0, sizeof(vpair));
    memset(&boot, 0, sizeof(boot));
    memset(&ident, 0, sizeof(ident));
    boot.handoff = -1;

    cfg.frames = 600;
    cfg.quiet = 1;
    if (!harness_init_from_args(&cfg, argc, argv))
        return 2;
    /* The harness skips flags it does not know. */
    for (i = 1; (int)i < argc; i++) {
        if (strcmp(argv[i], "--post-handoff") == 0)
            boot.post_handoff = (int)i + 1 < argc
                ? (unsigned)strtoul(argv[i + 1], NULL, 10) : 0;
        else if (strcmp(argv[i], "--lit-percent") == 0) {
            char *end;
            double value;
            if ((int)i + 1 >= argc) {
                fprintf(stderr, "--lit-percent requires a percentage in (0, 100]\n");
                return 2;
            }
            value = strtod(argv[++i], &end);
            if (*end || !(value > 0.0 && value <= 100.0)) {
                fprintf(stderr, "--lit-percent requires a percentage in (0, 100]\n");
                return 2;
            }
            probe_lit_percent = value;
        }
    }
    cfg.video_callback = probe_video_cb;
    cfg.video_callback_data = &vpair;

    reference = (uint8_t **)harness_dlsym(&cfg, "vjtrace_boot_video_reference");
    if (!reference) {
        fprintf(stderr, "cart_boot_probe requires a current TEST_EXPORTS=1 core for video scoring\n");
        return 2;
    }
    *reference = reset_ram;

    if (!harness_load_rom(&cfg)) {
        printf("CARTPROBE rom=\"%s\" load_fail=1\n",
               cfg.rom_path ? cfg.rom_path : "?");
        harness_shutdown(&cfg);
        return 3;
    }

    get_reg = (unsigned int (*)(void *, int))
        harness_dlsym(&cfg, "m68k_get_reg");
    if (get_reg) {
        boot.cfg = &cfg;
        boot.video = &vpair;
        boot.get_reg = get_reg;
        boot.memspace = (const uint8_t *)harness_dlsym(&cfg, "jagMemSpace");
        boot.pc_queue = (const uint32_t *)harness_dlsym(&cfg, "pcQueue");
        cfg.frame_callback = probe_frame_cb;
        cfg.frame_callback_data = &boot;
    }

    /* harness_load_rom above ran retro_load_game, and the core loads the
     * image inside it (libretro.c retro_load_game -> JaguarLoadFile), so
     * the CRC, size and cart slot are final here; harness_run only steps
     * frames. */
    probe_identity(&cfg, &ident);

    harness_run(&cfg);

    if (get_reg) {
        final_pc = get_reg(NULL, PROBE_M68K_REG_PC) & 0xFFFFFFu;
        pc_valid = 1;
    }

    printf("CARTPROBE rom=\"%s\" frames=%u w=%u h=%u pc_valid=%d pc=$%06lX "
           "nonblack_max_pct=%.1f lit_frames=%u motion=%u "
           "audio_nonsilent=%u audio_onset=%d "
           "bios_ran=%d handoff=%d final_op=$%04X halt_frames=%u halt_pc=$%06lX "
           "scored_from=%u scored_frames=%u scored_lit_frames=%u "
           "scored_motion=%u scored_audio_nonsilent=%u "
           "trap_frames=%u trap_pc=$%06lX trap_handler=$%06lX",
           cfg.rom_path, cfg.video.total_frames_rendered,
           vstate->last_w, vstate->last_h, pc_valid, final_pc,
           vstate->max_nonblack_pct, vstate->lit_frames, vstate->distinct_hashes,
           cfg.audio.total_nonsilent, cfg.audio.first_audio_frame,
           boot.bios_ran, boot.handoff, boot.final_op, boot.halt_frames,
           boot.halt_frames ? boot.halt_pc : 0ul,
           boot.scored_from, sstate->frames, sstate->lit_frames,
           sstate->distinct_hashes,
           cfg.audio.total_nonsilent - boot.audio_base,
           boot.trap_frames, boot.trap_pc, boot.trap_handler);
    probe_print_identity(&ident);
    printf("\n");

    res.status = "INFO";
    res.name = "cart_boot_probe";
    res.detail = "see CARTPROBE line";
    harness_report(&cfg, &res, 1);
    harness_shutdown(&cfg);
    return 0;
}
