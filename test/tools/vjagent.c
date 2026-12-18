/* test/tools/vjagent.c -- headless debug session for agents and scripts:
 * one command per line on stdin, exactly one JSON object per line on stdout.
 *
 * Loads the core and a ROM (the same harness and option defaults as
 * test/tools/vjbench, so the same input gives the same frames), keeps the
 * machine alive between commands and drives it through the core's debug
 * interface (src/debug/vj_debug_iface.h), which it is handed by answering
 * the private VJ_ENV_HELLO with VJ_CAP_DEBUG (src/core/vj_frontend_ext.h).
 * Nothing here reaches into core internals: no dlsym of a core symbol.
 *
 * A breakpoint halts the core INSIDE retro_run(): the core calls this
 * tool's halt_pump, which reads further commands from stdin right there
 * (registers, memory, disassembly ... all work on the frozen machine) until
 * one resumes it (continue, run, step, until) or quits.
 *
 * Protocol, commands and examples: docs/agent-session.md.
 *
 * Build:
 *   make test/tools/vjagent
 * Run:
 *   printf 'run 60\nstate\nquit\n' | \
 *       test/tools/vjagent ./virtualjaguar_libretro.so test/roms/yarc.j64
 *
 * Exit: 0 after quit or end of input; 1 when the core or the ROM does not
 * load (a {"ok":false,...} line says why); 2 on a usage error.
 */

/* getline()/mkstemp()/setenv()/fdopen()/dup() are POSIX; glibc hides them
 * under -std=c99. */
#if !defined(__APPLE__) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../harness/harness.h"
#include "../../libretro-common/include/libretro.h"
#include "../../src/core/vj_frontend_ext.h"
#include "../../src/debug/vj_debug_iface.h"
#include "../../app/third_party/musashi/vj_m68kdasm.h"

#define DRAM_TIMING_KEY  "virtualjaguar_dram_timing"
#define DEFAULT_BUDGET   600u          /* frames `continue` / `step` / `until` may run */
#define MAX_COUNT        100000000L
#define MAX_MEM_LEN      65536u
#define MAX_DIS_LINES    512u
#define MAX_STEPS        1000000u
#define MAX_USER_BP      64
#define MAX_TOKENS       8
#define BUS_ADDR_MASK    0x00FFFFFFu

/* ---------------------------------------------------------------------- */
/* State                                                                   */
/* ---------------------------------------------------------------------- */

static harness_config cfg = HARNESS_CONFIG_DEFAULT;
static const struct vj_debug_iface *dbg;
/* How much of *dbg the core built: dbg->size, or less under the test knob
 * VJAGENT_TEST_OLD_IFACE=1, which makes the session treat the core as one
 * that predates the appended members (vjagent_test.sh checks that such a
 * core still halts, steps and refuses `watch` cleanly). */
static unsigned dbg_size;

/* Members appended after frame_number (vj_debug_iface.h): a core built
 * before one of them hands over a shorter struct, so read the member only
 * when the producer's size covers it. */
#define IFACE_HAS(member) \
    (dbg && dbg_size >= offsetof(struct vj_debug_iface, member) + sizeof(dbg->member) \
     && dbg->member)
/* Everything up to and including frame_number: what every core has. */
#define IFACE_BASE_SIZE offsetof(struct vj_debug_iface, halt_reason)

static FILE *proto;                    /* the protocol stream (the original stdout) */
static unsigned budget = DEFAULT_BUDGET;
static unsigned poke_flags = 0;
static int quit_requested = 0;

/* The last presented frame, for `shot` and fb_hash. */
static uint32_t *fb_pix;               /* 0x00RRGGBB, fb_w * fb_h */
static unsigned fb_w, fb_h;
static uint64_t fb_hash;
static int fb_have = 0;

/* `pad`: held buttons per port (bit N = RETRO_DEVICE_ID_JOYPAD id N), held
 * through frame pad_until (0 = until changed). */
static uint32_t pad_mask[2];
static unsigned pad_until[2];

/* Breakpoints this session set (the core keeps its own table too). */
static struct { int cpu; unsigned addr; } ubp[MAX_USER_BP];
static int n_ubp = 0;

/* retro_init ran (its VJ_ENV_HELLO arrived): a failed start must deinit. */
static int core_inited = 0;

static int watch_on = 0;
static unsigned watch_addr, watch_len, watch_kind;

/* A one-shot halt (halt_next or a step) is armed in the core for this
 * target and no plan is waiting for it any more: when it fires, it is
 * resumed silently. */
static int stale_oneshot[VJ_DBG_NUM_TARGETS];

/* The halt in progress (inside the pump), else halted == 0. */
static int halted = 0;
static int halt_target = -1;
static int halt_reason = VJ_DBG_STOP_NONE;
static unsigned halt_pc;

/* What the running machine is doing for the last resuming command. */
enum { P_RUN, P_CONTINUE, P_STEP, P_UNTIL };
static struct
{
    int active;
    int kind;
    unsigned frames_budget;   /* frame ends allowed before the plan gives up */
    unsigned frames_run;      /* frame ends since the plan started */
    int cpu;                  /* step / until */
    unsigned addr;            /* until */
    unsigned steps_total, steps_done;
    int waiting_user;         /* step: halt_next armed, waiting for it */
    int temp_bp;              /* until: a breakpoint this plan set and must clear */
} plan;

/* ---------------------------------------------------------------------- */
/* JSON output                                                             */
/* ---------------------------------------------------------------------- */

static char *jb;
static size_t jb_len, jb_cap;

static void jb_reset(void) { jb_len = 0; if (jb) jb[0] = '\0'; }

static void jb_grow(size_t need)
{
    if (jb_len + need + 1 <= jb_cap)
        return;
    while (jb_len + need + 1 > jb_cap)
        jb_cap = jb_cap ? jb_cap * 2 : 4096;
    jb = (char *)realloc(jb, jb_cap);
    if (!jb)
    {
        fprintf(stderr, "vjagent: out of memory\n");
        exit(1);
    }
}

static void jb_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    jb_grow((size_t)n);
    va_start(ap, fmt);
    vsnprintf(jb + jb_len, jb_cap - jb_len, fmt, ap);
    va_end(ap);
    jb_len += (size_t)n;
}

/* Length of the well-formed UTF-8 sequence at s (s[0] >= 0x80), else 0:
 * no overlong forms, surrogates or code points past U+10FFFF (RFC 3629). */
static int utf8_seq_len(const unsigned char *s)
{
    unsigned c = s[0], cp;
    int n, i;

    if (c >= 0xC2 && c <= 0xDF)
    {
        n = 2;
        cp = c & 0x1Fu;
    }
    else if (c >= 0xE0 && c <= 0xEF)
    {
        n = 3;
        cp = c & 0x0Fu;
    }
    else if (c >= 0xF0 && c <= 0xF4)
    {
        n = 4;
        cp = c & 0x07u;
    }
    else
        return 0;
    for (i = 1; i < n; i++)
    {
        if ((s[i] & 0xC0u) != 0x80u)   /* also stops at the terminating NUL */
            return 0;
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    if ((n == 3 && cp < 0x800u) || (n == 4 && (cp < 0x10000u || cp > 0x10FFFFu))
        || (cp >= 0xD800u && cp <= 0xDFFFu))
        return 0;
    return n;
}

/* A JSON string.  Valid UTF-8 passes through; any other byte (a file name
 * is just bytes) becomes U+FFFD, so the reply stays valid JSON. */
static void jb_str(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    jb_printf("\"");
    while (p && *p)
    {
        unsigned char c = *p;
        int n;

        if (c == '"' || c == '\\')
            jb_printf("\\%c", c);
        else if (c < 0x20 || c == 0x7F)
            jb_printf("\\u%04x", c);
        else if (c < 0x80)
            jb_printf("%c", c);
        else if ((n = utf8_seq_len(p)) > 0)
        {
            jb_printf("%.*s", n, (const char *)p);
            p += n;
            continue;
        }
        else
            jb_printf("\\ufffd");
        p++;
    }
    jb_printf("\"");
}

/* "key": */
static void jb_key(const char *k) { jb_printf(",\"%s\":", k); }

static void jb_hex(const char *k, unsigned v, int digits)
{
    jb_key(k);
    jb_printf("\"%0*X\"", digits, v);
}

/* Starts {"ok":true,"cmd":"..."; the caller adds members and calls emit(). */
static void begin_ok(const char *cmd)
{
    jb_reset();
    jb_printf("{\"ok\":true,\"cmd\":");
    jb_str(cmd);
}

static void emit(void)
{
    jb_printf("}");
    fputs(jb, proto);
    fputc('\n', proto);
    fflush(proto);
}

static void emit_error(const char *cmd, const char *fmt, ...)
{
    char msg[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    jb_reset();
    jb_printf("{\"ok\":false");
    if (cmd)
    {
        jb_printf(",\"cmd\":");
        jb_str(cmd);
    }
    jb_printf(",\"error\":");
    jb_str(msg);
    emit();
}

/* ---------------------------------------------------------------------- */
/* Parsing                                                                 */
/* ---------------------------------------------------------------------- */

static const char *const cpu_names[VJ_DBG_NUM_TARGETS] = { "m68k", "gpu", "dsp" };

static int parse_cpu(const char *s)
{
    if (!strcmp(s, "m68k") || !strcmp(s, "68k") || !strcmp(s, "68000")
        || !strcmp(s, "cpu"))
        return VJ_DBG_TARGET_M68K;
    if (!strcmp(s, "gpu"))
        return VJ_DBG_TARGET_GPU;
    if (!strcmp(s, "dsp"))
        return VJ_DBG_TARGET_DSP;
    return -1;
}

/* Hex, optional "$" or "0x", 1-8 digits. */
static int parse_hex(const char *s, unsigned *out)
{
    unsigned v = 0;
    int n = 0;

    if (*s == '$')
        s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    for (; *s; s++, n++)
    {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else return 0;
        if (n >= 8)
            return 0;
        v = (v << 4) | (unsigned)d;
    }
    if (n == 0)
        return 0;
    *out = v;
    return 1;
}

static int parse_addr(const char *s, unsigned *out)
{
    return parse_hex(s, out) && *out <= BUS_ADDR_MASK;
}

/* Whole decimal number in [lo, hi]. */
static int parse_dec(const char *s, unsigned lo, unsigned hi, unsigned *out)
{
    unsigned long v = 0;
    size_t k, len = strlen(s);

    if (len == 0 || len > 9)
        return 0;
    for (k = 0; k < len; k++)
    {
        if (s[k] < '0' || s[k] > '9')
            return 0;
        v = v * 10 + (unsigned long)(s[k] - '0');
    }
    if (v < lo || v > hi)
        return 0;
    *out = (unsigned)v;
    return 1;
}

/* Same button names as the harness's --press (test/harness/harness.c). */
static const struct { const char *name; unsigned id; } button_map[] =
{
    { "up",     RETRO_DEVICE_ID_JOYPAD_UP },
    { "down",   RETRO_DEVICE_ID_JOYPAD_DOWN },
    { "left",   RETRO_DEVICE_ID_JOYPAD_LEFT },
    { "right",  RETRO_DEVICE_ID_JOYPAD_RIGHT },
    { "a",      RETRO_DEVICE_ID_JOYPAD_A },
    { "b",      RETRO_DEVICE_ID_JOYPAD_B },
    { "c",      RETRO_DEVICE_ID_JOYPAD_Y },
    { "pause",  RETRO_DEVICE_ID_JOYPAD_SELECT },
    { "option", RETRO_DEVICE_ID_JOYPAD_START },
    { "0",      RETRO_DEVICE_ID_JOYPAD_X },
    { "1",      RETRO_DEVICE_ID_JOYPAD_L },
    { "2",      RETRO_DEVICE_ID_JOYPAD_R },
    { "3",      RETRO_DEVICE_ID_JOYPAD_L2 },
    { "4",      RETRO_DEVICE_ID_JOYPAD_R2 },
    { "5",      RETRO_DEVICE_ID_JOYPAD_L3 },
    { "6",      RETRO_DEVICE_ID_JOYPAD_R3 },
};
#define N_BUTTONS (sizeof(button_map) / sizeof(button_map[0]))

/* FRAME:BUTTON[:HOLD] with whole numbers and a button the harness knows
 * (vjbench's check: the harness itself reads the numbers with atoi). */
static int press_ok(const char *spec)
{
    char buf[64];
    char *btn, *hold;
    unsigned v;
    size_t i;

    if (strlen(spec) >= sizeof(buf))
        return 0;
    strcpy(buf, spec);
    btn = strchr(buf, ':');
    if (!btn)
        return 0;
    *btn++ = '\0';
    if (!parse_dec(buf, 0, MAX_COUNT, &v))
        return 0;
    hold = strchr(btn, ':');
    if (hold)
    {
        *hold++ = '\0';
        if (!parse_dec(hold, 1, MAX_COUNT, &v))
            return 0;
    }
    for (i = 0; i < N_BUTTONS; i++)
        if (!strcmp(btn, button_map[i].name))
            return 1;
    /* The harness also takes a raw retropad id written with two or more
     * digits ("10" = L2 ... "15" = R3; single digits are the numpad names
     * above).  Only the joypad's 16 ids can be pressed. */
    return strlen(btn) >= 2 && parse_dec(btn, 0, RETRO_DEVICE_ID_JOYPAD_R3, &v);
}

/* ---------------------------------------------------------------------- */
/* Frontend callbacks                                                      */
/* ---------------------------------------------------------------------- */

static bool env_hook(unsigned cmd, void *data)
{
    if (cmd == VJ_ENV_HELLO)
    {
        struct vj_env_hello *h = (struct vj_env_hello *)data;
        core_inited = 1;
        if (!h || h->abi != VJ_FRONTEND_EXT_ABI)
            return false;
        h->caps_out = VJ_CAP_EVENTS | VJ_CAP_DEBUG;
        return true;
    }
    if (cmd == VJ_ENV_SET_DEBUG_IFACE)
    {
        const struct vj_debug_iface *f = (const struct vj_debug_iface *)data;
        if (f && f->version == VJ_DEBUG_IFACE_VERSION && f->size >= IFACE_BASE_SIZE)
        {
            const char *old = getenv("VJAGENT_TEST_OLD_IFACE");
            dbg = f;
            dbg_size = (old && !strcmp(old, "1")) ? (unsigned)IFACE_BASE_SIZE : f->size;
        }
        return dbg != NULL;
    }
    if (cmd == VJ_ENV_EVENT)
    {
        const struct vj_event *e = (const struct vj_event *)data;
        if (e && e->type == VJ_EVT_CRASH_WATCHDOG)
            fprintf(stderr, "vjagent: crash watchdog: %s at frame %u\n",
                    e->s ? e->s : "?", e->a);
        return true;
    }
    return false;
}

/* FNV-1a over the visible pixels, seeded with the size: vjbench's hash. */
static void on_video(void *userdata, const void *data, unsigned width,
                     unsigned height, size_t pitch)
{
    uint64_t h = 1469598103934665603ULL;
    unsigned x, y;

    (void)userdata;
    if (!data)
        return;   /* duped frame: the previous picture stays */
    if (width != fb_w || height != fb_h || !fb_pix)
    {
        uint32_t *p = (uint32_t *)realloc(fb_pix, (size_t)width * height * 4 + 4);
        if (!p)
            return;
        fb_pix = p;
        fb_w = width;
        fb_h = height;
    }
    h = (h ^ width) * 1099511628211ULL;
    h = (h ^ height) * 1099511628211ULL;
    for (y = 0; y < height; y++)
    {
        const uint8_t *row = (const uint8_t *)data + (size_t)y * pitch;
        for (x = 0; x < width; x++)
        {
            uint32_t px;
            memcpy(&px, row + (size_t)x * 4, 4);
            px &= 0x00FFFFFFu;
            fb_pix[(size_t)y * width + x] = px;
            h = (h ^ px) * 1099511628211ULL;
        }
    }
    fb_hash = h;
    fb_have = 1;
}

static int16_t on_input(void *userdata, unsigned port, unsigned device,
                        unsigned index, unsigned id)
{
    unsigned e;

    (void)userdata;
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD || id >= 16)
        return 0;
    if (port < 2 && (pad_mask[port] & (1u << id))
        && (pad_until[port] == 0 || cfg.current_frame <= pad_until[port]))
        return 1;
    /* --press, exactly as the harness answers it. */
    for (e = 0; e < cfg.num_input_events; e++)
    {
        const harness_input_event *ev = &cfg.input_events[e];
        if (ev->port == port && ev->button == id
            && cfg.current_frame >= ev->first_frame
            && cfg.current_frame <= ev->last_frame)
            return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------------- */
/* Helpers over the debug interface                                        */
/* ---------------------------------------------------------------------- */

static const char *reason_name(int r)
{
    switch (r)
    {
    case VJ_DBG_STOP_BREAKPOINT: return "breakpoint";
    case VJ_DBG_STOP_STEP:       return "step";
    case VJ_DBG_STOP_USER:       return "user";
    case VJ_DBG_STOP_WATCHPOINT: return "watchpoint";
    default:                     return "none";
    }
}

static unsigned frame_now(void)
{
    return dbg && dbg->frame_number ? dbg->frame_number() : cfg.current_frame;
}

static unsigned cpu_pc(int cpu)
{
    struct vj_debug_regs r;

    if (!dbg->get_regs(cpu, &r))
        return 0;
    return cpu == VJ_DBG_TARGET_M68K ? (r.pc & BUS_ADDR_MASK) : (r.risc_pc & BUS_ADDR_MASK);
}

static int risc_running(int cpu)
{
    struct vj_debug_regs r;
    return dbg->get_regs(cpu, &r) && (r.ctrl & 1u);
}

/* Reads n bytes; bytes outside $000000-$FFFFFF read as 0.  Returns 1 if the
 * core read the whole in-range part. */
static int peek_clipped(unsigned addr, unsigned char *dst, unsigned n)
{
    unsigned avail;

    memset(dst, 0, n);
    if (addr > BUS_ADDR_MASK)
        return 0;
    avail = BUS_ADDR_MASK + 1u - addr;
    if (n > avail)
        n = avail;
    return dbg->peek(addr, dst, n) == (int)n;
}

/* Reads n instruction bytes the way a processor fetches them: the 24-bit
 * bus wraps, so bytes past $FFFFFF come from $000000 on.  For `dis` only;
 * `mem` refuses a range that leaves the bus instead.  Returns 1 if the
 * core read every byte. */
static int peek_wrapped(unsigned addr, unsigned char *dst, unsigned n)
{
    unsigned first;
    int ok;

    addr &= BUS_ADDR_MASK;
    first = BUS_ADDR_MASK + 1u - addr;
    if (first >= n)
        return dbg->peek(addr, dst, n) == (int)n;
    ok = dbg->peek(addr, dst, first) == (int)first;
    if (dbg->peek(0, dst + first, n - first) != (int)(n - first))
    {
        memset(dst + first, 0, n - first);
        ok = 0;
    }
    return ok;
}

static unsigned peek16(unsigned addr)
{
    unsigned char b[2];
    peek_clipped(addr, b, 2);
    return ((unsigned)b[0] << 8) | b[1];
}

static int ubp_find(int cpu, unsigned addr)
{
    int i;
    for (i = 0; i < n_ubp; i++)
        if (ubp[i].cpu == cpu && ubp[i].addr == addr)
            return i;
    return -1;
}

static void jb_breakpoints(void)
{
    int i;

    jb_key("breakpoints");
    jb_printf("[");
    for (i = 0; i < n_ubp; i++)
        jb_printf("%s{\"cpu\":\"%s\",\"addr\":\"%06X\"}", i ? "," : "",
                  cpu_names[ubp[i].cpu], ubp[i].addr);
    jb_printf("]");
}

static void jb_watch(void)
{
    jb_key("watch");
    if (!watch_on)
        jb_printf("null");
    else
        jb_printf("{\"addr\":\"%06X\",\"len\":%u,\"kind\":\"%s\"}", watch_addr,
                  watch_len, watch_kind == 3u ? "rw" : (watch_kind == 1u ? "w" : "r"));
}

/* Where the machine is: frame, halt, PCs. */
static void jb_where(void)
{
    jb_printf(",\"frame\":%u,\"halted\":%s", frame_now(), halted ? "true" : "false");
    jb_key("target");
    if (halted)
        jb_str(cpu_names[halt_target]);
    else
        jb_printf("null");
    jb_key("reason");
    if (halted)
        jb_str(reason_name(halt_reason));
    else
        jb_printf("null");
    if (halted && halt_reason == VJ_DBG_STOP_WATCHPOINT)
        jb_hex("watch_addr", halt_pc, 6);
    jb_printf(",\"pc\":{\"m68k\":\"%06X\",\"gpu\":\"%06X\",\"dsp\":\"%06X\"}",
              cpu_pc(VJ_DBG_TARGET_M68K), cpu_pc(VJ_DBG_TARGET_GPU),
              cpu_pc(VJ_DBG_TARGET_DSP));
    jb_printf(",\"running\":{\"gpu\":%s,\"dsp\":%s}",
              risc_running(VJ_DBG_TARGET_GPU) ? "true" : "false",
              risc_running(VJ_DBG_TARGET_DSP) ? "true" : "false");
    jb_key("fb_hash");
    if (fb_have)
        jb_printf("\"%016llx\"", (unsigned long long)fb_hash);
    else
        jb_printf("null");
}

/* ---------------------------------------------------------------------- */
/* Plans: what the machine runs for a resuming command                     */
/* ---------------------------------------------------------------------- */

static const char *plan_cmd(int kind)
{
    switch (kind)
    {
    case P_RUN:      return "run";
    case P_CONTINUE: return "continue";
    case P_STEP:     return "step";
    default:         return "until";
    }
}

static void plan_start(int kind, unsigned frames)
{
    memset(&plan, 0, sizeof(plan));
    plan.active = 1;
    plan.kind = kind;
    plan.frames_budget = frames;
    plan.cpu = -1;
}

/* Ends the plan and answers its command.  `stop`: why it ended. */
static void plan_finish(const char *stop)
{
    int k = plan.kind;

    if (plan.kind == P_STEP && (plan.waiting_user
                                || plan.steps_done < plan.steps_total))
        stale_oneshot[plan.cpu] = 1;   /* armed in the core, nobody waits for it */
    if (plan.temp_bp)
        dbg->break_clear(plan.cpu, plan.addr);
    plan.active = 0;

    begin_ok(plan_cmd(k));
    jb_key("stop");
    jb_str(stop);
    jb_printf(",\"frames_run\":%u", plan.frames_run);
    if (k == P_STEP)
        jb_printf(",\"cpu\":\"%s\",\"steps\":%u", cpu_names[plan.cpu], plan.steps_done);
    if (k == P_UNTIL)
    {
        jb_printf(",\"cpu\":\"%s\"", cpu_names[plan.cpu]);
        jb_hex("addr", plan.addr, 6);
        jb_printf(",\"reached\":%s",
                  (halted && halt_target == plan.cpu && halt_pc == plan.addr
                   && halt_reason == VJ_DBG_STOP_BREAKPOINT) ? "true" : "false");
    }
    jb_where();
    emit();
}

/* ---------------------------------------------------------------------- */
/* Commands                                                                */
/* ---------------------------------------------------------------------- */

enum { ACT_STAY, ACT_CONTINUE, ACT_STEP, ACT_QUIT };

static int cmd_state(void)
{
    int p;

    begin_ok("state");
    jb_where();
    jb_breakpoints();
    jb_watch();
    /* What the next frame's input poll holds (on_input's deadline rule):
     * a timed hold whose last frame has run reads as released. */
    jb_printf(",\"pad\":[");
    for (p = 0; p < 2; p++)
        jb_printf("%s\"%04X\"", p ? "," : "",
                  (pad_until[p] == 0 || cfg.current_frame < pad_until[p]) ? pad_mask[p] : 0u);
    jb_printf("]");
    emit();
    return ACT_STAY;
}

static int cmd_break(int argc, char **argv)
{
    unsigned addr;
    int cpu;

    if (argc == 1)
    {
        begin_ok("break");
        jb_breakpoints();
        emit();
        return ACT_STAY;
    }
    if (!strcmp(argv[1], "clear"))
    {
        if (argc == 2)
        {
            int i;
            for (i = 0; i < n_ubp; i++)
                dbg->break_clear(ubp[i].cpu, ubp[i].addr);
            n_ubp = 0;
        }
        else if (argc == 4 && (cpu = parse_cpu(argv[2])) >= 0
                 && parse_addr(argv[3], &addr))
        {
            int i = ubp_find(cpu, addr);
            if (i < 0)
            {
                emit_error("break", "no breakpoint on %s at %06X", cpu_names[cpu], addr);
                return ACT_STAY;
            }
            /* An `until` in flight may share it: the core's entry is then
             * the until's own again, which clears it when it ends.  (Not
             * reachable today -- every halt ends the plan before a command
             * is read -- but a later change must not leak the entry.) */
            if (plan.active && plan.kind == P_UNTIL && plan.cpu == cpu
                && plan.addr == addr)
                plan.temp_bp = 1;
            else
                dbg->break_clear(cpu, addr);
            ubp[i] = ubp[--n_ubp];
        }
        else
        {
            emit_error("break", "usage: break clear [CPU ADDR]");
            return ACT_STAY;
        }
        begin_ok("break");
        jb_breakpoints();
        emit();
        return ACT_STAY;
    }
    if (argc != 3 || (cpu = parse_cpu(argv[1])) < 0 || !parse_addr(argv[2], &addr))
    {
        emit_error("break", "usage: break CPU ADDR | break clear [CPU ADDR]  (CPU m68k|gpu|dsp, ADDR hex)");
        return ACT_STAY;
    }
    if (cpu == VJ_DBG_TARGET_M68K && (addr & 1u))
    {
        emit_error("break", "68000 code is at even addresses");
        return ACT_STAY;
    }
    if (ubp_find(cpu, addr) < 0)
    {
        if (n_ubp >= MAX_USER_BP || !dbg->break_set(cpu, addr))
        {
            emit_error("break", "breakpoint table full");
            return ACT_STAY;
        }
        ubp[n_ubp].cpu = cpu;
        ubp[n_ubp].addr = addr;
        n_ubp++;
        if (plan.active && plan.kind == P_UNTIL && plan.cpu == cpu && plan.addr == addr)
            plan.temp_bp = 0;   /* now the user's: the until must not clear it */
    }
    begin_ok("break");
    jb_breakpoints();
    emit();
    return ACT_STAY;
}

static int cmd_regs(int argc, char **argv)
{
    struct vj_debug_regs r;
    int cpu, i;

    if (argc != 2 || (cpu = parse_cpu(argv[1])) < 0)
    {
        emit_error("regs", "usage: regs CPU  (m68k|gpu|dsp)");
        return ACT_STAY;
    }
    if (!dbg->get_regs(cpu, &r))
    {
        emit_error("regs", "the core refused to read the registers");
        return ACT_STAY;
    }
    begin_ok("regs");
    jb_printf(",\"cpu\":\"%s\"", cpu_names[cpu]);
    if (cpu == VJ_DBG_TARGET_M68K)
    {
        jb_hex("pc", r.pc & BUS_ADDR_MASK, 6);
        jb_hex("sr", r.sr & 0xFFFFu, 4);
        jb_printf(",\"d\":[");
        for (i = 0; i < 8; i++)
            jb_printf("%s\"%08X\"", i ? "," : "", r.d[i]);
        jb_printf("],\"a\":[");
        for (i = 0; i < 8; i++)
            jb_printf("%s\"%08X\"", i ? "," : "", r.a[i]);
        jb_printf("]");
        jb_hex("usp", r.usp, 8);
        jb_hex("ssp", r.ssp, 8);
        jb_printf(",\"ccr\":{\"t\":%u,\"s\":%u,\"ipl\":%u,\"x\":%u,\"n\":%u,"
                  "\"z\":%u,\"v\":%u,\"c\":%u}",
                  (r.sr >> 15) & 1u, (r.sr >> 13) & 1u, (r.sr >> 8) & 7u,
                  (r.sr >> 4) & 1u, (r.sr >> 3) & 1u, (r.sr >> 2) & 1u,
                  (r.sr >> 1) & 1u, r.sr & 1u);
    }
    else
    {
        const unsigned *cur = r.cur_bank ? r.bank1 : r.bank0;
        const unsigned *alt = r.cur_bank ? r.bank0 : r.bank1;

        jb_hex("pc", r.risc_pc & BUS_ADDR_MASK, 6);
        jb_hex("flags", r.flags, 8);
        jb_hex("ctrl", r.ctrl, 8);
        jb_printf(",\"bank\":%u,\"running\":%s", r.cur_bank, (r.ctrl & 1u) ? "true" : "false");
        jb_printf(",\"z\":%u,\"c\":%u,\"n\":%u,\"imask\":%u",
                  r.flags & 1u, (r.flags >> 1) & 1u, (r.flags >> 2) & 1u, (r.flags >> 3) & 1u);
        jb_printf(",\"r\":[");
        for (i = 0; i < 32; i++)
            jb_printf("%s\"%08X\"", i ? "," : "", cur[i]);
        jb_printf("],\"alt\":[");
        for (i = 0; i < 32; i++)
            jb_printf("%s\"%08X\"", i ? "," : "", alt[i]);
        jb_printf("]");
    }
    emit();
    return ACT_STAY;
}

/* The RISC disassembler prefixes "$ADDR: WORD [WORD...]" (src/debug/
 * gdbdisasm.h); the bytes go in their own member, so drop it (the app's
 * stripRiscPrefix, app/src/debug/cpu_view.cpp). */
static const char *strip_risc_prefix(const char *t, unsigned len)
{
    const char *colon, *p, *q;
    unsigned words;

    if (t[0] != '$' || !(colon = strchr(t, ':')) || colon - t < 2 || colon - t > 9)
        return t;
    for (p = t + 1; p < colon; p++)
        if (!isxdigit((unsigned char)*p))
            return t;
    p = colon + 1;
    for (words = 0; words < len / 2; words++)
    {
        int k;
        q = p;
        while (*q == ' ')
            q++;
        for (k = 0; k < 4 && isxdigit((unsigned char)q[k]); k++)
            ;
        if (k != 4 || (q[4] && q[4] != ' '))
            break;
        p = q + 4;
    }
    if (words == 0)
        return t;
    while (*p == ' ')
        p++;
    return p;
}

/* Collapses runs of spaces to one (the RISC listing pads its mnemonic). */
static void squeeze_spaces(char *s)
{
    char *start = s, *d = s;
    int sp = 0;

    for (; *s; s++)
    {
        if (*s == ' ')
        {
            if (!sp)
                *d++ = ' ';
            sp = 1;
            continue;
        }
        sp = 0;
        *d++ = *s;
    }
    while (d > start && d[-1] == ' ')
        d--;
    *d = '\0';
}

static int cmd_dis(int argc, char **argv)
{
    unsigned addr, n, i;
    int cpu;

    if (argc != 4 || (cpu = parse_cpu(argv[1])) < 0 || !parse_addr(argv[2], &addr)
        || !parse_dec(argv[3], 1, MAX_DIS_LINES, &n))
    {
        emit_error("dis", "usage: dis CPU ADDR N  (N 1-%u)", MAX_DIS_LINES);
        return ACT_STAY;
    }
    addr &= ~1u;
    begin_ok("dis");
    jb_printf(",\"cpu\":\"%s\",\"lines\":[", cpu_names[cpu]);
    for (i = 0; i < n; i++)
    {
        unsigned char bytes[16];
        char text[256], hex[64];
        const char *t = text;
        unsigned len = 2, k;

        text[0] = '\0';
        if (cpu == VJ_DBG_TARGET_M68K)
        {
            if (!peek_wrapped(addr, bytes, sizeof(bytes)))
                memset(bytes, 0, sizeof(bytes));
            len = vj_m68k_disasm(bytes, addr, text, (int)sizeof(text));
        }
        else
        {
            if (!dbg->disasm_risc(cpu, addr, text, (int)sizeof(text), &len))
            {
                strcpy(text, "??");
                len = 2;
            }
            t = strip_risc_prefix(text, len);
            if (t != text)
                memmove(text, t, strlen(t) + 1);
            t = text;
            squeeze_spaces(text);
            if (len > sizeof(bytes))
                len = 2;
            if (!peek_wrapped(addr, bytes, len))
                memset(bytes, 0, len);
        }
        if (len < 2 || len > 10)
            len = 2;
        for (k = 0; k < len; k++)
            sprintf(hex + k * 2, "%02X", bytes[k]);
        jb_printf("%s{\"addr\":\"%06X\",\"bytes\":\"%s\",\"text\":", i ? "," : "", addr, hex);
        jb_str(t);
        jb_printf("}");
        addr = (addr + len) & BUS_ADDR_MASK;
    }
    jb_printf("]");
    emit();
    return ACT_STAY;
}

static int cmd_mem(int argc, char **argv)
{
    unsigned addr, n, i;
    unsigned char *buf;
    int rc;

    if (argc != 3 || !parse_addr(argv[1], &addr) || !parse_dec(argv[2], 1, MAX_MEM_LEN, &n))
    {
        emit_error("mem", "usage: mem ADDR LEN  (LEN 1-%u)", MAX_MEM_LEN);
        return ACT_STAY;
    }
    if (n > BUS_ADDR_MASK + 1u - addr)
    {
        emit_error("mem", "range leaves $000000-$FFFFFF");
        return ACT_STAY;
    }
    buf = (unsigned char *)malloc(n);
    if (!buf)
    {
        emit_error("mem", "out of memory");
        return ACT_STAY;
    }
    rc = dbg->peek(addr, buf, n);
    if (rc != (int)n)
    {
        free(buf);
        emit_error("mem", "the core refused the read (%d)", rc);
        return ACT_STAY;
    }
    begin_ok("mem");
    jb_hex("addr", addr, 6);
    jb_printf(",\"len\":%u,\"hex\":\"", n);
    jb_grow((size_t)n * 2);
    for (i = 0; i < n; i++)
    {
        static const char hx[] = "0123456789ABCDEF";
        jb[jb_len++] = hx[buf[i] >> 4];
        jb[jb_len++] = hx[buf[i] & 15];
    }
    jb[jb_len] = '\0';
    jb_printf("\"");
    free(buf);
    emit();
    return ACT_STAY;
}

static int cmd_write(int argc, char **argv)
{
    unsigned addr, n, i;
    unsigned char *buf;
    size_t hl;
    int rc;

    if (argc != 3 || !parse_addr(argv[1], &addr))
    {
        emit_error("write", "usage: write ADDR HEXBYTES");
        return ACT_STAY;
    }
    hl = strlen(argv[2]);
    if (hl == 0 || (hl & 1u) || hl / 2 > MAX_MEM_LEN)
    {
        emit_error("write", "HEXBYTES: an even number of hex digits, at most %u bytes", MAX_MEM_LEN);
        return ACT_STAY;
    }
    n = (unsigned)(hl / 2);
    buf = (unsigned char *)malloc(n);
    if (!buf)
    {
        emit_error("write", "out of memory");
        return ACT_STAY;
    }
    for (i = 0; i < n; i++)
    {
        char two[3];
        unsigned v;
        two[0] = argv[2][i * 2];
        two[1] = argv[2][i * 2 + 1];
        two[2] = '\0';
        if (!isxdigit((unsigned char)two[0]) || !isxdigit((unsigned char)two[1])
            || !parse_hex(two, &v))
        {
            free(buf);
            emit_error("write", "HEXBYTES: not hex");
            return ACT_STAY;
        }
        buf[i] = (unsigned char)v;
    }
    rc = dbg->poke(addr, buf, n, poke_flags);
    free(buf);
    if (rc != (int)n)
    {
        const char *why;
        switch (rc)
        {
        case VJ_DBG_ERR_RANGE:
            why = "range: not inside one of the core's memory regions";
            break;
        case VJ_DBG_ERR_POLICY:
            why = (poke_flags & 1u)
                ? "policy: B_CMD/G_CTRL/D_CTRL/OLP/LTXD/RTXD need --poke-dangerous; BUTCH ($DFFF00-$DFFFFF) is never written"
                : "policy: register space needs --poke-regs";
            break;
        case VJ_DBG_ERR_READONLY:
            why = "read-only: cartridge and BIOS ROM are never written";
            break;
        case VJ_DBG_ERR_STATE:
            why = "no content loaded";
            break;
        default:
            why = "the core refused the write";
        }
        emit_error("write", "%s; nothing was written", why);
        return ACT_STAY;
    }
    begin_ok("write");
    jb_hex("addr", addr, 6);
    jb_printf(",\"len\":%u", n);
    emit();
    return ACT_STAY;
}

static int cmd_watch(int argc, char **argv)
{
    unsigned addr, len, kind;

    if (!IFACE_HAS(watch_set) || !IFACE_HAS(watch_clear))
    {
        emit_error("watch", "this core has no watchpoint in its debug interface");
        return ACT_STAY;
    }
    if (argc == 2 && !strcmp(argv[1], "clear"))
    {
        dbg->watch_clear();
        watch_on = 0;
    }
    else if (argc == 4 && parse_addr(argv[1], &addr)
             && parse_dec(argv[2], 1, BUS_ADDR_MASK + 1u - addr, &len)
             && (!strcmp(argv[3], "r") || !strcmp(argv[3], "w") || !strcmp(argv[3], "rw")))
    {
        kind = !strcmp(argv[3], "r") ? VJ_DBG_WATCH_READ
             : !strcmp(argv[3], "w") ? VJ_DBG_WATCH_WRITE
             : (VJ_DBG_WATCH_READ | VJ_DBG_WATCH_WRITE);
        if (!dbg->watch_set(addr, len, kind))
        {
            emit_error("watch", "the core refused the watchpoint (a gdb client may hold the slot)");
            return ACT_STAY;
        }
        watch_on = 1;
        watch_addr = addr;
        watch_len = len;
        watch_kind = kind;
    }
    else if (argc != 1)
    {
        emit_error("watch", "usage: watch ADDR LEN r|w|rw | watch clear");
        return ACT_STAY;
    }
    begin_ok("watch");
    jb_watch();
    emit();
    return ACT_STAY;
}

/* REG name -> vj_debug_iface register number; -1 if unknown. */
static int reg_number(int cpu, const char *name)
{
    unsigned n;
    struct vj_debug_regs r;

    if (cpu == VJ_DBG_TARGET_M68K)
    {
        if ((name[0] == 'd' || name[0] == 'a') && name[1] >= '0' && name[1] <= '7' && !name[2])
            return (name[0] == 'd' ? VJ_DBG_REG_68K_D0 : VJ_DBG_REG_68K_A0) + (name[1] - '0');
        if (!strcmp(name, "sp"))
            return VJ_DBG_REG_68K_A0 + 7;
        if (!strcmp(name, "pc"))  return VJ_DBG_REG_68K_PC;
        if (!strcmp(name, "sr"))  return VJ_DBG_REG_68K_SR;
        if (!strcmp(name, "usp")) return VJ_DBG_REG_68K_USP;
        if (!strcmp(name, "ssp")) return VJ_DBG_REG_68K_SSP;
        return -1;
    }
    if (!strcmp(name, "pc"))    return VJ_DBG_REG_RISC_PC;
    if (!strcmp(name, "flags")) return VJ_DBG_REG_RISC_FLAGS;
    if (name[0] == 'r' && parse_dec(name + 1, 0, 31, &n))
    {
        /* rN: the bank the processor is using now. */
        if (!dbg->get_regs(cpu, &r))
            return -1;
        return (int)(r.cur_bank ? VJ_DBG_REG_RISC_BANK1 : VJ_DBG_REG_RISC_BANK0) + (int)n;
    }
    if (name[0] == 'b' && (name[1] == '0' || name[1] == '1') && name[2] == 'r'
        && parse_dec(name + 3, 0, 31, &n))
        return (name[1] == '0' ? VJ_DBG_REG_RISC_BANK0 : VJ_DBG_REG_RISC_BANK1) + (int)n;
    return -1;
}

static int cmd_set(int argc, char **argv)
{
    unsigned v;
    int cpu, reg;
    char name[16];
    size_t k;

    if (argc != 4 || (cpu = parse_cpu(argv[1])) < 0 || strlen(argv[2]) >= sizeof(name)
        || !parse_hex(argv[3], &v))
    {
        emit_error("set", "usage: set CPU REG VALUE  (68K: d0-d7 a0-a7 sp pc sr usp ssp; "
                          "GPU/DSP: r0-r31 (active bank) b0r0-b1r31 pc flags; VALUE hex)");
        return ACT_STAY;
    }
    for (k = 0; argv[2][k]; k++)
        name[k] = (char)tolower((unsigned char)argv[2][k]);
    name[k] = '\0';
    reg = reg_number(cpu, name);
    if (reg < 0)
    {
        emit_error("set", "unknown %s register '%s'", cpu_names[cpu], argv[2]);
        return ACT_STAY;
    }
    if (!dbg->set_reg(cpu, reg, v))
    {
        emit_error("set", "the core refused the register write");
        return ACT_STAY;
    }
    begin_ok("set");
    jb_printf(",\"cpu\":\"%s\",\"reg\":", cpu_names[cpu]);
    jb_str(name);
    jb_hex("value", v, 8);
    emit();
    return ACT_STAY;
}

/* ---- shot ---------------------------------------------------------------- */

static uint32_t crc_table[256];

static uint32_t crc32_update(uint32_t c, const unsigned char *p, size_t n)
{
    size_t i;

    if (!crc_table[1])
    {
        uint32_t k, j, v;
        for (k = 0; k < 256; k++)
        {
            v = k;
            for (j = 0; j < 8; j++)
                v = (v & 1u) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            crc_table[k] = v;
        }
    }
    c ^= 0xFFFFFFFFu;
    for (i = 0; i < n; i++)
        c = crc_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void put32be(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static int png_chunk(FILE *f, const char *type, const unsigned char *data, size_t n)
{
    unsigned char hdr[8], crc[4];
    uint32_t c;

    put32be(hdr, (uint32_t)n);
    memcpy(hdr + 4, type, 4);
    c = crc32_update(0, hdr + 4, 4);
    c = crc32_update(c, data, n);
    put32be(crc, c);
    return fwrite(hdr, 1, 8, f) == 8 && (n == 0 || fwrite(data, 1, n, f) == n)
        && fwrite(crc, 1, 4, f) == 4;
}

/* RGB PNG, deflate "stored" blocks: no zlib needed, every viewer reads it. */
static int write_png(FILE *f)
{
    static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    unsigned char ihdr[13];
    size_t row = (size_t)fb_w * 3 + 1, raw_n = row * fb_h, blocks, z_n, i, o = 0;
    unsigned char *raw, *z;
    uint32_t a = 1, b = 0;
    unsigned x, y;
    int ok;

    raw = (unsigned char *)malloc(raw_n);
    blocks = (raw_n + 65534) / 65535;
    z_n = 2 + raw_n + blocks * 5 + 4;
    z = (unsigned char *)malloc(z_n);
    if (!raw || !z)
    {
        free(raw);
        free(z);
        return 0;
    }
    for (y = 0; y < fb_h; y++)
    {
        unsigned char *r = raw + y * row;
        r[0] = 0;
        for (x = 0; x < fb_w; x++)
        {
            uint32_t px = fb_pix[(size_t)y * fb_w + x];
            r[1 + x * 3] = (unsigned char)(px >> 16);
            r[2 + x * 3] = (unsigned char)(px >> 8);
            r[3 + x * 3] = (unsigned char)px;
        }
    }
    for (i = 0; i < raw_n; i++)
    {
        a = (a + raw[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    z[o++] = 0x78;
    z[o++] = 0x01;
    for (i = 0; i < raw_n; i += 65535)
    {
        size_t n = raw_n - i > 65535 ? 65535 : raw_n - i;
        z[o++] = (unsigned char)(i + n >= raw_n ? 1 : 0);
        z[o++] = (unsigned char)(n & 0xFF);
        z[o++] = (unsigned char)(n >> 8);
        z[o++] = (unsigned char)(~n & 0xFF);
        z[o++] = (unsigned char)((~n >> 8) & 0xFF);
        memcpy(z + o, raw + i, n);
        o += n;
    }
    put32be(z + o, (b << 16) | a);
    o += 4;
    put32be(ihdr, fb_w);
    put32be(ihdr + 4, fb_h);
    ihdr[8] = 8;    /* bit depth */
    ihdr[9] = 2;    /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;
    ok = fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13)
      && png_chunk(f, "IDAT", z, o) && png_chunk(f, "IEND", NULL, 0);
    free(raw);
    free(z);
    return ok;
}

static int write_ppm(FILE *f)
{
    unsigned x, y;

    fprintf(f, "P6\n%u %u\n255\n", fb_w, fb_h);
    for (y = 0; y < fb_h; y++)
        for (x = 0; x < fb_w; x++)
        {
            uint32_t px = fb_pix[(size_t)y * fb_w + x];
            fputc((int)((px >> 16) & 0xFF), f);
            fputc((int)((px >> 8) & 0xFF), f);
            fputc((int)(px & 0xFF), f);
        }
    return !ferror(f);
}

static int cmd_shot(int argc, char **argv)
{
    const char *path, *dot;
    int png, ok;
    FILE *f;

    if (argc != 2)
    {
        emit_error("shot", "usage: shot FILE  (.png, else PPM)");
        return ACT_STAY;
    }
    if (!fb_have)
    {
        emit_error("shot", "no frame has been presented yet (run a frame first)");
        return ACT_STAY;
    }
    path = argv[1];
    dot = strrchr(path, '.');
    png = dot && (!strcmp(dot, ".png") || !strcmp(dot, ".PNG"));
    f = fopen(path, "wb");
    if (!f)
    {
        emit_error("shot", "cannot write '%s': %s", path, strerror(errno));
        return ACT_STAY;
    }
    ok = png ? write_png(f) : write_ppm(f);
    if (fclose(f) != 0)
        ok = 0;
    if (!ok)
    {
        emit_error("shot", "error writing '%s'", path);
        return ACT_STAY;
    }
    begin_ok("shot");
    jb_key("file");
    jb_str(path);
    jb_printf(",\"format\":\"%s\",\"width\":%u,\"height\":%u,\"fb_hash\":\"%016llx\"",
              png ? "png" : "ppm", fb_w, fb_h, (unsigned long long)fb_hash);
    emit();
    return ACT_STAY;
}

static int cmd_pad(int argc, char **argv)
{
    unsigned port, frames = 0, mask = 0;
    char buf[256], *tok, *save = NULL;
    size_t i;

    if ((argc != 3 && argc != 4) || !parse_dec(argv[1], 0, 1, &port)
        || strlen(argv[2]) >= sizeof(buf)
        || (argc == 4 && !parse_dec(argv[3], 1, MAX_COUNT, &frames)))
    {
        emit_error("pad", "usage: pad PORT BUTTONS [FRAMES]  (PORT 0|1; BUTTONS like a+b+up, or none)");
        return ACT_STAY;
    }
    strcpy(buf, argv[2]);
    if (strcmp(buf, "none"))
    {
        for (tok = strtok_r(buf, "+,", &save); tok; tok = strtok_r(NULL, "+,", &save))
        {
            for (i = 0; i < N_BUTTONS; i++)
                if (!strcmp(tok, button_map[i].name))
                    break;
            if (i == N_BUTTONS)
            {
                emit_error("pad", "unknown button '%s' (up down left right a b c pause option 0-6)", tok);
                return ACT_STAY;
            }
            mask |= 1u << button_map[i].id;
        }
    }
    pad_mask[port] = mask;
    /* One rule, halted or not: the hold covers the frames that START from
     * now on, frame current_frame + 1 through current_frame + FRAMES.
     * Between frames current_frame is the last frame run; halted, it is
     * the frame in progress, which polled its input in retro_run() before
     * any processor ran (libretro.c update_input) and so never sees the
     * change.  Either way a FRAMES hold is exactly FRAMES polls. */
    pad_until[port] = frames ? cfg.current_frame + frames : 0;
    begin_ok("pad");
    jb_printf(",\"port\":%u,\"buttons\":[", port);
    {
        int first = 1;
        for (i = 0; i < N_BUTTONS; i++)
            if (mask & (1u << button_map[i].id))
            {
                jb_printf("%s\"%s\"", first ? "" : ",", button_map[i].name);
                first = 0;
            }
    }
    jb_printf("]");
    if (frames)
        jb_printf(",\"frames\":%u,\"from_frame\":%u,\"through_frame\":%u",
                  frames, cfg.current_frame + 1u, pad_until[port]);
    else
        jb_printf(",\"frames\":null");
    emit();
    return ACT_STAY;
}

/* ---- hw ------------------------------------------------------------------ */

static void jb_risc_hw(int cpu)
{
    struct vj_debug_regs r;

    if (!dbg->get_regs(cpu, &r))
    {
        jb_printf("null");
        return;
    }
    jb_printf("{\"pc\":\"%06X\",\"ctrl\":\"%08X\",\"flags\":\"%08X\","
              "\"go\":%u,\"single_step\":%u,\"int_latches\":\"%02X\",\"bus_hog\":%u,"
              "\"version\":%u,\"imask\":%u,\"int_enable\":\"%02X\",\"regpage\":%u,"
              "\"dmaen\":%u,\"bank\":%u}",
              r.risc_pc & BUS_ADDR_MASK, r.ctrl, r.flags,
              r.ctrl & 1u, (r.ctrl >> 3) & 1u,
              /* The DSP's interrupt 5 latches in D_CTRL bit 16 (INT_LAT5),
               * apart from 0-4 in bits 6-10; folded in as bit 5, the same
               * way int_enable folds D_FLAGS bit 16. */
              cpu == VJ_DBG_TARGET_DSP
                  ? (((r.ctrl >> 6) & 0x1Fu) | (((r.ctrl >> 16) & 1u) << 5))
                  : ((r.ctrl >> 6) & 0x1Fu),
              (r.ctrl >> 11) & 1u,
              (r.ctrl >> 12) & 0xFu, (r.flags >> 3) & 1u,
              cpu == VJ_DBG_TARGET_DSP
                  ? (((r.flags >> 4) & 0x1Fu) | (((r.flags >> 16) & 1u) << 5))
                  : ((r.flags >> 4) & 0x1Fu),
              (r.flags >> 14) & 1u, (r.flags >> 15) & 1u, r.cur_bank);
}

/* Only registers the 68000 can read back, through peek (the side-effect
 * free byte path).  Write-only TOM registers (VMODE, VP, VI, BG ...) read
 * as MEMCON1 there, as on the console, so they are not listed; the blitter
 * comes from the core's blit log, which keeps what each launch was given. */
static int cmd_hw(void)
{
    unsigned hc = peek16(0xF00004), vc = peek16(0xF00006), head;
    struct vj_debug_blit bl;

    begin_ok("hw");
    /* TOM (docs/jtrm-register-map.md) */
    jb_printf(",\"tom\":{\"memcon1\":\"%04X\",\"memcon2\":\"%04X\","
              "\"hc\":%u,\"hc_half\":%u,\"vc\":%u,\"field\":%u,\"olp\":\"%06X\","
              "\"int1_enable\":\"%02X\",\"pit_readback\":[%u,%u]}",
              peek16(0xF00000), peek16(0xF00002), hc & 0x3FFu, (hc >> 10) & 1u,
              vc & 0x7FFu, (vc >> 11) & 1u,
              ((peek16(0xF00022) << 16) | peek16(0xF00020)) & BUS_ADDR_MASK,
              peek16(0xF000E0) & 0x1Fu, peek16(0xF00050), peek16(0xF00052));
    jb_printf(",\"gpu\":");
    jb_risc_hw(VJ_DBG_TARGET_GPU);
    jb_printf(",\"dsp\":");
    jb_risc_hw(VJ_DBG_TARGET_DSP);
    /* Blitter (docs/jtrm-blitter.md): the newest launch in the blit log. */
    head = dbg->blit_log_head ? dbg->blit_log_head() : 0;
    jb_printf(",\"blitter\":{\"launches\":%u,\"last\":", head);
    if (head && dbg->blit_log_get(head - 1, &bl))
        jb_printf("{\"seq\":%u,\"frame\":%u,\"cmd\":\"%08X\","
                  "\"srcen\":%u,\"dsten\":%u,\"dsta2\":%u,\"patdsel\":%u,\"gourd\":%u,"
                  "\"lfu\":%u,\"inner\":%u,\"outer\":%u,"
                  "\"a1_base\":\"%06X\",\"a1_flags\":\"%08X\",\"a1_bpp\":%u,\"a1_pixel\":\"%08X\","
                  "\"a2_base\":\"%06X\",\"a2_flags\":\"%08X\",\"a2_bpp\":%u,\"a2_pixel\":\"%08X\","
                  "\"engine\":\"%s\"}",
                  bl.seq, bl.frame, bl.cmd, bl.cmd & 1u, (bl.cmd >> 3) & 1u, (bl.cmd >> 11) & 1u,
                  (bl.cmd >> 16) & 1u, (bl.cmd >> 12) & 1u, (bl.cmd >> 21) & 0xFu,
                  (bl.count & 0xFFFFu) ? (bl.count & 0xFFFFu) : 65536u,
                  (bl.count >> 16) ? (bl.count >> 16) : 65536u,
                  bl.a1_base & BUS_ADDR_MASK, bl.a1_flags, 1u << ((bl.a1_flags >> 3) & 7u), bl.a1_pixel,
                  bl.a2_base & BUS_ADDR_MASK, bl.a2_flags, 1u << ((bl.a2_flags >> 3) & 7u), bl.a2_pixel,
                  bl.engine ? "accurate" : "fast");
    else
        jb_printf("null");
    jb_printf("}");
    /* JERRY: the interrupt control register (plain register file). */
    jb_printf(",\"jerry\":{\"jint\":\"%04X\"}", peek16(0xF10020));
    emit();
    return ACT_STAY;
}

/* ---- advise -------------------------------------------------------------- */

static const char *const bus_cat_names[VJ_DBG_BUS_CATS] =
{
    "m68k_wait_rom", "m68k_wait_dram", "m68k_wait_io", "gpu_bus", "dsp_bus",
    "op_hold", "refresh_hold", "risc_hold", "blit_hold", "blit_gpu_wait",
    "m68k_stalled"
};
enum { B_WAIT_ROM, B_WAIT_DRAM, B_WAIT_IO, B_GPU_BUS, B_DSP_BUS, B_OP_HOLD,
       B_REFRESH_HOLD, B_RISC_HOLD, B_BLIT_HOLD, B_BLIT_GPU_WAIT, B_STALLED };

/* TODO(#1308): the bus adviser.  It gets the last closed frame and appends
 * its findings to the open "advice" array as JSON objects, e.g.
 *   {"id":"op_heavy","severity":"warn","text":"..."}
 * (comma-separate them).  Until #1308 lands it says nothing, and `advise`
 * answers with "advice":[] and "adviser":"none". */
static const char *advise_hook(const struct vj_debug_bus_frame *bf)
{
    (void)bf;
    return "none";   /* the adviser's name, reported as "adviser" */
}

static double pct_of(unsigned x100, unsigned frame_clks)
{
    return frame_clks ? (double)x100 / (double)frame_clks : 0.0;   /* x100 / 100 * 100 */
}

static int cmd_advise(void)
{
    struct vj_debug_bus_frame bf;
    static const int holders[4] = { B_OP_HOLD, B_REFRESH_HOLD, B_RISC_HOLD, B_BLIT_HOLD };
    static const char *const holder_names[4] = { "op", "refresh", "risc", "blitter" };
    const char *adviser;
    unsigned best = 0;
    int c, top = -1;

    if (!IFACE_HAS(bus_last))
    {
        emit_error("advise", "this core has no bus_last in its debug interface");
        return ACT_STAY;
    }
    if (!dbg->bus_last(&bf))
    {
        emit_error("advise", "no bus profile yet (run a frame first; the profiler is on in this tool)");
        return ACT_STAY;
    }
    begin_ok("advise");
    jb_printf(",\"profile_frame\":%u,\"frame_clks\":%u,\"clks\":{", bf.frame, bf.frame_clks);
    for (c = 0; c < VJ_DBG_BUS_CATS; c++)
        jb_printf("%s\"%s\":%.0f", c ? "," : "", bus_cat_names[c], (double)bf.x100[c] / 100.0);
    jb_printf("},\"count\":{");
    for (c = 0; c < VJ_DBG_BUS_CATS; c++)
        jb_printf("%s\"%s\":%u", c ? "," : "", bus_cat_names[c], bf.count[c]);
    jb_printf("},\"share_pct\":{\"op\":%.3f,\"blitter\":%.3f,\"gpu\":%.3f,\"dsp\":%.3f,"
              "\"refresh\":%.3f,\"m68k_wait\":%.3f},\"m68k_stalled_pct\":%.3f",
              pct_of(bf.x100[B_OP_HOLD], bf.frame_clks),
              pct_of(bf.x100[B_BLIT_HOLD], bf.frame_clks),
              pct_of(bf.x100[B_GPU_BUS], bf.frame_clks),
              pct_of(bf.x100[B_DSP_BUS], bf.frame_clks),
              pct_of(bf.x100[B_REFRESH_HOLD], bf.frame_clks),
              pct_of(bf.x100[B_WAIT_ROM] + bf.x100[B_WAIT_DRAM] + bf.x100[B_WAIT_IO],
                     bf.frame_clks),
              pct_of(bf.x100[B_STALLED], bf.frame_clks));
    for (c = 0; c < 4; c++)
        if (bf.x100[holders[c]] > best)
        {
            best = bf.x100[holders[c]];
            top = c;
        }
    jb_key("top_holder");
    if (top >= 0)
        jb_str(holder_names[top]);
    else
        jb_printf("null");
    jb_printf(",\"worst_line\":%u,\"worst_line_clks\":%u,\"advice\":[",
              bf.worst_line, bf.worst_line_clks);
    adviser = advise_hook(&bf);
    jb_printf("],\"adviser\":");
    jb_str(adviser);
    jb_printf(",\"frame\":%u", frame_now());
    emit();
    return ACT_STAY;
}

/* ---- resuming commands ----------------------------------------------------- */

static int cmd_run(int argc, char **argv, int is_continue)
{
    unsigned n = budget;

    if (is_continue)
    {
        if (argc > 2 || (argc == 2 && !parse_dec(argv[1], 1, MAX_COUNT, &n)))
        {
            emit_error("continue", "usage: continue [FRAMES]  (default budget %u)", budget);
            return ACT_STAY;
        }
    }
    else if (argc != 2 || !parse_dec(argv[1], 1, MAX_COUNT, &n))
    {
        emit_error("run", "usage: run N  (frames, N >= 1)");
        return ACT_STAY;
    }
    plan_start(is_continue ? P_CONTINUE : P_RUN, n);
    return ACT_CONTINUE;   /* halted: resume; top level: the run loop takes the plan */
}

static int cmd_step(int argc, char **argv)
{
    unsigned n = 1;
    int cpu;

    if (argc < 2 || argc > 3 || (cpu = parse_cpu(argv[1])) < 0
        || (argc == 3 && !parse_dec(argv[2], 1, MAX_STEPS, &n)))
    {
        emit_error("step", "usage: step CPU [N]  (N 1-%u, default 1)", MAX_STEPS);
        return ACT_STAY;
    }
    plan_start(P_STEP, budget);
    plan.cpu = cpu;
    plan.steps_total = n;
    stale_oneshot[cpu] = 0;   /* this plan owns whatever is armed there now */
    if (halted && halt_target == cpu)
        return ACT_STEP;      /* the core runs exactly one instruction and halts again */
    plan.waiting_user = 1;
    dbg->halt_next(cpu);      /* halts before that processor's next instruction */
    return ACT_CONTINUE;
}

static int cmd_until(int argc, char **argv)
{
    unsigned addr, frames = budget;
    int cpu;

    if ((argc != 3 && argc != 4) || (cpu = parse_cpu(argv[1])) < 0
        || !parse_addr(argv[2], &addr)
        || (argc == 4 && !parse_dec(argv[3], 1, MAX_COUNT, &frames)))
    {
        emit_error("until", "usage: until CPU ADDR [FRAMES]");
        return ACT_STAY;
    }
    if (cpu == VJ_DBG_TARGET_M68K && (addr & 1u))
    {
        emit_error("until", "68000 code is at even addresses");
        return ACT_STAY;
    }
    plan_start(P_UNTIL, frames);
    plan.cpu = cpu;
    plan.addr = addr;
    if (ubp_find(cpu, addr) < 0)
    {
        if (!dbg->break_set(cpu, addr))
        {
            plan.active = 0;
            emit_error("until", "breakpoint table full");
            return ACT_STAY;
        }
        plan.temp_bp = 1;
    }
    return ACT_CONTINUE;
}

static int cmd_help(void)
{
    static const char *const lines[] =
    {
        "state", "break CPU ADDR", "break clear [CPU ADDR]", "break",
        "continue [FRAMES]", "run N", "step CPU [N]", "until CPU ADDR [FRAMES]",
        "regs CPU", "set CPU REG VALUE", "dis CPU ADDR N", "mem ADDR LEN",
        "write ADDR HEXBYTES", "watch ADDR LEN r|w|rw", "watch clear", "hw", "advise",
        "shot FILE", "pad PORT BUTTONS [FRAMES]", "help", "quit"
    };
    size_t i;

    begin_ok("help");
    jb_printf(",\"commands\":[");
    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        jb_printf("%s", i ? "," : "");
        jb_str(lines[i]);
    }
    jb_printf("],\"cpus\":[\"m68k\",\"gpu\",\"dsp\"],\"numbers\":\"addresses and values hex, counts decimal\","
              "\"doc\":\"docs/agent-session.md\"");
    emit();
    return ACT_STAY;
}

/* One line -> one action.  Blank lines and lines starting with '#' are
 * ignored (no output). */
static int dispatch(char *line)
{
    char *argv[MAX_TOKENS + 1];
    int argc = 0;
    char *p = line, *verb;

    while (*p)
    {
        while (*p && isspace((unsigned char)*p))
            *p++ = '\0';
        if (!*p)
            break;
        if (argc == MAX_TOKENS)
        {
            emit_error(argv[0], "too many arguments");
            return ACT_STAY;
        }
        argv[argc++] = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
    }
    argv[argc] = NULL;
    if (argc == 0 || argv[0][0] == '#')
        return ACT_STAY;
    for (p = argv[0]; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    if (strcmp(argv[0], "shot"))   /* a file name keeps its case */
    {
        int k;
        for (k = 1; k < argc; k++)
            for (p = argv[k]; *p; p++)
                *p = (char)tolower((unsigned char)*p);
    }
    verb = argv[0];

    if (!strcmp(verb, "state"))      return argc == 1 ? cmd_state() : (emit_error(verb, "usage: state"), ACT_STAY);
    if (!strcmp(verb, "break"))      return cmd_break(argc, argv);
    if (!strcmp(verb, "continue") || !strcmp(verb, "c"))
        return cmd_run(argc, argv, 1);
    if (!strcmp(verb, "run"))        return cmd_run(argc, argv, 0);
    if (!strcmp(verb, "step"))       return cmd_step(argc, argv);
    if (!strcmp(verb, "until"))      return cmd_until(argc, argv);
    if (!strcmp(verb, "regs"))       return cmd_regs(argc, argv);
    if (!strcmp(verb, "set"))        return cmd_set(argc, argv);
    if (!strcmp(verb, "dis"))        return cmd_dis(argc, argv);
    if (!strcmp(verb, "mem"))        return cmd_mem(argc, argv);
    if (!strcmp(verb, "write"))      return cmd_write(argc, argv);
    if (!strcmp(verb, "watch"))      return cmd_watch(argc, argv);
    if (!strcmp(verb, "hw"))         return argc == 1 ? cmd_hw() : (emit_error(verb, "usage: hw"), ACT_STAY);
    if (!strcmp(verb, "advise"))     return argc == 1 ? cmd_advise() : (emit_error(verb, "usage: advise"), ACT_STAY);
    if (!strcmp(verb, "shot"))       return cmd_shot(argc, argv);
    if (!strcmp(verb, "pad"))        return cmd_pad(argc, argv);
    if (!strcmp(verb, "help"))       return argc == 1 ? cmd_help() : (emit_error(verb, "usage: help"), ACT_STAY);
    if (!strcmp(verb, "quit") || !strcmp(verb, "exit"))
    {
        /* Ending the session on a malformed line would lose it; refuse. */
        if (argc != 1)
        {
            emit_error(verb, !strcmp(verb, "quit") ? "usage: quit" : "usage: exit");
            return ACT_STAY;
        }
        begin_ok("quit");
        jb_printf(",\"frame\":%u", frame_now());
        emit();
        return ACT_QUIT;
    }
    emit_error(verb, "unknown command (try help)");
    return ACT_STAY;
}

/* Reads one command line; NULL at end of input. */
static char *read_line(void)
{
    static char *line;
    static size_t cap;
    ssize_t n = getline(&line, &cap, stdin);

    if (n < 0)
        return NULL;
    return line;
}

/* harness_load_rom() failed.  retro_init may have run but no game is
 * loaded, so there is nothing for retro_unload_game; retro_deinit still has
 * to run (it closes the bus profile and drops a half-loaded game itself). */
static void abort_core_start(void)
{
    void (*deinit)(void) = NULL;

    if (core_inited)
        *(void **)&deinit = harness_dlsym(&cfg, "retro_deinit");
    if (deinit)
        deinit();
    if (cfg.core_handle)
    {
        dlclose(cfg.core_handle);
        cfg.core_handle = NULL;
    }
}

/* ---------------------------------------------------------------------- */
/* The halt pump: the core is parked inside retro_run()                    */
/* ---------------------------------------------------------------------- */

/* Why the core halted, on a core whose interface predates halt_reason.  The
 * core consumes a target's one-shot (halt_next or a step) on that target's
 * very next instruction, before it looks at its breakpoint table
 * (GDBCheckPC), so while one is armed the next halt there IS that one-shot;
 * anything else is a breakpoint (such a core has no watchpoint either). */
static int guess_reason(int target)
{
    if (plan.active && plan.kind == P_STEP && target == plan.cpu)
        return plan.waiting_user ? VJ_DBG_STOP_USER : VJ_DBG_STOP_STEP;
    if (stale_oneshot[target])
        return VJ_DBG_STOP_USER;
    return VJ_DBG_STOP_BREAKPOINT;
}

/* Does the session want a stop on `target` at `pc`: a breakpoint it set,
 * or the address the running `until` waits for? */
static int wants_stop_at(int target, unsigned pc)
{
    if (ubp_find(target, pc) >= 0)
        return 1;
    return plan.active && plan.kind == P_UNTIL && target == plan.cpu && pc == plan.addr;
}

static int halt_pump(void *user, int target, unsigned pc)
{
    int reason;

    (void)user;
    if (quit_requested || target < 0 || target >= VJ_DBG_NUM_TARGETS)
        return VJ_DBG_RESUME_DETACH;
    pc &= BUS_ADDR_MASK;
    reason = IFACE_HAS(halt_reason) ? dbg->halt_reason() : guess_reason(target);

    if (plan.active && plan.kind == P_STEP && target == plan.cpu
        && ((plan.waiting_user && reason == VJ_DBG_STOP_USER)
            || (!plan.waiting_user && reason == VJ_DBG_STOP_STEP)))
    {
        if (plan.waiting_user)
            plan.waiting_user = 0;          /* stopped before the first instruction */
        else
            plan.steps_done++;
        if (plan.steps_done < plan.steps_total)
            return VJ_DBG_RESUME_STEP;
    }
    else if ((reason == VJ_DBG_STOP_USER || reason == VJ_DBG_STOP_STEP)
             && stale_oneshot[target])
    {
        stale_oneshot[target] = 0;          /* left over from an abandoned step */
        /* The one-shot took this instruction's halt check, so the core will
         * not test its breakpoints here again: if the session stops at this
         * address, this halt is that stop. */
        if (!wants_stop_at(target, pc))
            return VJ_DBG_RESUME_CONTINUE;
        reason = VJ_DBG_STOP_BREAKPOINT;
    }

    halted = 1;
    halt_target = target;
    halt_reason = reason;
    halt_pc = pc;
    if (plan.active)
        plan_finish(plan.kind == P_STEP && plan.cpu == target
                    && (reason == VJ_DBG_STOP_STEP || reason == VJ_DBG_STOP_USER)
                    ? "step" : reason_name(reason));

    for (;;)
    {
        char *line = read_line();
        int act;

        if (!line)
        {
            quit_requested = 1;
            act = ACT_QUIT;
        }
        else
            act = dispatch(line);
        if (act == ACT_STAY)
            continue;
        halted = 0;
        halt_target = -1;
        halt_reason = VJ_DBG_STOP_NONE;
        if (act == ACT_QUIT)
        {
            quit_requested = 1;
            /* Drops every breakpoint and the watchpoint so the rest of the
             * frame runs through; the frame then ends normally. */
            return VJ_DBG_RESUME_DETACH;
        }
        return act == ACT_STEP ? VJ_DBG_RESUME_STEP : VJ_DBG_RESUME_CONTINUE;
    }
}

/* ---------------------------------------------------------------------- */
/* main                                                                    */
/* ---------------------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: vjagent <core.so|.dylib|.dll> <rom> [options]\n"
        "  --budget N        frames continue/step/until may run (default %u)\n"
        "  --press F:BTN[:HOLD]  scripted input (as vjbench), repeatable\n"
        "  --option K=V      core option, repeatable\n"
        "  --load-state F    restore a save state after the ROM loads\n"
        "  --bios            boot through the BIOS\n"
        "  --system-dir DIR  where the BIOS is looked up (default /tmp)\n"
        "  --poke-regs       let `write` reach hardware registers\n"
        "  --poke-dangerous  ...and B_CMD/G_CTRL/D_CTRL/OLP/LTXD/RTXD (needs --poke-regs)\n"
        "Commands are read from stdin, one per line; `help` lists them.\n"
        "Protocol: docs/agent-session.md\n",
        DEFAULT_BUDGET);
}

static const char *base_name(const char *path)
{
    const char *a = strrchr(path, '/');
    const char *b = strrchr(path, '\\');
    if (b && (!a || b > a)) a = b;
    return a ? a + 1 : path;
}

int main(int argc, char **argv)
{
    static struct vj_debug_host host;
    struct retro_system_info sysinfo;
    void (*get_sysinfo)(struct retro_system_info *);
    const char *env_profile, *dram_timing = NULL, *tmpdir, *state_path;
    char profile_path[1024];
    char **hargv;
    int hargc = 0, positionals = 0, own_profile = 0, a, fd, rc;
    unsigned i;

    /* The protocol owns the real stdout; anything else that prints to
     * stdout (the harness, a core printf) lands on stderr. */
    fd = dup(1);
    if (fd < 0 || !(proto = fdopen(fd, "w")) || dup2(2, 1) < 0)
    {
        fprintf(stderr, "vjagent: cannot set up stdout\n");
        return 1;
    }

    hargv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!hargv)
        return 1;
    hargv[hargc++] = argv[0];
    for (a = 1; a < argc; a++)
    {
        const char *arg = argv[a], *val;

        if (!strcmp(arg, "--help") || !strcmp(arg, "-h"))
        {
            usage();
            rc = 0;
            goto args_done;
        }
        if (!strcmp(arg, "--bios"))
        {
            hargv[hargc++] = argv[a];
            continue;
        }
        if (!strcmp(arg, "--poke-regs"))
        {
            poke_flags |= VJ_DBG_POKE_REGS;
            continue;
        }
        if (!strcmp(arg, "--poke-dangerous"))
        {
            poke_flags |= VJ_DBG_POKE_DANGEROUS;
            continue;
        }
        if (arg[0] != '-')
        {
            if (++positionals > 2)
            {
                fprintf(stderr, "vjagent: unexpected argument '%s'\n", arg);
                usage();
                rc = 2;
                goto args_done;
            }
            hargv[hargc++] = argv[a];
            continue;
        }
        if (strcmp(arg, "--budget") && strcmp(arg, "--press") && strcmp(arg, "--option")
            && strcmp(arg, "--load-state") && strcmp(arg, "--system-dir"))
        {
            fprintf(stderr, "vjagent: unknown option '%s'\n", arg);
            usage();
            rc = 2;
            goto args_done;
        }
        if (a + 1 >= argc)
        {
            fprintf(stderr, "vjagent: %s needs a value\n", arg);
            rc = 2;
            goto args_done;
        }
        val = argv[++a];
        if (!strcmp(arg, "--budget"))
        {
            if (!parse_dec(val, 1, MAX_COUNT, &budget))
            {
                fprintf(stderr, "vjagent: bad --budget '%s'\n", val);
                rc = 2;
                goto args_done;
            }
            continue;
        }
        if (!strcmp(arg, "--press") && !press_ok(val))
        {
            fprintf(stderr, "vjagent: bad --press '%s' (want FRAME:BUTTON[:HOLD])\n", val);
            rc = 2;
            goto args_done;
        }
        hargv[hargc++] = argv[a - 1];
        hargv[hargc++] = argv[a];
    }
    if (positionals != 2)
    {
        usage();
        rc = 2;
        goto args_done;
    }
    if ((poke_flags & VJ_DBG_POKE_DANGEROUS) && !(poke_flags & VJ_DBG_POKE_REGS))
    {
        fprintf(stderr, "vjagent: --poke-dangerous needs --poke-regs\n");
        rc = 2;
        goto args_done;
    }

    /* The bus profiler runs only while it has somewhere to write; `advise`
     * reads its last frame through the debug interface.  As in vjbench:
     * honour a path already set, else a temp file removed at exit. */
    env_profile = getenv("VJ_BUS_PROFILE");
    if (env_profile && env_profile[0] && strlen(env_profile) < sizeof(profile_path))
        strcpy(profile_path, env_profile);
    else
    {
        tmpdir = getenv("TMPDIR");
        if (!tmpdir || !tmpdir[0] || strlen(tmpdir) > 900)
            tmpdir = "/tmp";
        snprintf(profile_path, sizeof(profile_path), "%s/vjagent-bus-XXXXXX", tmpdir);
        fd = mkstemp(profile_path);
        if (fd < 0)
        {
            fprintf(stderr, "vjagent: cannot create a temp file in %s\n", tmpdir);
            rc = 1;
            goto args_done;
        }
        close(fd);
        own_profile = 1;
        setenv("VJ_BUS_PROFILE", profile_path, 1);
    }

    cfg.quiet = 1;
    harness_set_env_hook(env_hook);
    /* The harness keeps argv's strings, not the hargv array itself. */
    rc = harness_init_from_args(&cfg, hargc, hargv);
    free(hargv);
    hargv = NULL;
    if (!rc)
    {
        emit_error("ready", "could not start (bad arguments, or the core did not load)");
        goto fail;
    }
    /* Same default as vjbench, so the same input gives the same frames. */
    for (i = 0; i < cfg.num_options && !dram_timing; i++)
        if (!strcmp(cfg.options[i].key, DRAM_TIMING_KEY))
            dram_timing = cfg.options[i].value;
    if (!dram_timing)
    {
        dram_timing = "measured";
        harness_set_option(&cfg, DRAM_TIMING_KEY, dram_timing);
    }
    cfg.video_callback = on_video;
    cfg.input_callback = on_input;

    /* The state is restored here, not by harness_load_rom(), so a failed
     * restore (game loaded) and a failed load (no game) clean up apart. */
    state_path = cfg.load_state_path;
    cfg.load_state_path = NULL;
    if (!harness_load_rom(&cfg))   /* retro_init: the HELLO hands over the interface */
    {
        emit_error("ready", "the core failed to load ROM '%s'", cfg.rom_path ? cfg.rom_path : "");
        abort_core_start();
        goto fail;
    }
    if (state_path)
    {
        cfg.load_state_path = state_path;
        if (!harness_load_state(&cfg, state_path))
        {
            emit_error("ready", "could not restore the state '%s'", state_path);
            harness_shutdown(&cfg);
            goto fail;
        }
        harness_reset_audio(&cfg);
    }
    if (!dbg)
    {
        emit_error("ready", "the core did not hand over its debug interface (VJ_CAP_DEBUG)");
        harness_shutdown(&cfg);
        goto fail;
    }
    memset(&host, 0, sizeof(host));
    host.size = sizeof(host);
    host.halt_pump = halt_pump;
    if (!dbg->attach(&host))
    {
        emit_error("ready", "the core refused the debug host");
        harness_shutdown(&cfg);
        goto fail;
    }
    /* The blit log is host-side bookkeeping (no emulated effect); `hw`
     * shows its newest launch. */
    if (dbg->blit_log_enable)
        dbg->blit_log_enable(1);

    memset(&sysinfo, 0, sizeof(sysinfo));
    *(void **)&get_sysinfo = harness_dlsym(&cfg, "retro_get_system_info");
    if (get_sysinfo)
        get_sysinfo(&sysinfo);
    begin_ok("ready");
    jb_key("core_version");
    jb_str(sysinfo.library_version ? sysinfo.library_version : "");
    jb_key("rom");
    jb_str(base_name(cfg.rom_path));
    jb_key("dram_timing");
    jb_str(dram_timing);
    jb_printf(",\"budget\":%u,\"poke\":\"%s\"", budget,
              (poke_flags & VJ_DBG_POKE_DANGEROUS) ? "dangerous"
              : (poke_flags & VJ_DBG_POKE_REGS) ? "regs" : "ram");
    jb_where();
    emit();

    while (!quit_requested)
    {
        if (plan.active)
        {
            harness_step(&cfg);   /* may halt: the pump then serves commands */
            if (quit_requested)
                break;
            if (plan.active && ++plan.frames_run >= plan.frames_budget)
                plan_finish(plan.kind == P_RUN ? "frames" : "budget");
            continue;
        }
        {
            char *line = read_line();
            if (!line || dispatch(line) == ACT_QUIT)
                break;
        }
    }

    dbg->detach();
    harness_shutdown(&cfg);
    if (own_profile)
        remove(profile_path);
    fclose(proto);
    return 0;

fail:
    if (own_profile)
        remove(profile_path);
    return 1;

args_done:
    free(hargv);
    return rc;
}
