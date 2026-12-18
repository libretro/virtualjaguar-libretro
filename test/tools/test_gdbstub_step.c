/*
 * test_gdbstub_step.c -- end-to-end stepping through the GDB stub, over a
 * real TCP socket, against the real core (issue #1326).
 *
 * test_gdbstub_proto.c proves the packet engine with a fake target; this
 * proves the things only a running machine can: that 'p'/'P' reach the
 * real register file, that 's' advances the 68K by exactly one
 * instruction, that a Z0 breakpoint stops the 68K on its address, that
 * `monitor target gpu` re-points registers / stepping / breakpoints at
 * the GPU, and that a raw ^C (0x03) halts a running machine with T02 --
 * also when it shares a pump pass with a step, or follows a packet the
 * client abandoned part-way, but not when the 0x03 is data of a binary
 * X packet (not even when that X packet stalls: a stale binary frame is
 * dropped without an interrupt), while a fresh '$' behind an abandoned X
 * frame ends it there so a ^C between them halts -- and that an app's
 * halt_next under a client's ^C is not lost when another stop answers
 * the ^C -- and that a step of a 68K in STOP (which
 * never reaches its instruction hook) is still answered. A 'P' of the
 * GPU's and the DSP's FLAGS re-selects the register bank (REGPAGE) and
 * sets the N/C/Z the RISC branches on, and a 'G' that changes REGPAGE
 * writes its R0-R31 into the bank it selects (risc_flags_via_P).
 *
 * The app's debug interface (vj_debug_iface.h) is attached alongside the
 * socket client, as a frontend with its debugger open would be: an app
 * breakpoint at the client's Z1 address keeps that stop a hwbreak, the
 * app's break_clear leaves the client's Z1 armed, and the app sees a
 * client's ^C as VJ_DBG_STOP_USER, not as a breakpoint.
 *
 * The stub's port is one the OS hands out (bind to port 0), confirmed
 * taken by the core once it has loaded, so a busy port can not fail the
 * test or point the client at some other program.
 *
 * Same two-thread shape as gdb_determinism_probe.c: the main thread runs
 * retro_run() (the stub's per-frame poll, and GDBHalt() blocking inside
 * it while halted), a client thread speaks RSP and records the verdict.
 * The program under test is hand-assembled into RAM while the machine is
 * held at boot (virtualjaguar_gdb_wait), so nothing depends on what the
 * cartridge (in-tree test/roms/yarc.j64) does:
 *
 *   68K  $1000  7001                  moveq   #1,d0
 *        $1002  5280                  addq.l  #1,d0
 *        $1004  4E71                  nop
 *        $1006  23FC 00F0 3000 00F0 2110   move.l #$F03000,G_PC
 *        $1010  23FC 0000 0001 00F0 2114   move.l #1,G_CTRL   (GPU go)
 *        $101A  60FE                  bra.s   *
 *   GPU  $F03000 E400 E400 E400       nop x3
 *        $F03006 D7E0                 jr      T,*   (delay slot: nop)
 *        $F03008 E400                 nop
 *
 * Usage: test_gdbstub_step <core> <rom> [--quiet]
 */
#include "../harness/harness.h"
#include "vj_frontend_ext.h"
#include "vj_debug_iface.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/select.h>
#include <errno.h>
#include <netinet/in.h>
#include <arpa/inet.h>

typedef struct {
    int  port;
    int  fd;
    char rx[8192];
    int  rxlen;
    volatile int done;
    int  passed;
    int  failed;
    int  quiet;
    /* Requests from the client thread to the app host, served on the
     * main thread from inside its halt_pump (the core is single-threaded:
     * the debug interface is only ever called from there). */
    volatile int      appOp;       /* APP_OP_*; 0 = nothing pending */
    volatile unsigned appAddr;
    volatile int      appResult;
    volatile int      appDone;
    volatile int      hostReason;  /* halt_reason() at the last pump call, or -1 */
} step_ctx;

#define APP_OP_BREAK_SET   1
#define APP_OP_BREAK_CLEAR 2
#define APP_OP_HALT_NEXT   3

static const struct vj_debug_iface *g_if;
static step_ctx *g_ctx;

static unsigned char cksum(const char *p, size_t len)
{
    unsigned sum = 0;
    size_t i;
    for (i = 0; i < len; i++)
        sum += (unsigned char)p[i];
    return (unsigned char)sum;
}

static int send_packet(step_ctx *c, const char *payload)
{
    char pkt[2048];
    size_t plen = strlen(payload);

    if (plen + 5 > sizeof(pkt))
        return -1;
    snprintf(pkt, sizeof(pkt), "$%s#%02x", payload, cksum(payload, plen));
    return send(c->fd, pkt, strlen(pkt), 0) == (ssize_t)strlen(pkt) ? 0 : -1;
}

/* One "$...#cs" payload into out (NUL-terminated), carrying any bytes
 * after it over to the next call. -1 on timeout / close / bad checksum. */
static int recv_packet(step_ctx *c, char *out, int outMax)
{
    for (;;) {
        int i, dollar = -1, hash = -1;

        for (i = 0; i < c->rxlen; i++)
            if (c->rx[i] == '$') { dollar = i; break; }
        if (dollar >= 0)
            for (i = dollar + 1; i < c->rxlen; i++)
                if (c->rx[i] == '#') { hash = i; break; }
        if (dollar >= 0 && hash >= 0 && c->rxlen >= hash + 3) {
            int len = hash - dollar - 1;
            unsigned want = 0;
            char cs[3];

            cs[0] = c->rx[hash + 1]; cs[1] = c->rx[hash + 2]; cs[2] = '\0';
            want = (unsigned)strtoul(cs, NULL, 16);
            if (len >= outMax || cksum(c->rx + dollar + 1, (size_t)len) != want)
                return -1;
            memcpy(out, c->rx + dollar + 1, (size_t)len);
            out[len] = '\0';
            memmove(c->rx, c->rx + hash + 3, (size_t)(c->rxlen - hash - 3));
            c->rxlen -= hash + 3;
            return len;
        }
        {
            ssize_t n;
            if (c->rxlen >= (int)sizeof(c->rx))
                return -1;
            n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - (size_t)c->rxlen, 0);
            if (n <= 0)
                return -1;
            c->rxlen += (int)n;
        }
    }
}

/* Request/reply. Discards stop replies ('T'/'S') that are not the answer
 * (the boot-wait halt's own T05 can land behind any early reply) and
 * monitor 'O' console packets. */
static int cmd(step_ctx *c, const char *payload, char *out, int outMax)
{
    if (send_packet(c, payload) < 0)
        return -1;
    for (;;) {
        int n = recv_packet(c, out, outMax);
        if (n < 0)
            return -1;
        if (out[0] == 'T' || (out[0] == 'O' && n > 1 && out[1] != 'K'))
            continue;
        return n;
    }
}

/* Resume ('s'/'c', or no packet at all for a bare wait) and return the
 * stop reply that follows. */
static int wait_stop(step_ctx *c, const char *resume, char *out, int outMax)
{
    if (resume && send_packet(c, resume) < 0)
        return -1;
    for (;;) {
        int n = recv_packet(c, out, outMax);
        if (n < 0)
            return -1;
        if (out[0] == 'T' || out[0] == 'S')
            return n;
    }
}

/* No packet (a stray stop reply, say) arrives within ms milliseconds.
 * Returns 1 only when the wait ran out with no packet started; anything
 * else -- a packet, a broken or truncated one, the socket closing, a
 * receive or select error -- returns 0 with what came (or what went
 * wrong) in out. Bytes outside a packet (acks) do not count. */
static int expect_silence(step_ctx *c, int ms, char *out, int outMax)
{
    struct timeval end, now;
    int i;

    out[0] = '\0';
    gettimeofday(&end, NULL);
    end.tv_sec  += ms / 1000;
    end.tv_usec += (ms % 1000) * 1000;
    if (end.tv_usec >= 1000000) { end.tv_sec++; end.tv_usec -= 1000000; }
    for (;;) {
        fd_set rd;
        struct timeval tv;
        long left;
        int sel;
        ssize_t n;

        for (i = 0; i < c->rxlen; i++)
            if (c->rx[i] == '$') {
                /* Not silence, whether or not it decodes (a partial one
                 * is bounded by the socket's receive timeout). */
                if (recv_packet(c, out, outMax) < 0)
                    snprintf(out, (size_t)outMax, "(broken or truncated packet)");
                return 0;
            }
        gettimeofday(&now, NULL);
        left = (end.tv_sec - now.tv_sec) * 1000000L + (end.tv_usec - now.tv_usec);
        if (left <= 0)
            return 1;
        tv.tv_sec  = left / 1000000L;
        tv.tv_usec = left % 1000000L;
        FD_ZERO(&rd);
        FD_SET(c->fd, &rd);
        sel = select(c->fd + 1, &rd, NULL, NULL, &tv);
        if (sel == 0)
            return 1;
        if (sel < 0) {
            if (errno == EINTR)
                continue;
            snprintf(out, (size_t)outMax, "(select error)");
            return 0;
        }
        if (c->rxlen >= (int)sizeof(c->rx)) {
            snprintf(out, (size_t)outMax, "(receive buffer full)");
            return 0;
        }
        n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - (size_t)c->rxlen, 0);
        if (n == 0) {
            snprintf(out, (size_t)outMax, "(connection closed)");
            return 0;
        }
        if (n < 0) {
            snprintf(out, (size_t)outMax, "(receive error)");
            return 0;
        }
        c->rxlen += (int)n;
    }
}

/* Every raw byte (acks included) that arrives within ms milliseconds,
 * NUL-terminated into out. Returns how many came. */
static int raw_collect(step_ctx *c, int ms, char *out, int outMax)
{
    int got = 0;
    struct timeval end, now;

    gettimeofday(&end, NULL);
    end.tv_sec  += ms / 1000;
    end.tv_usec += (ms % 1000) * 1000;
    if (end.tv_usec >= 1000000) { end.tv_sec++; end.tv_usec -= 1000000; }
    for (;;) {
        fd_set rd;
        struct timeval tv;
        long left;
        ssize_t n;

        gettimeofday(&now, NULL);
        left = (end.tv_sec - now.tv_sec) * 1000000L + (end.tv_usec - now.tv_usec);
        if (left <= 0 || got >= outMax - 1)
            break;
        tv.tv_sec  = left / 1000000L;
        tv.tv_usec = left % 1000000L;
        FD_ZERO(&rd);
        FD_SET(c->fd, &rd);
        if (select(c->fd + 1, &rd, NULL, NULL, &tv) <= 0)
            break;
        n = recv(c->fd, out + got, (size_t)(outMax - 1 - got), 0);
        if (n <= 0)
            break;
        got += (int)n;
    }
    out[got] = '\0';
    return got;
}

static void check(step_ctx *c, int ok, const char *what, const char *got)
{
    if (ok) {
        c->passed++;
        if (!c->quiet)
            fprintf(stderr, "  PASS  %s\n", what);
    } else {
        c->failed++;
        fprintf(stderr, "  FAIL  %s (got \"%s\")\n", what, got ? got : "");
    }
}

/* Runs one debug-interface call on the main thread (the app host's
 * halt_pump) while the machine is halted; returns its result, or -1 if
 * the pump never picked it up. */
static int app_call(step_ctx *c, int op, unsigned addr)
{
    int i;

    c->appDone   = 0;
    c->appResult = -1;
    c->appAddr   = addr;
    __sync_synchronize();
    c->appOp     = op;
    for (i = 0; i < 2500 && !c->appDone; i++)
        usleep(2000);
    __sync_synchronize();
    return c->appDone ? c->appResult : -1;
}

/* What the app's halt_reason() says about the current halt: read fresh
 * by the pump, which keeps being called for as long as the machine stays
 * halted. -1 if the pump is not running (the machine is not halted). */
static int app_halt_reason(step_ctx *c)
{
    int i;

    c->hostReason = -1;
    __sync_synchronize();
    for (i = 0; i < 2500 && c->hostReason == -1; i++)
        usleep(2000);
    return c->hostReason;
}

static void monitor_hex(const char *text, char *out)
{
    static const char hx[] = "0123456789abcdef";
    size_t i;
    strcpy(out, "qRcmd,");
    out += 6;
    for (i = 0; text[i]; i++) {
        *out++ = hx[((unsigned char)text[i]) >> 4];
        *out++ = hx[((unsigned char)text[i]) & 15];
    }
    *out = '\0';
}

static int connect_stub(int port)
{
    struct sockaddr_in addr;
    struct timeval tv;
    int fd = -1, tries;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    for (tries = 0; tries < 250; tries++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
            break;
        if (fd >= 0)
            close(fd);
        fd = -1;
        usleep(20000);
    }
    if (fd < 0)
        return -1;
    /* A wedged stub must fail the test, not hang make test. */
    tv.tv_sec = 20;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* A single-register P write of FLAGS (register $21) on the current RISC
 * target must act as a flags write: REGPAGE re-selects the register
 * bank R0-R31 name (without copying the old bank into the new one), a
 * whole-file G that changes REGPAGE lands its R0-R31 in the bank it
 * selects, and N/C/Z are the condition codes the RISC branches
 * on, not only bits of a stored word.  The RISC is halted on `at`, with
 * a nop at at+2.  Each condition is checked with a one-instruction jr
 * written at `at`: taken (delay slot executed inline) lands on at+6,
 * not taken on at+2.  Everything touched is put back. */
static void risc_flags_via_P(step_ctx *c, const char *who, unsigned at)
{
    static const struct { unsigned bits; unsigned op; int taken; const char *what; } t[] = {
        { 1u, 0xd442u, 1, "Z set: jr EQ taken" },
        { 0u, 0xd442u, 0, "Z clear: jr EQ not taken" },
        { 2u, 0xd448u, 1, "C set: jr CS taken" },
        { 0u, 0xd448u, 0, "C clear: jr CS not taken" },
        { 4u, 0xd458u, 1, "N set: jr MI taken" },
        { 0u, 0xd458u, 0, "N clear: jr MI not taken" }
    };
    char r[256], pkt[128], what[160], want[16], f0[16], r0[16], op0[16];
    char g1[300], gp[320];
    unsigned flags0 = 0, base;
    size_t i;
    int n;

    n = cmd(c, "p21", f0, sizeof(f0));
    check(c, n == 8 && sscanf(f0, "%8x", &flags0) == 1, "p21 reads the flags", f0);
    base = flags0 & ~(0x4000u | 0x8u | 0x7u);   /* REGPAGE, IMASK, N/C/Z off */
    n = cmd(c, "p0", r0, sizeof(r0));
    snprintf(pkt, sizeof(pkt), "m%x,2", at);
    n = cmd(c, pkt, op0, sizeof(op0));

    /* --- REGPAGE switches the bank R0 names ------------------------- */
    n = cmd(c, "P0=11111111", r, sizeof(r));
    snprintf(pkt, sizeof(pkt), "P21=%08x", base | 0x4000u);
    n = cmd(c, pkt, r, sizeof(r));
    snprintf(what, sizeof(what), "%s: P21 with REGPAGE set", who);
    check(c, n > 0 && strcmp(r, "OK") == 0, what, r);
    n = cmd(c, "P0=22222222", r, sizeof(r));
    n = cmd(c, "p0", r, sizeof(r));
    snprintf(what, sizeof(what), "%s: P0 in bank 1 reads back", who);
    check(c, n > 0 && strcmp(r, "22222222") == 0, what, r);
    snprintf(pkt, sizeof(pkt), "P21=%08x", base);
    n = cmd(c, pkt, r, sizeof(r));
    n = cmd(c, "p0", r, sizeof(r));
    snprintf(what, sizeof(what), "%s: P21 clearing REGPAGE selects bank 0 (R0 = 11111111)", who);
    check(c, n > 0 && strcmp(r, "11111111") == 0, what, r);
    snprintf(pkt, sizeof(pkt), "P21=%08x", base | 0x4000u);
    n = cmd(c, pkt, r, sizeof(r));
    n = cmd(c, "p0", r, sizeof(r));
    snprintf(what, sizeof(what), "%s: P21 setting REGPAGE selects bank 1 (R0 = 22222222)", who);
    check(c, n > 0 && strcmp(r, "22222222") == 0, what, r);

    /* --- a G that sets REGPAGE writes R0-R31 into the bank it selects - */
    n = cmd(c, "g", g1, sizeof(g1));                /* bank 1's file */
    snprintf(what, sizeof(what), "%s: g in bank 1", who);
    check(c, n == 34 * 8, what, g1);
    snprintf(pkt, sizeof(pkt), "P21=%08x", base);
    n = cmd(c, pkt, r, sizeof(r));
    if (strlen(g1) == 34 * 8) {
        memcpy(g1, "33333333", 8);                  /* R0 */
        snprintf(want, sizeof(want), "%08x", base | 0x4000u);
        memcpy(g1 + 33 * 8, want, 8);               /* FLAGS: REGPAGE */
        snprintf(gp, sizeof(gp), "G%s", g1);
        n = cmd(c, gp, r, sizeof(r));
        snprintf(what, sizeof(what), "%s: G with REGPAGE set, from bank 0", who);
        check(c, n > 0 && strcmp(r, "OK") == 0, what, r);
        n = cmd(c, "p0", r, sizeof(r));
        snprintf(what, sizeof(what), "%s: the G's R0 is in bank 1", who);
        check(c, n > 0 && strcmp(r, "33333333") == 0, what, r);
        n = cmd(c, "p21", r, sizeof(r));
        snprintf(what, sizeof(what), "%s: the G's FLAGS read back", who);
        check(c, n > 0 && strcmp(r, want) == 0, what, r);
        snprintf(pkt, sizeof(pkt), "P21=%08x", base);
        n = cmd(c, pkt, r, sizeof(r));
        n = cmd(c, "p0", r, sizeof(r));
        snprintf(what, sizeof(what), "%s: the G left bank 0 alone (R0 = 11111111)", who);
        check(c, n > 0 && strcmp(r, "11111111") == 0, what, r);
    }

    snprintf(pkt, sizeof(pkt), "P21=%08x", base);
    n = cmd(c, pkt, r, sizeof(r));
    snprintf(pkt, sizeof(pkt), "P0=%s", r0);
    n = cmd(c, pkt, r, sizeof(r));

    /* --- N/C/Z written by P are the ones the RISC branches on -------- */
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(pkt, sizeof(pkt), "M%x,2:%04x", at, t[i].op);
        n = cmd(c, pkt, r, sizeof(r));
        snprintf(pkt, sizeof(pkt), "P20=%08x", at);
        n = cmd(c, pkt, r, sizeof(r));
        snprintf(pkt, sizeof(pkt), "P21=%08x", base | t[i].bits);
        n = cmd(c, pkt, r, sizeof(r));
        n = cmd(c, "p21", r, sizeof(r));
        snprintf(want, sizeof(want), "%08x", base | t[i].bits);
        snprintf(what, sizeof(what), "%s: p21 reads back the P21 write (%s)", who, t[i].what);
        check(c, n > 0 && strcmp(r, want) == 0, what, r);
        n = wait_stop(c, "s", r, sizeof(r));
        n = cmd(c, "p20", r, sizeof(r));
        snprintf(want, sizeof(want), "%08x", t[i].taken ? at + 6 : at + 2);
        snprintf(what, sizeof(what), "%s: P21 then s, %s", who, t[i].what);
        check(c, n > 0 && strcmp(r, want) == 0, what, r);
    }

    snprintf(pkt, sizeof(pkt), "M%x,2:%s", at, op0);
    n = cmd(c, pkt, r, sizeof(r));
    snprintf(pkt, sizeof(pkt), "P20=%08x", at);
    n = cmd(c, pkt, r, sizeof(r));
    snprintf(pkt, sizeof(pkt), "P21=%s", f0);
    n = cmd(c, pkt, r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    snprintf(want, sizeof(want), "%08x", at);
    snprintf(what, sizeof(what), "%s: pc and code put back", who);
    check(c, n > 0 && strcmp(r, want) == 0, what, r);
}

static void session(step_ctx *c)
{
    char r[4096], pkt[512], g[512];
    int n;

    send(c->fd, "+", 1, 0);
    n = cmd(c, "qSupported:multiprocess+;swbreak+;hwbreak+", r, sizeof(r));
    check(c, n > 0 && strstr(r, "PacketSize=") != NULL, "qSupported", r);
    n = cmd(c, "QStartNoAckMode", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "QStartNoAckMode", r);
    n = cmd(c, "?", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "S05") == 0, "? while held at boot", r);

    /* --- 68K target description and register reads ------------------- */
    n = cmd(c, "qXfer:features:read:target.xml:0,fff", r, sizeof(r));
    check(c, n > 0 && strstr(r, "org.gnu.gdb.m68k.core") != NULL,
          "qXfer serves the m68k description", "(xml)");
    n = cmd(c, "g", g, sizeof(g));
    check(c, n == 144, "g is 18 registers", g);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n == 8 && n > 0 && strncmp(r, g + 136, 8) == 0, "p11 (pc) matches g", r);
    n = cmd(c, "p10", r, sizeof(r));
    check(c, n == 8 && strncmp(r, g + 128, 8) == 0, "p10 (ps) matches g", r);
    n = cmd(c, "p12", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "E01") == 0, "p of a register past pc is E01", r);

    /* --- program the machine (held at boot, nothing else running) ---- */
    n = cmd(c, "M1000,1c:7001528" "04e71" "23fc00f0300000f02110" "23fc0000000100f02114" "60fe",
            r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "M writes the 68K program", r);
    n = cmd(c, "Mf03000,a:e400e400e400d7e0e400", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "M writes the GPU program", r);

    n = cmd(c, "P0=deadbeef", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "P0 (d0) write", r);
    n = cmd(c, "p0", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "deadbeef") == 0, "p0 reads back the P0 write", r);
    n = cmd(c, "P11=00001000", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "P11 (pc) write", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001000") == 0, "p11 reads back $1000", r);

    /* --- single step ------------------------------------------------- */
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "s stops with T05", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001002") == 0, "s advanced pc by one instruction", r);
    n = cmd(c, "p0", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00000001") == 0, "s executed moveq #1,d0", r);
    n = wait_stop(c, "vCont;s:1", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "vCont;s stops with T05", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001004") == 0, "vCont;s advanced pc", r);

    /* --- breakpoint + continue -------------------------------------- */
    n = cmd(c, "Z0,1006,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "Z0 at $1006", r);
    n = wait_stop(c, "c", r, sizeof(r));
    check(c, n > 0 && strstr(r, "T05") == r && strstr(r, "swbreak") != NULL,
          "c stops at the breakpoint (T05 swbreak)", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001006") == 0, "breakpoint pc is $1006", r);
    n = cmd(c, "p0", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00000002") == 0, "d0 == 2 at the breakpoint", r);
    n = cmd(c, "z0,1006,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "z0 removes it", r);
    /* A Z1 (hardware) breakpoint is reported as one: hwbreak, not
     * swbreak, so a client that asked for a hardware breakpoint sees the
     * stop reason it set. */
    n = cmd(c, "Z1,1010,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "Z1 at $1010", r);
    /* The app arms the same address: one owner more, still the client's
     * hardware breakpoint. */
    check(c, app_call(c, APP_OP_BREAK_SET, 0x1010) == 1,
          "app break_set at the Z1 address", "");
    n = wait_stop(c, "c", r, sizeof(r));
    check(c, n > 0 && strstr(r, "T05") == r && strstr(r, "hwbreak:;") != NULL &&
          strstr(r, "swbreak") == NULL,
          "c stops at the Z1 breakpoint (T05 hwbreak, app bp on it too)", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001010") == 0, "hardware breakpoint pc is $1010", r);
    check(c, app_halt_reason(c) == VJ_DBG_STOP_BREAKPOINT,
          "the app sees that halt as a breakpoint", "");
    /* The app lets go of its breakpoint: the client's Z1 must stay armed. */
    check(c, app_call(c, APP_OP_BREAK_CLEAR, 0x1010) == 1,
          "app break_clear at the Z1 address", "");
    n = cmd(c, "P11=00001004", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "P11 back to $1004", r);
    n = wait_stop(c, "c", r, sizeof(r));
    check(c, n > 0 && strstr(r, "T05") == r && strstr(r, "hwbreak:;") != NULL,
          "the Z1 survives the app's break_clear (T05 hwbreak)", r);
    if (n <= 0)
        return;   /* the machine ran on past $1010: nothing below can hold */
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001010") == 0, "stopped at $1010 again", r);
    n = cmd(c, "z1,1010,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "z1 removes it", r);

    /* --- GPU as the debugged target --------------------------------- */
    monitor_hex("target gpu", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target gpu", r);
    n = cmd(c, "qXfer:features:read:target.xml:0,fff", r, sizeof(r));
    check(c, n > 0 && strstr(r, "org.atari.jaguar.gpu") != NULL,
          "qXfer now serves the GPU description", "(xml)");
    n = cmd(c, "g", g, sizeof(g));
    check(c, n == 34 * 8, "g is the 34-register GPU file", g);
    /* Machine resumes: the 68K starts the GPU at $F03000, whose first
     * instruction is where the GPU step lands. */
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "s on the GPU target stops", r);
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03000") == 0, "GPU halted on its first instruction", r);
    n = wait_stop(c, "s", r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03002") == 0, "GPU s advanced its pc by one instruction", r);

    /* vCont;s:2 names the GPU explicitly: it is the GPU that steps, even
     * with the 68K selected as thread 1 and no Hc2 sent. */
    monitor_hex("target 68k", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target 68k (GPU still halted)", r);
    n = wait_stop(c, "vCont;s:2", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "vCont;s:2 stops with T05", r);
    n = cmd(c, "Hg2", r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03004") == 0,
          "vCont;s:2 stepped the GPU by one instruction (not the 68K)", r);
    n = cmd(c, "Hg0", r, sizeof(r));
    monitor_hex("target gpu", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target gpu again", r);
    n = cmd(c, "Z0,f03006,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "Z0 on the GPU at $F03006", r);
    n = wait_stop(c, "c", r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03006") == 0, "GPU breakpoint hit", r);
    n = cmd(c, "z0,f03006,2", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "z0 on the GPU", r);

    /* --- P writes of FLAGS on the GPU, then the DSP ------------------- */
    risc_flags_via_P(c, "GPU", 0xf03006u);
    /* The 68K starts the DSP (D_PC, D_CTRL) and goes back to its bra.s *
     * loop: $1030 move.l #$F1B000,D_PC; move.l #1,D_CTRL; jmp $101A.
     * DSP: $F1B000 nop, nop, jr T,*, nop. */
    monitor_hex("target 68k", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    n = cmd(c, "M1030,1a:23fc00f1b00000f1a110" "23fc0000000100f1a114" "4ef90000101a",
            r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "M writes the DSP start code", r);
    n = cmd(c, "Mf1b000,8:e400e400d7e0e400", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "M writes the DSP program", r);
    n = cmd(c, "P11=00001030", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "P11 to the DSP start code", r);
    monitor_hex("target dsp", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target dsp", r);
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "s on the DSP target stops", r);
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f1b000") == 0, "DSP halted on its first instruction", r);
    risc_flags_via_P(c, "DSP", 0xf1b000u);
    monitor_hex("target gpu", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target gpu (after the DSP)", r);
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03006") == 0, "GPU still halted on its jr T,*", r);
    /* Halt the machine in the GPU again (one step of jr T,*), as it was
     * before the DSP block: the ^C race below is decided by which
     * processor the last halt left mid-timeslice. */
    n = wait_stop(c, "s", r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03006") == 0, "GPU s of jr T,* stays put", r);

    /* The app's halt_next of the 68K, then a client ^C on top of it (the
     * ^C arms the same 68K one-shot) that loses the race to a GPU step:
     * the step's stop answers the client, but the app's halt is still
     * owed -- the next 'c' halts the 68K as a user halt. */
    check(c, app_call(c, APP_OP_HALT_NEXT, VJ_DBG_TARGET_M68K) == 0,
          "app halt_next(68K) while halted in the GPU", "");
    {
        static const char stepThenIntr[] = "$s#73\x03";
        if (send(c->fd, stepThenIntr, sizeof(stepThenIntr) - 1, 0) !=
            (ssize_t)(sizeof(stepThenIntr) - 1))
            c->failed++;
    }
    n = wait_stop(c, NULL, r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0,
          "GPU step wins the race with ^C over the app's halt_next (T05)", r);
    r[0] = '\0';
    n = wait_stop(c, "c", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0,
          "the app's halt_next is not lost with the client's ^C: c halts (T05)", r);
    check(c, app_halt_reason(c) == VJ_DBG_STOP_USER,
          "and the app sees it as its user halt", "");
    /* Back to halted in the GPU, as the race below needs. */
    n = wait_stop(c, "s", r, sizeof(r));
    n = cmd(c, "p20", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00f03006") == 0, "GPU halted on its jr T,* again", r);

    /* A ^C that loses the race to another stop (here the GPU step it was
     * sent right behind) is answered by that stop: its 68K one-shot must
     * not stay armed and fire later as a stop nobody asked for. */
    {
        static const char stepThenIntr[] = "$s#73\x03";
        if (send(c->fd, stepThenIntr, sizeof(stepThenIntr) - 1, 0) !=
            (ssize_t)(sizeof(stepThenIntr) - 1))
            c->failed++;
    }
    n = wait_stop(c, NULL, r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "GPU step wins the race with ^C (T05)", r);
    if (send_packet(c, "c") < 0)
        c->failed++;
    check(c, expect_silence(c, 300, r, sizeof(r)),
          "no stray stop reply after c (the lost ^C is disarmed)", r);
    send(c->fd, "\x03", 1, 0);
    n = wait_stop(c, NULL, r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T02", 3) == 0, "a fresh ^C still halts with T02", r);
    check(c, app_halt_reason(c) == VJ_DBG_STOP_USER,
          "the app sees the client's ^C as a user halt, not a breakpoint", "");

    /* --- back to the 68K; continue, then ^C ------------------------- */
    monitor_hex("target 68k", pkt);
    n = cmd(c, pkt, r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "monitor target 68k", r);
    if (send_packet(c, "c") < 0)
        c->failed++;
    usleep(200000);   /* let it run a few frames: the 68K settles in bra.s * */
    send(c->fd, "\x03", 1, 0);
    n = wait_stop(c, NULL, r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T02", 3) == 0, "^C halts a running machine with T02", r);
    check(c, app_halt_reason(c) == VJ_DBG_STOP_USER,
          "the app sees that ^C as a user halt too", "");
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "0000101a") == 0, "^C stopped the 68K in its bra.s * loop", r);
    n = wait_stop(c, "s", r, sizeof(r));
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "0000101a") == 0, "s after ^C executes bra.s * (pc stays)", r);

    /* A step and a ^C in one pump pass, the 68K being the debugged
     * target: whatever the order, the ^C's T02 answers both -- the step
     * must not overwrite the armed interrupt and come back as T05. Halted
     * first ('s' then ^C: the ^C targets the run the 's' starts), then
     * running (^C then 's', and 's' then ^C). */
    {
        static const char stepThenIntr[] = "$s#73\x03";
        static const char intrThenStep[] = "\x03$s#73";

        send(c->fd, stepThenIntr, sizeof(stepThenIntr) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "halted: s then ^C in one pass answers T02", r);
        /* Halted, ^C first: that ^C is stale, the 's' a plain step. */
        send(c->fd, intrThenStep, sizeof(intrThenStep) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T05", 3) == 0,
              "halted: a stale ^C ahead of s leaves a plain step (T05)", r);

        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, intrThenStep, sizeof(intrThenStep) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "running: ^C then s in one pass answers T02", r);
        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, stepThenIntr, sizeof(stepThenIntr) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "running: s then ^C in one pass answers T02", r);
        if (send_packet(c, "c") < 0)
            c->failed++;
        check(c, expect_silence(c, 300, r, sizeof(r)),
              "no stray stop reply after c (the step one-shot is gone)", r);
        send(c->fd, "\x03", 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0, "^C halts it again", r);
    }

    /* A packet that arrives in pieces still decodes; one abandoned
     * part-way and followed by a ^C does not swallow the ^C. */
    {
        char frag[16];

        snprintf(frag, sizeof(frag), "#%02x", cksum("p11", 3));
        send(c->fd, "$p1", 3, 0);
        usleep(50000);
        send(c->fd, "1", 1, 0);
        usleep(50000);
        if (send(c->fd, frag, strlen(frag), 0) < 0)
            c->failed++;
        n = recv_packet(c, r, sizeof(r));
        check(c, n > 0 && strcmp(r, "0000101a") == 0,
              "a packet sent in three pieces decodes", r);

        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, "$m10", 4, 0);   /* never finished */
        usleep(50000);
        send(c->fd, "\x03", 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "^C behind an abandoned partial packet halts with T02", r);
        n = cmd(c, "p11", r, sizeof(r));
        check(c, n > 0 && strcmp(r, "0000101a") == 0,
              "the abandoned partial packet was dropped (next packet answers)", r);
    }

    /* A raw 0x03 that is data of a binary packet (an X write, which this
     * stub answers as unsupported) is not a ^C: the running machine is
     * not interrupted and the packet gets its reply -- whole, or split
     * right after the 0x03. */
    {
        static const char xpay[] = "X2000,1:\x03";
        char tail[8];

        snprintf(tail, sizeof(tail), "#%02x", cksum(xpay, sizeof(xpay) - 1));
        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        if (send_packet(c, xpay) < 0)
            c->failed++;
        n = recv_packet(c, r, sizeof(r));
        check(c, n == 0, "running: an X packet holding 0x03 gets its (empty) reply", r);
        send(c->fd, "$", 1, 0);
        send(c->fd, xpay, sizeof(xpay) - 1, 0);
        usleep(50000);
        send(c->fd, tail, strlen(tail), 0);
        n = recv_packet(c, r, sizeof(r));
        check(c, n == 0, "running: one split after its 0x03 is answered too", r);
        check(c, expect_silence(c, 300, r, sizeof(r)),
              "the 0x03 in the X packets did not halt the machine", r);
        send(c->fd, "\x03", 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0, "a real ^C after them halts with T02", r);

        /* A raw 0x03 inside an unfinished binary frame is never a ^C,
         * however long the frame stalls: an X write the client abandons
         * part-way and then ^Cs does NOT halt the machine. Once the line
         * has been quiet for the stub's bound (a second or two) the stale
         * frame is dropped -- with no interrupt -- and a client that
         * resyncs with a fresh packet is answered, after which its ^C
         * halts as usual. */
        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, "$X2000,4:\x01\x02", 11, 0);   /* never finished */
        usleep(50000);
        send(c->fd, "\x03", 1, 0);
        check(c, expect_silence(c, 3500, r, sizeof(r)),
              "a 0x03 in an abandoned X write is no ^C, even once the line goes quiet", r);
        n = cmd(c, "p11", r, sizeof(r));
        check(c, n > 0 && strcmp(r, "0000101a") == 0,
              "the stale X frame was dropped (next packet answers)", r);
        send(c->fd, "\x03", 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "a ^C after the stale frame halts with T02", r);

        /* A ^C sent straight after a stale binary frame was dropped,
         * with no packet in between, halts the running machine: nothing
         * after the drop is taken for the rest of that frame. */
        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, "$X2000,4:\x01\x02", 11, 0);   /* never finished */
        usleep(50000);
        send(c->fd, "\x03", 1, 0);
        check(c, expect_silence(c, 3500, r, sizeof(r)),
              "a second abandoned X write's 0x03 is no ^C either", r);
        send(c->fd, "\x03", 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "a ^C straight after a stale drop (no packet first) halts with T02", r);

        /* An X write abandoned part-way, then a ^C and a fresh packet
         * before the line has been quiet for the bound: the raw '$' (never
         * data: RSP escapes it) shows the X frame was abandoned, so it is
         * dropped there, its 0x03 taken for the ^C it was, and the fresh
         * packet is answered -- not all three swallowed as one frame with
         * a bad checksum. */
        {
            int k, sawP = 0, stop = 0;
            char stopR[64];

            if (send_packet(c, "c") < 0)
                c->failed++;
            usleep(100000);
            send(c->fd, "$X2000,4:\x01\x02", 11, 0);   /* never finished */
            usleep(50000);
            send(c->fd, "\x03", 1, 0);
            usleep(50000);
            if (send_packet(c, "p11") < 0)
                c->failed++;
            stopR[0] = '\0';
            for (k = 0; k < 4 && !(stop && sawP); k++) {
                n = recv_packet(c, r, sizeof(r));
                if (n < 0)
                    break;
                if (r[0] == 'T' || r[0] == 'S') {
                    stop = 1;
                    snprintf(stopR, sizeof(stopR), "%s", r);
                } else if (strcmp(r, "0000101a") == 0)
                    sawP = 1;
            }
            check(c, stop && strncmp(stopR, "T02", 3) == 0,
                  "a ^C between an abandoned X write and a fresh packet halts with T02", stopR);
            check(c, sawP, "and the fresh packet behind it is answered", r);
        }

        /* The late tail of a stale frame that ends in its '#' (checksum
         * digits never sent), with a fresh packet behind it in the same
         * read: the fresh packet is answered whole. */
        {
            char late[32];

            send(c->fd, "$X2000,4:\x03", 10, 0);   /* stalls past the bound */
            usleep(3500000);
            snprintf(late, sizeof(late), "\x01\x02#$p11#%02x", cksum("p11", 3));
            send(c->fd, late, strlen(late), 0);
            n = recv_packet(c, r, sizeof(r));
            check(c, n > 0 && strcmp(r, "0000101a") == 0,
                  "a stale X tail ending in '#' does not eat the packet behind it", r);
        }

        /* A binary packet that pauses past that bound right after a raw
         * 0x03 data byte, then sends the rest (another raw 0x03 and the
         * checksum), while halted -- where a client sends its memory
         * writes: the stalled frame is dropped as stale and the 0x03s of
         * its tail are stale ^Cs (halted, nothing resumed), so no stop
         * reply comes and the next packet is answered. (Were the machine
         * running, that tail's 0x03 would halt it: the stub's accepted
         * trade-off, see GDBPumpOnce().) */
        {
            static const char spay[] = "X2000,2:\x03\x03";
            char stail[8];

            snprintf(stail, sizeof(stail), "\x03#%02x",
                     cksum(spay, sizeof(spay) - 1));
            send(c->fd, "$", 1, 0);
            send(c->fd, spay, sizeof(spay) - 2, 0);   /* up to the first 0x03 */
            usleep(3500000);
            send(c->fd, stail, strlen(stail), 0);
            check(c, expect_silence(c, 1000, r, sizeof(r)),
                  "halted: an X write paused past the bound after a 0x03 brings no stop reply", r);
            n = cmd(c, "p11", r, sizeof(r));
            check(c, n > 0 && strcmp(r, "0000101a") == 0,
                  "and the next packet is answered", r);
        }
    }

    n = cmd(c, "D", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "D detaches", r);
    close(c->fd);
    c->rxlen = 0;

    /* --- attach to the now-running machine: `?` halts it ------------- */
    c->fd = connect_stub(c->port);
    if (c->fd < 0) {
        check(c, 0, "reconnect after D", "");
        return;
    }
    send(c->fd, "+", 1, 0);
    /* Ack mode, machine running: a COMPLETE binary frame holding a raw
     * 0x03 whose checksum is wrong is a corrupt packet, not a ^C -- it
     * gets '-' (retransmit) and the machine keeps running. */
    {
        static const char bad[] = "$X2000,1:\x03#00";
        char raw[64];
        int got;

        if (cksum("X2000,1:\x03", 9) == 0)
            c->failed++;
        send(c->fd, bad, sizeof(bad) - 1, 0);
        got = raw_collect(c, 1000, raw, (int)sizeof(raw));
        check(c, got == 1 && raw[0] == '-',
              "a complete X frame with 0x03 and a bad checksum gets '-'", raw);
        check(c, memchr(raw, '$', (size_t)(got > 0 ? got : 0)) == NULL,
              "and no stop reply (it is no ^C)", raw);
    }
    n = cmd(c, "qSupported:multiprocess+", r, sizeof(r));
    n = cmd(c, "QStartNoAckMode", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "second client negotiates no-ack", r);
    n = wait_stop(c, "?", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0,
          "? on a running machine halts it and answers with a stop reply", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "0000101a") == 0, "the attach halt is in the bra.s * loop", r);
    n = cmd(c, "?", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "S05") == 0, "? while halted answers at once", r);
    /* A ^C right behind a `?` on the running machine: one stop answers
     * both, and it is the ^C's T02, not the query's T05. */
    {
        static const char queryThenIntr[] = "$?#3f\x03";

        if (send_packet(c, "c") < 0)
            c->failed++;
        usleep(100000);
        send(c->fd, queryThenIntr, sizeof(queryThenIntr) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "running: ? then ^C in one pass answers T02", r);
        check(c, expect_silence(c, 300, r, sizeof(r)),
              "and only one stop reply", r);
    }

    /* --- stepping a 68K in STOP (interrupts masked) ------------------- */
    /* A 68K in STOP never reaches its instruction hook, so a step's
     * one-shot can not fire there: every step below must still be
     * answered (T05, pc after the STOP), halted or running, and a ^C in
     * the same pass still wins with T02. */
    n = cmd(c, "M1020,4:4e722700", r, sizeof(r));   /* stop #$2700 */
    check(c, n > 0 && strcmp(r, "OK") == 0, "M writes stop #$2700 at $1020", r);
    n = cmd(c, "P11=00001020", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "P11 to the stop", r);
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "s that executes STOP is answered (T05)", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001024") == 0, "the 68K waits in STOP after it", r);
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "halted: s of a 68K in STOP is answered (T05)", r);
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001024") == 0, "the 68K is still in STOP", r);
    if (send_packet(c, "c") < 0)
        c->failed++;
    usleep(100000);
    n = wait_stop(c, "s", r, sizeof(r));
    check(c, n > 0 && strncmp(r, "T05", 3) == 0, "running: s of a 68K in STOP is answered (T05)", r);
    {
        static const char stepThenIntr[] = "$s#73\x03";

        send(c->fd, stepThenIntr, sizeof(stepThenIntr) - 1, 0);
        n = wait_stop(c, NULL, r, sizeof(r));
        check(c, n > 0 && strncmp(r, "T02", 3) == 0,
              "STOP: s then ^C in one pass answers T02", r);
    }
    n = cmd(c, "p11", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "00001024") == 0, "pc stays after the STOP", r);

    n = cmd(c, "D", r, sizeof(r));
    check(c, n > 0 && strcmp(r, "OK") == 0, "second client detaches", r);
}

static void *client_thread(void *arg)
{
    step_ctx *c = (step_ctx *)arg;

    c->fd = connect_stub(c->port);
    if (c->fd < 0) {
        fprintf(stderr, "  FAIL  could not connect to the stub on port %d\n", c->port);
        c->failed++;
    } else {
        session(c);
        close(c->fd);
    }
    c->done = 1;
    return NULL;
}

static bool on_frame(void *ud, unsigned frame)
{
    step_ctx *c = (step_ctx *)ud;
    (void)frame;
    return !c->done;
}

/* ---- the app side: a frontend with the debug interface ------------- */

static bool env_hook(unsigned cmd, void *data)
{
    if (cmd == VJ_ENV_HELLO) {
        struct vj_env_hello *h = (struct vj_env_hello *)data;
        if (!h)
            return false;
        h->caps_out = VJ_CAP_EVENTS | VJ_CAP_DEBUG;
        return true;
    }
    if (cmd == VJ_ENV_SET_DEBUG_IFACE) {
        g_if = (const struct vj_debug_iface *)data;
        return true;
    }
    return cmd == VJ_ENV_EVENT;
}

/* Never resumes the machine itself (the socket client drives it); serves
 * the client thread's app_call()s and records halt_reason(). */
static int host_pump(void *user, int target, unsigned pc)
{
    step_ctx *c = g_ctx;
    (void)user;
    (void)target;
    (void)pc;

    __sync_synchronize();
    if (c->appOp) {
        if (c->appOp == APP_OP_BREAK_SET)
            c->appResult = g_if->break_set(VJ_DBG_TARGET_M68K, c->appAddr);
        else if (c->appOp == APP_OP_BREAK_CLEAR)
            c->appResult = g_if->break_clear(VJ_DBG_TARGET_M68K, c->appAddr);
        else if (c->appOp == APP_OP_HALT_NEXT) {
            g_if->halt_next((int)c->appAddr);
            c->appResult = 0;
        }
        c->appOp = 0;
        __sync_synchronize();
        c->appDone = 1;
    }
    c->hostReason = g_if->halt_reason();
    return VJ_DBG_RESUME_NONE;
}

static struct vj_debug_host g_host = { sizeof(struct vj_debug_host), NULL, host_pump };

/* ---- the stub's port ------------------------------------------------- */

/* A loopback port nobody holds right now, from the OS (bind to port 0).
 * -1 if none can be had. */
static int pick_free_port(void)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int fd, port = -1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        getsockname(fd, (struct sockaddr *)&addr, &len) == 0)
        port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

/* Something is listening on the loopback port (the core's stub, once it
 * has loaded): binding it is refused as in use. */
static int port_is_held(int port)
{
    struct sockaddr_in addr;
    int fd, held;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    held = bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno == EADDRINUSE;
    close(fd);
    return held;
}

#define PORT_ATTEMPTS 5

int main(int argc, char **argv)
{
    harness_config cfg = HARNESS_CONFIG_DEFAULT;
    step_ctx ctx;
    pthread_t tid;
    static char portval[16];
    int attempt, listening = 0;

    memset(&ctx, 0, sizeof(ctx));
    g_ctx = &ctx;
    harness_set_env_hook(env_hook);

    /* The port is free when picked, but another program can take it
     * before the core binds it: then load again on a fresh one. */
    for (attempt = 0; attempt < PORT_ATTEMPTS && !listening; attempt++) {
        harness_config fresh = HARNESS_CONFIG_DEFAULT;

        ctx.port = pick_free_port();
        if (ctx.port <= 0) {
            fprintf(stderr, "test_gdbstub_step: no free loopback port to give the stub\n");
            return 1;
        }
        snprintf(portval, sizeof(portval), "%d", ctx.port);

        cfg = fresh;
        cfg.frames = 3000;   /* upper bound; the client ends the run */
        g_if = NULL;
        if (!harness_init_from_args(&cfg, argc, argv))
            return 1;
        if (!cfg.rom_path) {
            fprintf(stderr, "test_gdbstub_step: no ROM given\n");
            return 1;
        }
        ctx.quiet = cfg.quiet;
        harness_set_option(&cfg, "virtualjaguar_gdb_stub", "enabled");
        harness_set_option(&cfg, "virtualjaguar_gdb_wait", "enabled");
        harness_set_option(&cfg, "virtualjaguar_gdb_port", portval);
        cfg.frame_callback      = on_frame;
        cfg.frame_callback_data = &ctx;

        if (!harness_load_rom(&cfg))
            return 1;
        listening = port_is_held(ctx.port);
        if (!listening) {
            fprintf(stderr, "test_gdbstub_step: the stub did not get port %d "
                    "(taken by another program?); retrying on another\n", ctx.port);
            harness_shutdown(&cfg);
        }
    }
    if (!listening) {
        fprintf(stderr, "test_gdbstub_step: FAIL  the stub could not listen on any of "
                "%d free ports\n", PORT_ATTEMPTS);
        return 1;
    }
    if (!g_if || !g_if->attach || g_if->attach(&g_host) != 1) {
        fprintf(stderr, "test_gdbstub_step: FAIL  could not attach the app debug host\n");
        harness_shutdown(&cfg);
        return 1;
    }

    if (pthread_create(&tid, NULL, client_thread, &ctx) != 0) {
        fprintf(stderr, "test_gdbstub_step: pthread_create failed\n");
        return 1;
    }

    harness_run(&cfg);
    if (!ctx.done)
        ctx.failed++, fprintf(stderr, "  FAIL  frame budget ran out before the session ended\n");
    pthread_join(tid, NULL);
    g_if->detach();
    harness_shutdown(&cfg);

    fprintf(stderr, "\n--- gdbstub step (e2e): %d passed, %d failed ---\n",
            ctx.passed, ctx.failed);
    return ctx.failed ? 1 : 0;
}
