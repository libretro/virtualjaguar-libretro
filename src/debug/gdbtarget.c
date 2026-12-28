/*
 * gdbtarget.c -- adapts the Jaguar to the GDB stub's target vtable, owns
 * the per-target breakpoint/watchpoint state, and runs the halt loop.
 * Design: docs/gdb-stub-design.md (issue #652).
 *
 * NOTE on the "who" argument to JaguarReadByte()/JaguarWriteByte(): the
 * plan that specified this file named the constant DEBUG, but
 * src/core/vjag_memory.h's who enum spells this enumerator DEBUGGER, not
 * DEBUG -- deliberately, per that header's comment: Xcode's stock Debug
 * configuration defines the preprocessor macro DEBUG=1, which would
 * otherwise mangle the enumerator list on every Xcode/SwiftPM consumer.
 * The wire value (9) is unchanged. Verified for RAM/ROM and for every
 * who-GATED side effect this audit found (DSP HLE sound-engine auto-ack
 * and DSPGO auto-clear in src/jerry/dsp.c, the busArbiter OP charge in
 * jaguar.c, the GPU/DSP-specific branches in vjtrace.c): all of them test
 * who == M68K / GPU / DSP / OP specifically, none of which equals
 * DEBUGGER (9), so a debugger read/write triggers none of them.
 *
 * NOT claimed: that every memory-mapped register in the map is free of
 * read/write side effects regardless of who asks. A handful of hardware
 * registers are read/write-sensitive by design on real silicon (e.g. CD
 * BUTCH+2's DSCNTRL ack semantics in src/cd/cdrom.c, reached only via the
 * 16/32-bit read path, not the byte path this file calls) -- a debugger
 * poking at those would legitimately perturb interrupt/FIFO state
 * exactly as touching them from any processor does.
 */
#include <string.h>
#include <stdio.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <compat/msvc.h>  /* snprintf shim for MSVC < 2015 (buildbot msvc05/10) */

#include "gdbstub.h"
#include "vj_debug_iface.h"
#include "gdbdisasm.h"
#include "m68kinterface.h"
#include "jaguar.h"
#include "gpu.h"
#include "dsp.h"
#include "log.h"

/* pcQueue/pcQPtr (src/core/jaguar.c, issue #542's 68K PC traceback ring)
 * have no header declaration -- test/tools dlsym them by name instead.
 * gdbtarget.c is linked into the same binary (not dlsym-based), so it
 * needs a plain extern, same ad hoc pattern src/core/vjtrace.c already
 * uses for GPUGetReg/DSPGetReg. */
extern uint32_t pcQueue[0x400];
extern uint32_t pcQPtr;

static const char gdbHex[] = "0123456789abcdef";

static void GDBPutHex32(char *out, unsigned int v)
{
   int i;

   for (i = 0; i < 8; i++)
      out[i] = gdbHex[(v >> ((7 - i) * 4)) & 0xF];
}

static int GDBGetHexVal(char c)
{
   if (c >= '0' && c <= '9')
      return c - '0';
   if (c >= 'a' && c <= 'f')
      return (c - 'a') + 10;
   if (c >= 'A' && c <= 'F')
      return (c - 'A') + 10;
   return -1;
}

/* ------------------------------------------------------------------ */
/* 68000 registers and memory                                          */
/* ------------------------------------------------------------------ */

static int GDBReadRegs68K(void *user, char *out, int outMax)
{
   int i;

   (void)user;

   if (outMax < 144)
      return -1;

   for (i = 0; i < 8; i++)
      GDBPutHex32(out + (i * 8),
                  m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i)));

   for (i = 0; i < 8; i++)
      GDBPutHex32(out + ((8 + i) * 8),
                  m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i)));

   GDBPutHex32(out + (16 * 8), m68k_get_reg(NULL, M68K_REG_SR));
   GDBPutHex32(out + (17 * 8), m68k_get_reg(NULL, M68K_REG_PC));

   return 144;
}

/* "G" -- write all 18 68K registers back, same layout readRegisters
 * produced (D0-D7, A0-A7, SR, PC; 8 hex chars each, no separators). A
 * raw poke via m68k_set_reg(), same as any debugger register write --
 * no simulated instruction, no side effect beyond the register itself. */
static int GDBWriteRegs68K(void *user, const char *hex, int hexLen)
{
   unsigned int v;
   int i;

   (void)user;

   if (hexLen < 144)
      return -1;

   for (i = 0; i < 8; i++)
   {
      if (GDBParseHexU32(hex + (i * 8), 8, &v) < 0)
         return -1;
      m68k_set_reg((m68k_register_t)(M68K_REG_D0 + i), v);
   }

   for (i = 0; i < 8; i++)
   {
      if (GDBParseHexU32(hex + ((8 + i) * 8), 8, &v) < 0)
         return -1;
      m68k_set_reg((m68k_register_t)(M68K_REG_A0 + i), v);
   }

   if (GDBParseHexU32(hex + (16 * 8), 8, &v) < 0)
      return -1;
   m68k_set_reg(M68K_REG_SR, v);

   if (GDBParseHexU32(hex + (17 * 8), 8, &v) < 0)
      return -1;
   m68k_set_reg(M68K_REG_PC, v);

   return 0;
}

/* "P" -- one register, numbered as in the 'g' layout. Only that register
 * is touched: going through the whole-file G path would also rewrite PC,
 * and a PC write flushes the 68K prefetch queue. */
static int GDBWriteReg68K(void *user, int regno, unsigned int value)
{
   (void)user;

   if (regno >= 0 && regno < 8)
      m68k_set_reg((m68k_register_t)(M68K_REG_D0 + regno), value);
   else if (regno >= 8 && regno < 16)
      m68k_set_reg((m68k_register_t)(M68K_REG_A0 + (regno - 8)), value);
   else if (regno == GDB_68K_REG_PS)
      m68k_set_reg(M68K_REG_SR, value);
   else if (regno == GDB_68K_REG_PC)
      m68k_set_reg(M68K_REG_PC, value);
   else
      return -1;

   return 0;
}

/*
 * The Jaguar bus is 24-bit. Anything above 0xFFFFFF cannot be addressed
 * and is refused outright rather than silently wrapped -- a debugger that
 * asks for a wild address must be told no, not handed mirrored data.
 */
#define GDB_GUEST_LIMIT 0x1000000U

static int GDBReadMem68K(void *user, unsigned int addr, int len,
                         char *out, int outMax)
{
   int i;

   (void)user;

   if (len <= 0)
      return -1;
   if (addr >= GDB_GUEST_LIMIT)
      return -1;
   if ((unsigned int)len > (GDB_GUEST_LIMIT - addr))
      return -1;
   if ((len * 2) > outMax)
      return -1;

   for (i = 0; i < len; i++)
   {
      unsigned int b = JaguarReadByte(addr + (unsigned int)i, DEBUGGER);

      out[i * 2]       = gdbHex[(b >> 4) & 0xF];
      out[(i * 2) + 1] = gdbHex[b & 0xF];
   }

   return len * 2;
}

/* "M" -- write len bytes at addr from 2*len hex chars. Bounds-checked
 * identically to GDBReadMem68K -- this is the single most important
 * invariant in the whole stub (docs/gdb-stub-design.md "Security"): a
 * malformed or hostile M/X packet must never write outside emulated
 * space. GPU and DSP threads share this same function (GDBGpuOps()/
 * GDBDspOps() below point readMemory/writeMemory at the identical
 * functions the 68K uses) because the local RISC RAMs are memory-mapped
 * into the same unified 24-bit bus JaguarReadByte/JaguarWriteByte already
 * decode -- there is no separate GPU/DSP address space to model. */
static int GDBWriteMem68K(void *user, unsigned int addr, int len,
                          const char *hex, int hexLen)
{
   int i;

   (void)user;

   if (len <= 0)
      return -1;
   if (addr >= GDB_GUEST_LIMIT)
      return -1;
   if ((unsigned int)len > (GDB_GUEST_LIMIT - addr))
      return -1;
   if (hexLen != len * 2)
      return -1;

   for (i = 0; i < len; i++)
   {
      int hi = GDBGetHexVal(hex[i * 2]);
      int lo = GDBGetHexVal(hex[(i * 2) + 1]);

      if (hi < 0 || lo < 0)
         return -1;

      JaguarWriteByte(addr + (unsigned int)i,
                      (uint8_t)((hi << 4) | lo), DEBUGGER);
   }

   return 0;
}

/* ------------------------------------------------------------------ */
/* Per-target breakpoint tables, direct-mapped PC cache, armed counters */
/* docs/gdb-stub-design.md "Breakpoint detection"                       */
/* ------------------------------------------------------------------ */

#define GDB_MAX_BP        64
#define GDB_BP_CACHE_SIZE 256
#define GDB_BP_CACHE_MASK (GDB_BP_CACHE_SIZE - 1)
#define GDB_BP_EMPTY      0xFFFFFFFFu

#define GDB_BP_OWN_SW     1   /* the socket client's Z0 */
#define GDB_BP_OWN_HW     2   /* the socket client's Z1 */
#define GDB_BP_OWN_APP    4   /* the app's debug host (GDBTargetBreakSet) */

struct GDBBpTarget
{
   unsigned int addr[GDB_MAX_BP];
   int used[GDB_MAX_BP];
   /* Who armed this address: GDB_BP_OWN_* bits. The client's Z0 and Z1
    * and the app's debug host share one slot per address, and each z /
    * break_clear drops only its own bit, so the slot stays armed until
    * the last owner lets go. A hit reports hwbreak while a Z1 holds it. */
   int own[GDB_MAX_BP];
   int count;
   unsigned int cache[GDB_BP_CACHE_SIZE];
   /* Armed for exactly the next instruction on this processor -- used by
    * both single-step (`s`/`vCont;s`) and `monitor halt <target>`/the
    * gdb_wait boot halt. Consumed (cleared) the moment it matches. */
   int oneShot;
   int oneShotReason;
   /* The one-shot was armed for the socket client (its step, ^C or
    * `?`), so the next stop reply sent to it answers it -- whichever
    * processor that stop was on. See GDBDisarmClientOneShots(). */
   int oneShotClient;
   /* A client one-shot armed over the app's own (halt_next, the boot
    * halt, a host step): the app's still pending, with its reason, so a
    * stop reply that answers the client puts it back instead of
    * dropping a halt the app is still owed. */
   int oneShotApp;
   int oneShotAppReason;
};

static struct GDBBpTarget gdbBp[GDB_NUM_TARGETS];
static int gdbLastReason[GDB_NUM_TARGETS];

int gdbArmed68K = 0;
int gdbArmedGPU = 0;
int gdbArmedDSP = 0;

static void GDBRecomputeArmed(int target)
{
   int n = gdbBp[target].count + (gdbBp[target].oneShot ? 1 : 0);

   if (target == GDB_TGT_68K)
      gdbArmed68K = n;
   else if (target == GDB_TGT_GPU)
      gdbArmedGPU = n;
   else if (target == GDB_TGT_DSP)
      gdbArmedDSP = n;
}

/* The stop reason for an armed execution breakpoint at pc: a Z1 is a
 * hardware breakpoint as far as the client is concerned. Only run on a
 * hit, which halts anyway. */
static int GDBExecBpReason(const struct GDBBpTarget *t, unsigned int pc)
{
   int i;

   for (i = 0; i < GDB_MAX_BP; i++)
   {
      if (t->used[i] && t->addr[i] == pc)
         return (t->own[i] & GDB_BP_OWN_HW) ? GDB_STOP_HW_BREAKPOINT
                                            : GDB_STOP_BREAKPOINT;
   }

   return GDB_STOP_BREAKPOINT;
}

int GDBCheckPC(int target, unsigned int pc)
{
   struct GDBBpTarget *t;
   unsigned int idx;
   int i;

   if (target < 0 || target >= GDB_NUM_TARGETS)
      return 0;

   t = &gdbBp[target];

   if (t->oneShot)
   {
      t->oneShot = 0;
      t->oneShotClient = 0;
      t->oneShotApp = 0;
      gdbLastReason[target] = t->oneShotReason;
      GDBRecomputeArmed(target);
      return 1;
   }

   idx = (pc >> 1) & GDB_BP_CACHE_MASK;
   if (t->cache[idx] == pc)
   {
      gdbLastReason[target] = GDBExecBpReason(t, pc);
      return 1;
   }

   for (i = 0; i < GDB_MAX_BP; i++)
   {
      if (t->used[i] && t->addr[i] == pc)
      {
         t->cache[idx] = pc;
         gdbLastReason[target] = (t->own[i] & GDB_BP_OWN_HW)
                                 ? GDB_STOP_HW_BREAKPOINT : GDB_STOP_BREAKPOINT;
         return 1;
      }
   }

   return 0;
}

/* ownBit is one GDB_BP_OWN_*. Inserting at an address already armed
 * only adds the caller's bit: an app breakpoint over a client's Z1 must
 * not turn the client's hwbreak into a swbreak. */
static int GDBInsertExecBp(int target, unsigned int addr, int ownBit)
{
   struct GDBBpTarget *t = &gdbBp[target];
   int i;

   for (i = 0; i < GDB_MAX_BP; i++)
   {
      if (t->used[i] && t->addr[i] == addr)
      {
         t->own[i] |= ownBit;   /* already armed: idempotent per owner */
         return 0;
      }
   }

   for (i = 0; i < GDB_MAX_BP; i++)
   {
      if (!t->used[i])
      {
         t->used[i] = 1;
         t->own[i]  = ownBit;
         t->addr[i] = addr;
         t->count++;
         GDBRecomputeArmed(target);
         return 0;
      }
   }

   return -2;   /* table full */
}

/* Drops the caller's GDB_BP_OWN_* bit; the slot is freed only once no
 * owner is left, so one side's removal never disarms the other's. */
static int GDBRemoveExecBp(int target, unsigned int addr, int ownBit)
{
   struct GDBBpTarget *t = &gdbBp[target];
   int i;

   for (i = 0; i < GDB_MAX_BP; i++)
   {
      if (t->used[i] && t->addr[i] == addr)
      {
         t->own[i] &= ~ownBit;
         if (t->own[i] != 0)
            return 0;   /* still armed for another owner */
         t->used[i] = 0;
         t->count--;
         /* Direct-mapped: this address can only ever have landed in one
          * cache line. Clearing it is enough -- a stale hit for a
          * DIFFERENT still-armed address at the same line would simply
          * be re-populated on its next miss. */
         t->cache[(addr >> 1) & GDB_BP_CACHE_MASK] = GDB_BP_EMPTY;
         GDBRecomputeArmed(target);
         return 0;
      }
   }

   return 0;   /* not found: idempotent, per RSP convention */
}

/* ------------------------------------------------------------------ */
/* Memory watchpoints -- single slot, ridden on jaguar.c's bpmActive/    */
/* bpmAddress1 (docs/gdb-stub-design.md "Watchpoints"). This module is   */
/* their only writer anywhere in the tree.                              */
/* ------------------------------------------------------------------ */

static int gdbWatchArmed    = 0;
static unsigned int gdbWatchAddr = 0;
static unsigned int gdbWatchLen  = 1;   /* bytes watched from gdbWatchAddr */
static int gdbWatchKindMask = 0;   /* bit0 = write, bit1 = read */

static int GDBWatchMaskForType(int type)
{
   if (type == GDB_BP_WATCH_WR)
      return 1;
   if (type == GDB_BP_WATCH_RD)
      return 2;
   return 3;   /* GDB_BP_WATCH_RW (access) */
}

static int GDBInsertWatchMask(unsigned int addr, unsigned int len, int mask)
{
   if (gdbWatchArmed && gdbWatchAddr != addr)
      return -2;   /* single slot -- see docs/gdb-stub-design.md */

   /* The six GDBMemWatchHit() call sites in src/core/jaguar.c sit inside
    * #ifdef ALPINE_FUNCTIONS, which jaguar.c itself #defines (line ~80) --
    * so they are compiled into every build, and bpmActive below is the
    * only thing that makes them do any work.  (This function used to gate
    * on ALPINE_FUNCTIONS too, but gdbtarget.c never sees that macro, so it
    * refused every Z2/Z3/Z4 for nothing; issue #936.) */
   gdbWatchAddr      = addr;
   gdbWatchLen       = len ? len : 1;
   gdbWatchKindMask  |= mask;
   gdbWatchArmed     = 1;
   bpmAddress1       = addr;
   bpmActive         = true;

   return 0;
}

/* A Z2/Z3/Z4 packet: `kind` is the number of bytes gdb wants watched. */
static int GDBInsertWatch(unsigned int addr, int type, unsigned int kind)
{
   return GDBInsertWatchMask(addr, kind, GDBWatchMaskForType(type));
}

static int GDBRemoveWatch(unsigned int addr, int type)
{
   if (!gdbWatchArmed || gdbWatchAddr != addr)
      return 0;   /* idempotent */

   gdbWatchKindMask &= ~GDBWatchMaskForType(type);
   if (gdbWatchKindMask == 0)
   {
      gdbWatchArmed = 0;
      bpmActive     = false;
   }

   return 0;
}

void GDBMemWatchHit(unsigned int address, unsigned int size, int isWrite)
{
   int need = isWrite ? 1 : 2;
   unsigned int start;

   if (!gdbWatchArmed || !(gdbWatchKindMask & need))
      return;
   /* The access [address, address + size) against the watched range: a
    * long write that only covers the watched byte still counts. */
   address &= 0x00FFFFFFu;
   start    = gdbWatchAddr & 0x00FFFFFFu;
   if (address >= start + gdbWatchLen || address + size <= start)
      return;

   /* Reported at the watched address, whichever byte of it was touched. */
   GDBHalt(GDB_TGT_68K, GDB_STOP_WATCHPOINT, gdbWatchAddr);
}

/* ------------------------------------------------------------------ */
/* Per-target insertBreak/removeBreak (Z/z packet backends)             */
/* ------------------------------------------------------------------ */

/* A client's Z0 and Z1 at one address are separate breakpoints (RSP): a
 * z0 removes only the Z0, a z1 only the Z1. */
static int GDBClientOwnBit(int type)
{
   return type == GDB_BP_HARDWARE ? GDB_BP_OWN_HW : GDB_BP_OWN_SW;
}

static int GDB68KInsertBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;

   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBInsertExecBp(GDB_TGT_68K, addr, GDBClientOwnBit(type));
   if (type == GDB_BP_WATCH_WR || type == GDB_BP_WATCH_RD || type == GDB_BP_WATCH_RW)
      return GDBInsertWatch(addr, type, kind);

   return -1;
}

static int GDB68KRemoveBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;
   (void)kind;

   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBRemoveExecBp(GDB_TGT_68K, addr, GDBClientOwnBit(type));
   if (type == GDB_BP_WATCH_WR || type == GDB_BP_WATCH_RD || type == GDB_BP_WATCH_RW)
      return GDBRemoveWatch(addr, type);

   return -1;
}

/* GPU/DSP execution breakpoints only -- this stub's memory watchpoints
 * ride the 68K bus access functions exclusively (see the comment above
 * GDBMemWatchHit / docs/gdb-stub-design.md), so a Z2/Z3/Z4 against GDB
 * thread 2 or 3 is refused as unsupported rather than silently aliased
 * onto the 68K's single watch slot. */
static int GDBGpuInsertBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;
   (void)kind;
   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBInsertExecBp(GDB_TGT_GPU, addr, GDBClientOwnBit(type));
   return -1;
}

static int GDBGpuRemoveBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;
   (void)kind;
   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBRemoveExecBp(GDB_TGT_GPU, addr, GDBClientOwnBit(type));
   return -1;
}

static int GDBDspInsertBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;
   (void)kind;
   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBInsertExecBp(GDB_TGT_DSP, addr, GDBClientOwnBit(type));
   return -1;
}

static int GDBDspRemoveBreak(void *user, int type, unsigned int addr, unsigned int kind)
{
   (void)user;
   (void)kind;
   if (type == GDB_BP_SOFTWARE || type == GDB_BP_HARDWARE)
      return GDBRemoveExecBp(GDB_TGT_DSP, addr, GDBClientOwnBit(type));
   return -1;
}

/* ------------------------------------------------------------------ */
/* GPU/DSP register files (org.atari.jaguar.risc: R0-R31, PC, FLAGS)    */
/* ------------------------------------------------------------------ */

static int GDBReadRegsRISC(uint32_t (*getReg)(int), uint32_t pc, uint32_t flags,
                           char *out, int outMax)
{
   int i;

   if (outMax < GDB_RISC_NUM_REGS * 8)
      return -1;

   for (i = 0; i < 32; i++)
      GDBPutHex32(out + (i * 8), getReg(i));

   GDBPutHex32(out + (GDB_RISC_REG_PC * 8), pc);
   GDBPutHex32(out + (GDB_RISC_REG_FLAGS * 8), flags);

   return GDB_RISC_NUM_REGS * 8;
}

/* A 'G' write of the whole RISC file.  The payload is parsed in full
 * before anything is written (a malformed packet changes nothing), and
 * FLAGS goes first: its REGPAGE selects the bank R0-R31 name, so a 'G'
 * that changes REGPAGE puts its register values in the bank it selects,
 * not in the one it leaves. */
static int GDBWriteRegsRISC(void (*setReg)(int, uint32_t),
                            void (*setPC)(uint32_t), void (*setFlags)(uint32_t),
                            const char *hex, int hexLen)
{
   unsigned int v[GDB_RISC_NUM_REGS];
   int i;

   if (hexLen < GDB_RISC_NUM_REGS * 8)
      return -1;

   for (i = 0; i < GDB_RISC_NUM_REGS; i++)
   {
      if (GDBParseHexU32(hex + (i * 8), 8, &v[i]) < 0)
         return -1;
   }

   setFlags(v[GDB_RISC_REG_FLAGS]);
   for (i = 0; i < 32; i++)
      setReg(i, v[i]);
   setPC(v[GDB_RISC_REG_PC]);

   return 0;
}

/* A 'P' write of one RISC register.  Without it the engine falls back to
 * read-all/patch/write-all, and a 'P' of FLAGS that changes REGPAGE
 * would then copy the bank it leaves into the bank it selects. */
static int GDBWriteRegRISC(void (*setReg)(int, uint32_t),
                           void (*setPC)(uint32_t), void (*setFlags)(uint32_t),
                           int regno, unsigned int value)
{
   if (regno >= 0 && regno < 32)
      setReg(regno, value);
   else if (regno == GDB_RISC_REG_PC)
      setPC(value);
   else if (regno == GDB_RISC_REG_FLAGS)
      setFlags(value);
   else
      return -1;

   return 0;
}

static int GDBReadRegsGPU(void *user, char *out, int outMax)
{
   (void)user;
   return GDBReadRegsRISC(GPUGetReg, GPUGetPC(), GPUGetFlags(), out, outMax);
}

static int GDBWriteRegsGPU(void *user, const char *hex, int hexLen)
{
   (void)user;
   return GDBWriteRegsRISC(GPUSetReg, GPUSetPC, GPUSetFlags, hex, hexLen);
}

static int GDBWriteRegGPU(void *user, int regno, unsigned int value)
{
   (void)user;
   return GDBWriteRegRISC(GPUSetReg, GPUSetPC, GPUSetFlags, regno, value);
}

static int GDBReadRegsDSP(void *user, char *out, int outMax)
{
   (void)user;
   return GDBReadRegsRISC(DSPGetReg, DSPGetPC(), DSPGetFlags(), out, outMax);
}

static int GDBWriteRegsDSP(void *user, const char *hex, int hexLen)
{
   (void)user;
   return GDBWriteRegsRISC(DSPSetReg, DSPSetPC, DSPSetFlags, hex, hexLen);
}

static int GDBWriteRegDSP(void *user, int regno, unsigned int value)
{
   (void)user;
   return GDBWriteRegRISC(DSPSetReg, DSPSetPC, DSPSetFlags, regno, value);
}

/* ------------------------------------------------------------------ */
/* qXfer:features:read -- custom target descriptions for GPU/DSP        */
/* Register numbering (R0-R31=0-31, PC=32, FLAGS=33) is fixed forever   */
/* once shipped -- docs/gdb-stub-design.md Open Question 3.             */
/* ------------------------------------------------------------------ */

static char gdbGpuXML[2048];
static char gdbDspXML[2048];
static int gdbGpuXMLLen = -1;
static int gdbDspXMLLen = -1;

static int GDBBuildRiscXML(const char *featureName, char *buf, int bufMax)
{
   int n = 0;
   int i;

   n += snprintf(buf + n, (size_t)(bufMax - n),
      "<?xml version=\"1.0\"?>\n"
      "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
      "<target>\n"
      "  <feature name=\"%s\">\n", featureName);

   for (i = 0; i < 32; i++)
      n += snprintf(buf + n, (size_t)(bufMax - n),
         "    <reg name=\"r%d\" bitsize=\"32\" type=\"uint32\"/>\n", i);

   n += snprintf(buf + n, (size_t)(bufMax - n),
      "    <reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>\n"
      "    <reg name=\"flags\" bitsize=\"32\" type=\"uint32\"/>\n"
      "  </feature>\n"
      "</target>\n");

   if (n < 0)
      return 0;
   return (n >= bufMax) ? bufMax - 1 : n;
}

static const char *GDBGpuTargetXML(void *user, int *xmlLen)
{
   (void)user;
   if (gdbGpuXMLLen < 0)
      gdbGpuXMLLen = GDBBuildRiscXML("org.atari.jaguar.gpu", gdbGpuXML,
                                     (int)sizeof(gdbGpuXML));
   *xmlLen = gdbGpuXMLLen;
   return gdbGpuXML;
}

static const char *GDBDspTargetXML(void *user, int *xmlLen)
{
   (void)user;
   if (gdbDspXMLLen < 0)
      gdbDspXMLLen = GDBBuildRiscXML("org.atari.jaguar.dsp", gdbDspXML,
                                     (int)sizeof(gdbDspXML));
   *xmlLen = gdbDspXMLLen;
   return gdbDspXML;
}

/* ------------------------------------------------------------------ */
/* monitor commands (qRcmd) -- 68K ops only; internally dispatches to   */
/* whichever processor the command names. docs/gdb-stub-design.md       */
/* "monitor commands": reuses the ONE disassembler (gdbdisasm.h), does  */
/* not write a second one.                                              */
/* ------------------------------------------------------------------ */

static uint16_t GDBRiscReadWord(int target, uint32_t addr)
{
   if (target == GDB_TGT_GPU)
      return GPUReadWord(addr, DEBUGGER);
   return DSPReadWord(addr, DEBUGGER);
}

static int GDBMonitorDisasm(const char *args, char *out, int outMax)
{
   char which[8];
   unsigned int addr = 0, count = 4;
   int target;
   const char * const *mnemonics;
   int n = 0;
   unsigned int i;

   if (sscanf(args, "%7s %x %u", which, &addr, &count) < 2)
      return snprintf(out, (size_t)outMax,
         "usage: monitor disasm <gpu|dsp> <addr> [count]\n");

   if (strcmp(which, "gpu") == 0)
   {
      target = GDB_TGT_GPU;
      mnemonics = GDBDisasmGPUMnemonics;
   }
   else if (strcmp(which, "dsp") == 0)
   {
      target = GDB_TGT_DSP;
      mnemonics = GDBDisasmDSPMnemonics;
   }
   else
      return snprintf(out, (size_t)outMax, "unknown target '%s' (want gpu or dsp)\n", which);

   if (count > 64)
      count = 64;

   for (i = 0; i < count && n < outMax - 2; i++)
   {
      uint32_t a = addr + i * 2;
      uint16_t w  = GDBRiscReadWord(target, a);
      uint16_t w2 = ((w >> 10) == 38) ? GDBRiscReadWord(target, a + 2) : 0;
      uint16_t w3 = ((w >> 10) == 38) ? GDBRiscReadWord(target, a + 4) : 0;

      n += GDBDisasmOne(mnemonics, a, w, w2, w3, out + n, outMax - n - 1);
      if (n < outMax - 1)
         out[n++] = '\n';
   }

   return n;
}

/* Advances an accumulating output offset by a snprintf() result, clamped
 * so n never exceeds outMax-1.  snprintf returns the length it WANTED to
 * write (and the legacy-MSVC shim can return -1); letting that run into
 * `outMax - n` wraps the size_t and writes past the buffer.  That is what
 * produced the corrupt tail of `monitor regs gpu` before issue #936. */
static int GDBOutAdv(int n, int r, int outMax)
{
   if (r < 0)
      r = 0;
   n += r;
   if (n > outMax - 1)
      n = outMax - 1;
   return n;
}

static int GDBMonitorRegsRISC(const char *label, uint32_t pc, uint32_t flags,
                              uint32_t ctrl, uint32_t (*getReg)(int),
                              char *out, int outMax)
{
   int i, n = 0;

   n = GDBOutAdv(n, snprintf(out + n, (size_t)(outMax - n),
                 "%s PC=$%06X FLAGS=$%08X CTRL=$%08X\n", label, pc, flags, ctrl),
                 outMax);
   for (i = 0; i < 32; i++)
      n = GDBOutAdv(n, snprintf(out + n, (size_t)(outMax - n),
                    "r%-2d=$%08X%s", i, getReg(i), (i % 4 == 3) ? "\n" : "  "),
                    outMax);
   return n;
}

static int GDBMonitorRegs(const char *args, char *out, int outMax)
{
   char which[8];

   if (sscanf(args, "%7s", which) < 1)
      which[0] = '\0';

   if (strcmp(which, "gpu") == 0)
      return GDBMonitorRegsRISC("GPU", GPUGetPC(), GPUGetFlags(),
                                GPUGetControl(), GPUGetReg, out, outMax);

   if (strcmp(which, "dsp") == 0)
      return GDBMonitorRegsRISC("DSP", DSPGetPC(), DSPGetFlags(),
                                DSPGetControl(), DSPGetReg, out, outMax);

   return snprintf(out, (size_t)outMax,
      "68K PC=$%06X SR=$%04X\n", m68k_get_reg(NULL, M68K_REG_PC),
      m68k_get_reg(NULL, M68K_REG_SR));
}

static int GDBMonitorHalt(const char *args, char *out, int outMax)
{
   char which[8];
   int target;

   if (sscanf(args, "%7s", which) < 1)
      return snprintf(out, (size_t)outMax, "usage: monitor halt <68k|gpu|dsp>\n");

   if (strcmp(which, "68k") == 0)
      target = GDB_TGT_68K;
   else if (strcmp(which, "gpu") == 0)
      target = GDB_TGT_GPU;
   else if (strcmp(which, "dsp") == 0)
      target = GDB_TGT_DSP;
   else
      return snprintf(out, (size_t)outMax, "unknown target '%s'\n", which);

   /* Arms unconditionally for the very next instruction on that
    * processor -- takes effect next time it actually runs, same one-shot
    * primitive `s`/vCont;s and the gdb_wait boot halt use. */
   GDBTargetHaltNext(target);

   return snprintf(out, (size_t)outMax,
      "%s will halt on its next instruction\n", which);
}

/* monitor trace [N]: the NEWEST N entries of the #542 68K PC traceback
 * ring (default 64, at most the ring's 0x400), printed oldest-to-newest
 * so the last line is the most recent PC.  Previously this walked the ring
 * oldest-first into a 512-byte buffer, so only the ~70 OLDEST entries
 * ever showed and the ones you wanted were cut off (issue #936). */
#define GDB_TRACE_DEFAULT 64
#define GDB_TRACE_RING    0x400

static int GDBMonitorTrace(const char *args, char *out, int outMax)
{
   int n = 0;
   unsigned want = GDB_TRACE_DEFAULT;
   unsigned i;
   unsigned start;

   if (sscanf(args, "%u", &want) < 1)
      want = GDB_TRACE_DEFAULT;
   if (want < 1)
      want = 1;
   if (want > GDB_TRACE_RING)
      want = GDB_TRACE_RING;

   n = GDBOutAdv(n, snprintf(out + n, (size_t)(outMax - n),
                 "last %u of %u 68K PCs, oldest first (newest is the last line)\n",
                 want, (unsigned)GDB_TRACE_RING), outMax);

   /* pcQPtr is the NEXT slot to write: the newest entry is one behind it. */
   start = pcQPtr + GDB_TRACE_RING - want;
   for (i = 0; i < want && n < outMax - 16; i++)
   {
      unsigned idx = (start + i) & (GDB_TRACE_RING - 1);

      n = GDBOutAdv(n, snprintf(out + n, (size_t)(outMax - n), "$%06X\n",
                    pcQueue[idx]), outMax);
   }

   return n;
}

static int GDBMonitorWatch(const char *args, char *out, int outMax)
{
   char kindStr[8];
   unsigned int addr;
   int type = GDB_BP_WATCH_RW;
   int scanned;
   int rc;

   kindStr[0] = '\0';
   scanned = sscanf(args, "%x %7s", &addr, kindStr);

   if (scanned >= 1)
   {
      if (strcmp(kindStr, "w") == 0)
         type = GDB_BP_WATCH_WR;
      else if (strcmp(kindStr, "r") == 0)
         type = GDB_BP_WATCH_RD;

      rc = GDBInsertWatch(addr, type, 1);
      if (rc == -2)
         return snprintf(out, (size_t)outMax,
            "watch slot already in use by a different address\n");
      if (rc < 0)
         return snprintf(out, (size_t)outMax,
            "watchpoint refused at $%06X\n", addr);

      return snprintf(out, (size_t)outMax, "watchpoint armed at $%06X\n", addr);
   }

   gdbWatchArmed    = 0;
   gdbWatchKindMask = 0;
   bpmActive        = false;

   return snprintf(out, (size_t)outMax, "watchpoint cleared\n");
}

static int GDBMonitorCmd(void *user, const char *cmd, char *out, int outMax)
{
   (void)user;

   if (strncmp(cmd, "disasm", 6) == 0)
      return GDBMonitorDisasm(cmd + 6, out, outMax);
   if (strncmp(cmd, "regs", 4) == 0)
      return GDBMonitorRegs(cmd + 4, out, outMax);
   if (strncmp(cmd, "halt", 4) == 0)
      return GDBMonitorHalt(cmd + 4, out, outMax);
   if (strncmp(cmd, "trace", 5) == 0)
      return GDBMonitorTrace(cmd + 5, out, outMax);
   if (strncmp(cmd, "watch", 5) == 0)
      return GDBMonitorWatch(cmd + 5, out, outMax);

   return snprintf(out, (size_t)outMax,
      "unknown monitor command '%s'\n"
      "commands: disasm <gpu|dsp> <addr> [count], regs [gpu|dsp],\n"
      "          halt <68k|gpu|dsp>, trace [N], watch [<addr> [r|w]],\n"
      "          target [68k|gpu|dsp]\n", cmd);
}

/* ------------------------------------------------------------------ */
/* Target ops tables                                                    */
/* ------------------------------------------------------------------ */

const struct GDBTargetOps *GDBJaguarOps(void)
{
   static struct GDBTargetOps ops;

   ops.readRegisters  = GDBReadRegs68K;
   ops.writeRegisters = GDBWriteRegs68K;
   ops.readMemory     = GDBReadMem68K;
   ops.writeMemory    = GDBWriteMem68K;
   ops.insertBreak    = GDB68KInsertBreak;
   ops.removeBreak    = GDB68KRemoveBreak;
   ops.targetXML      = NULL;   /* thread 1: engine's built-in m68k description (GDBTarget68KXML) */
   ops.monitorCmd     = GDBMonitorCmd;
   ops.writeRegister  = GDBWriteReg68K;
   return &ops;
}

const struct GDBTargetOps *GDBGpuOps(void)
{
   static struct GDBTargetOps ops;

   ops.readRegisters  = GDBReadRegsGPU;
   ops.writeRegisters = GDBWriteRegsGPU;
   /* Memory is the same unified 24-bit bus for every processor -- see
    * the comment above GDBWriteMem68K. */
   ops.readMemory     = GDBReadMem68K;
   ops.writeMemory    = GDBWriteMem68K;
   ops.insertBreak    = GDBGpuInsertBreak;
   ops.removeBreak    = GDBGpuRemoveBreak;
   ops.targetXML      = GDBGpuTargetXML;
   ops.monitorCmd     = NULL;   /* only thread 1's ops.monitorCmd is called */
   ops.writeRegister  = GDBWriteRegGPU;
   return &ops;
}

const struct GDBTargetOps *GDBDspOps(void)
{
   static struct GDBTargetOps ops;

   ops.readRegisters  = GDBReadRegsDSP;
   ops.writeRegisters = GDBWriteRegsDSP;
   ops.readMemory     = GDBReadMem68K;
   ops.writeMemory    = GDBWriteMem68K;
   ops.insertBreak    = GDBDspInsertBreak;
   ops.removeBreak    = GDBDspRemoveBreak;
   ops.targetXML      = GDBDspTargetXML;
   ops.monitorCmd     = NULL;
   ops.writeRegister  = GDBWriteRegDSP;
   return &ops;
}

/* ------------------------------------------------------------------ */
/* Session, socket pump and the blocking halt loop                      */
/* ------------------------------------------------------------------ */

static struct GDBSession gdbSession;
static char gdbRxBuf[GDB_PACKET_MAX];
static int  gdbRxLen = 0;
/* When bytes last arrived from the client (time(NULL)), and how long an
 * unfinished binary packet holding a raw 0x03 may sit with no new bytes
 * before it is dropped as stale (seconds by time(): a 1-2 s wait). What
 * arrives after the drop is scanned as usual, see GDBPumpOnce(). */
static time_t gdbRxLastTime = 0;
#define GDB_BINARY_STALL_SECONDS 2
static int  gdbHaltedTarget = -1;
static int  gdbHaltTimeoutSeconds = 0;
static int  gdbClientWasPresent = 0;
static int  gdbClientAttachEventPending = 0;
/* Set between GDBTargetOpen() and GDBTargetClose(): the TCP stub owns a
 * socket.  The app's debug interface (src/debug/vjdebug.c) can attach
 * WITHOUT one, in which case the halt loop pumps the host instead. */
static int  gdbSocketOpen = 0;
static int  gdbTablesReady = 0;
static int  gdbHaltReason = -1;
static const struct vj_debug_host *gdbDbgHost = NULL;
/* An asynchronous halt request while the machine is running: a client's
 * ^C (0x03, reported as SIGINT) or its `?` (the attach-time "why are you
 * stopped?", reported as SIGTRAP -- a client believes the target is
 * stopped once it has asked, so it is made true). It arms the 68K's
 * one-shot, so the halt lands on an instruction boundary like every other
 * halt and a following `stepi` really executes one instruction. A 68K
 * parked in STOP with interrupts masked never reaches its instruction
 * hook, though, so if the one-shot has not fired after
 * GDB_ASYNC_HALT_FRAMES polls the machine is halted between frames
 * instead. GDBHalt() clears this; the stop reply it sends answers the
 * request. A client step of a 68K sitting in STOP takes the same bounded
 * wait (reason GDB_STOP_STEP, see GDBStepStopWait()); a ^C or `?` that
 * follows it takes the wait over, since the client is then owed that
 * stop reply instead. */
#define GDB_ASYNC_HALT_FRAMES 2
static int  gdbAsyncHaltPending = 0;
static int  gdbAsyncHaltFrames  = 0;
static int  gdbAsyncHaltReason  = GDB_STOP_INTERRUPT;

/* Arms target's one-shot for the socket client. One armed for the app
 * (oneShotClient clear) is kept aside in oneShotApp, so the stop reply
 * that answers the client does not drop it with the client's. */
static void GDBArmClientOneShot(int target, int reason)
{
   struct GDBBpTarget *t = &gdbBp[target];

   if (t->oneShot && !t->oneShotClient)
   {
      t->oneShotApp       = 1;
      t->oneShotAppReason = t->oneShotReason;
   }
   t->oneShot       = 1;
   t->oneShotReason = reason;
   t->oneShotClient = 1;
   GDBRecomputeArmed(target);
}

static void GDBAsyncHaltRequest(int reason)
{
   if (gdbAsyncHaltPending && gdbAsyncHaltReason != GDB_STOP_STEP)
   {
      /* Already on its way. A ^C behind a `?` still owes the client
       * the interrupt's T02, not the query's T05: upgrade the reason of
       * both the armed one-shot and the bounded between-frames halt. */
      if (reason == GDB_STOP_INTERRUPT && gdbAsyncHaltReason == GDB_STOP_USER)
      {
         gdbAsyncHaltReason = GDB_STOP_INTERRUPT;
         if (gdbBp[GDB_TGT_68K].oneShot && gdbBp[GDB_TGT_68K].oneShotClient &&
             gdbBp[GDB_TGT_68K].oneShotReason == GDB_STOP_USER)
            gdbBp[GDB_TGT_68K].oneShotReason = GDB_STOP_INTERRUPT;
      }
      return;
   }
   GDBArmClientOneShot(GDB_TGT_68K, reason);
   gdbAsyncHaltPending = 1;
   gdbAsyncHaltFrames  = 0;
   gdbAsyncHaltReason  = reason;
   LOG_INF("[GDB] %s: halting the running machine\n",
           reason == GDB_STOP_INTERRUPT ? "interrupt (^C)" : "stop query (?)");
}

/* The client's step ('s' / vCont;s) on stepTarget. A ^C or `?` already
 * armed on the 68K in the same pump pass wins: the step would halt the
 * 68K on the very same instruction boundary, and the client is owed the
 * interrupt's stop reply (T02 for a ^C), not a T05 that reads as a
 * finished step. Either packet order gives that answer, since
 * GDBAsyncHaltRequest() overwrites a step one-shot armed before it.
 * A 68K step into or inside STOP is bounded by GDBStepStopWait(). */
static void GDBArmClientStep(int stepTarget)
{
   if (gdbAsyncHaltPending && stepTarget == GDB_TGT_68K &&
       gdbBp[GDB_TGT_68K].oneShot)
      return;
   GDBArmClientOneShot(stepTarget, GDB_STOP_STEP);
}

/* A 68K parked in STOP runs no instruction, so it reaches its hook (and
 * a client's step one-shot) only once an interrupt wakes it -- with
 * interrupts masked, never, and the client would wait forever for the
 * step's reply. That holds both for a step of a 68K already in STOP and
 * for a step that executes the STOP itself. Called once per frame: such
 * a step takes the ^C path's bounded wait, so if no interrupt has woken
 * the 68K within GDB_ASYNC_HALT_FRAMES frames the machine halts between
 * frames and the step is answered with T05 at the pc after the STOP (the
 * 68K still waits there). An interrupt that does wake it stops the step
 * on the handler's first instruction, as usual. */
static void GDBStepStopWait(void)
{
   if (gdbAsyncHaltPending || !gdbBp[GDB_TGT_68K].oneShot ||
       !gdbBp[GDB_TGT_68K].oneShotClient ||
       gdbBp[GDB_TGT_68K].oneShotReason != GDB_STOP_STEP ||
       !m68k_is_stopped())
      return;
   gdbAsyncHaltPending = 1;
   gdbAsyncHaltFrames  = 0;
   gdbAsyncHaltReason  = GDB_STOP_STEP;
   LOG_INF("[GDB] step: the 68K is in STOP; halting between frames "
           "unless an interrupt wakes it first\n");
}

/* A stop reply just went to the socket client: it answers every request
 * the client had in flight -- a step, a ^C, a `?` -- whichever processor
 * the stop was on. So any one-shot still armed on the client's behalf is
 * dropped: left armed, a ^C that lost the race to a GPU breakpoint (or a
 * step of one processor that lost to another's breakpoint) would halt
 * the machine again after the client's next `c` and send it a stop reply
 * it never asked for. One-shots armed for anyone else (the gdb_wait boot
 * halt, `monitor halt`, the debug host's step) stay, also one the client
 * armed over (oneShotApp): it goes back to its own reason. */
static void GDBDisarmClientOneShots(void)
{
   int t;

   for (t = 0; t < GDB_NUM_TARGETS; t++)
   {
      if (!gdbBp[t].oneShot || !gdbBp[t].oneShotClient)
         continue;
      gdbBp[t].oneShot       = gdbBp[t].oneShotApp;
      gdbBp[t].oneShotReason = gdbBp[t].oneShotAppReason;
      gdbBp[t].oneShotClient = 0;
      gdbBp[t].oneShotApp    = 0;
      GDBRecomputeArmed(t);
   }
}

/* Bytes outside a packet: '+'/'-' acks, and RSP's out-of-band ^C. */
static void GDBScanOutOfBand(const char *buf, int len, int resumePending)
{
   int i;

   for (i = 0; i < len; i++)
   {
      if (buf[i] != 0x03)
         continue;
      /* Halted with no resume issued yet: the stop reply already went
       * out, so the ^C is stale. Otherwise the machine is (about to be)
       * running and the client is waiting for a stop. */
      if (gdbHaltedTarget < 0 || resumePending)
         GDBAsyncHaltRequest(GDB_STOP_INTERRUPT);
   }
}

/* Whether the start of a packet payload (the bytes after '$' that have
 * arrived) names one of RSP's binary-data packets, whose data may hold a
 * raw 0x03. */
static int GDBIsBinaryPacket(const char *pay, int len)
{
   static const char *const prefixes[] = {
      "X", "vFile:pwrite:", "vFlashWrite:", "qSearch:memory:"
   };
   size_t k;

   for (k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++)
   {
      int plen = (int)strlen(prefixes[k]);

      if (len >= plen && memcmp(pay, prefixes[k], (size_t)plen) == 0)
         return 1;
   }
   return 0;
}

/* Plain text -> hex, for an 'O' console packet.  Returns hex chars. */
static int GDBHexEncodeNote(const char *text, int len, char *out, int outMax)
{
   int i;

   if (len * 2 > outMax)
      return -1;
   for (i = 0; i < len; i++)
   {
      unsigned char b = (unsigned char)text[i];

      out[i * 2]     = gdbHex[(b >> 4) & 0xF];
      out[i * 2 + 1] = gdbHex[b & 0xF];
   }
   return len * 2;
}

/* GDBSession.sendPacket: frames and sends one out-of-band packet (the 'O'
 * console output of a long `monitor` reply). */
static int GDBSendFramed(void *ctx, const char *payload, int len)
{
   static char framed[GDB_MONITOR_CHUNK * 2 + 16];
   int encLen;

   (void)ctx;
   encLen = GDBEncodePacket(payload, len, framed, (int)sizeof(framed));
   if (encLen <= 0)
      return -1;
   return GDBSockSend(framed, encLen);
}

static void GDBSleepMs(int ms)
{
#if defined(_WIN32)
   Sleep((DWORD)ms);
#else
   usleep((unsigned int)(ms * 1000));
#endif
}

/*
 * One non-blocking pass: accept, drain whatever the socket has into
 * gdbRxBuf, dispatch every complete "$...#cs" packet currently buffered.
 * Handles the low-level +/- ack byte (docs/gdb-stub-design.md Testing
 * item 5's "off-by-one": the packet that flips into no-ack mode is
 * itself still acked; nothing received after is). Returns 1 if the
 * client disconnected during this pass (everything already disarmed by
 * the time it returns), 0 otherwise.
 */
static int GDBPumpOnce(int *resumeRequested, int *resumeIsStep)
{
   int wasClientPresent;

   GDBSockPoll();

   wasClientPresent = gdbClientWasPresent;
   gdbClientWasPresent = GDBSockHasClient();
   if (!wasClientPresent && gdbClientWasPresent)
   {
      LOG_INF("[GDB] client attached\n");
      gdbClientAttachEventPending = 1;
   }

   for (;;)
   {
      int room = (int)sizeof(gdbRxBuf) - gdbRxLen;
      int n;

      if (room <= 0)
      {
         gdbRxLen = 0;
         break;
      }

      n = GDBSockRecv(gdbRxBuf + gdbRxLen, room);
      if (n < 0)
      {
         gdbRxLen = 0;
         gdbClientWasPresent = 0;
         GDBTargetClientGone();
         return 1;
      }
      if (n == 0)
         break;

      gdbRxLen += n;
      gdbRxLastTime = time(NULL);
   }

   for (;;)
   {
      static char payload[GDB_PACKET_MAX];
      static char reply[GDB_PACKET_MAX];
      static char encoded[GDB_PACKET_MAX + 8];
      int i;
      int dollarAt = -1;
      int hashAt   = -1;
      int payLen, consumed, remaining;

      for (i = 0; i < gdbRxLen; i++)
      {
         if (gdbRxBuf[i] == '$')
         {
            dollarAt = i;
            break;
         }
      }

      /* Everything before the '$' is out-of-band: acks, or a ^C. */
      GDBScanOutOfBand(gdbRxBuf, dollarAt < 0 ? gdbRxLen : dollarAt,
                       *resumeRequested);

      if (dollarAt < 0)
      {
         /* Nothing but stray +/- ack bytes (or garbage) buffered. */
         gdbRxLen = 0;
         break;
      }

      for (i = dollarAt + 1; i < gdbRxLen; i++)
      {
         if (gdbRxBuf[i] == '#')
         {
            hashAt = i;
            break;
         }
      }

      /* A raw '$' before the frame's '#' starts a new packet: RSP escapes
       * '$' in every payload, binary data included, so the frame before
       * it was abandoned. Drop that frame there and parse on from the new
       * '$' -- read as one frame up to the new packet's '#', both failed
       * the checksum and the new packet was lost. The dropped bytes are
       * scanned as out-of-band, so a ^C sent between the two halts: for
       * a binary frame that means a 0x03 data byte in it counts as a ^C
       * too, the same trade-off as a stale frame's late tail below. */
      {
         int scanEnd  = hashAt >= 0 ? hashAt : gdbRxLen;
         int newStart = -1;

         for (i = dollarAt + 1; i < scanEnd; i++)
         {
            if (gdbRxBuf[i] == '$')
            {
               newStart = i;
               break;
            }
         }
         if (newStart >= 0)
         {
            GDBScanOutOfBand(gdbRxBuf + dollarAt + 1,
                             newStart - (dollarAt + 1), *resumeRequested);
            remaining = gdbRxLen - newStart;
            memmove(gdbRxBuf, gdbRxBuf + newStart, (size_t)remaining);
            gdbRxLen = remaining;
            continue;
         }
      }

      /* A raw ^C inside the packet's frame (payload or checksum) means
       * the client abandoned that packet and interrupted: a client sends
       * its ^C only after the bytes of any packet it finished. Left in
       * place, it sat behind the incomplete packet unscanned and the halt
       * it asked for never came. Honour it and drop the broken packet up
       * to it; whatever follows is parsed afresh. Not so in RSP's binary
       * packets (an 'X' write, vFile:pwrite, ...), where 0x03 is a legal
       * unescaped data byte: a 0x03 inside a binary frame is never taken
       * for a ^C, since RSP sends no ^C inside a frame and a guess could
       * halt the target unasked. A COMPLETE binary frame is a packet, 0x03
       * and all: decoded, or with a bad checksum answered '-' (ack mode)
       * so the client retransmits it. An unfinished one is waited for;
       * but a client that sends nothing more is not left with a frame
       * that swallows every later ^C: once no byte has arrived for
       * GDB_BINARY_STALL_SECONDS the frame is dropped as stale, with NO
       * interrupt, and scanning resumes as usual -- bytes before the next
       * '$' are out-of-band, where a lone 0x03 is a ^C.
       *
       * Trade-off: if the dropped frame was not abandoned but only
       * stalled, its late tail is read as out-of-band too, so a 0x03 data
       * byte in it counts as a ^C. That can only matter while the machine
       * runs (a ^C while halted with nothing resumed is stale and
       * ignored), and clients write memory while the target is stopped.
       * Skipping "the rest of the frame" instead would eat the user's
       * real ^C after an abandoned frame, while the machine runs, which
       * is when a ^C matters; and it can not tell where such a tail ends
       * (it may never come). The cost kept here: a valid binary packet
       * that stalls that long mid-frame is lost -- the client retransmits
       * it (ack mode) or times out -- and, sent to a running machine, the
       * 0x03s of its late tail may halt it. */
      {
         int complete = (hashAt >= 0 && hashAt + 3 <= gdbRxLen);
         int frameEnd = complete ? hashAt + 3 : gdbRxLen;
         int intrAt   = -1;

         for (i = dollarAt + 1; i < frameEnd; i++)
         {
            if (gdbRxBuf[i] == 0x03)
            {
               intrAt = i;
               break;
            }
         }
         if (intrAt >= 0)
         {
            int binary = GDBIsBinaryPacket(gdbRxBuf + dollarAt + 1,
                                           intrAt - (dollarAt + 1));

            if (complete)
            {
               /* A binary frame goes to the decode below, which answers
                * a bad checksum with '-'. */
               if (binary ||
                   GDBDecodePacket(gdbRxBuf + dollarAt, hashAt + 3 - dollarAt,
                                   payload, (int)sizeof(payload)) >= 0)
                  intrAt = -1;
            }
            else if (binary)
            {
               if (difftime(time(NULL), gdbRxLastTime) >=
                   GDB_BINARY_STALL_SECONDS)
               {
                  LOG_INF("[GDB] dropping a stale unfinished binary "
                          "packet\n");
                  gdbRxLen = 0;
                  break;
               }
               intrAt = -1;
            }
         }
         if (intrAt >= 0)
         {
            GDBScanOutOfBand(gdbRxBuf + intrAt, 1, *resumeRequested);
            remaining = gdbRxLen - (intrAt + 1);
            memmove(gdbRxBuf, gdbRxBuf + intrAt + 1, (size_t)remaining);
            gdbRxLen = remaining;
            continue;
         }
      }

      if (hashAt < 0 || (hashAt + 2) >= gdbRxLen)
      {
         if (dollarAt > 0)
         {
            remaining = gdbRxLen - dollarAt;
            memmove(gdbRxBuf, gdbRxBuf + dollarAt, (size_t)remaining);
            gdbRxLen = remaining;
         }
         break;
      }

      payLen = GDBDecodePacket(gdbRxBuf + dollarAt, hashAt + 3 - dollarAt,
                               payload, (int)sizeof(payload));

      if (payLen >= 0)
      {
         int wasAckMode = !gdbSession.noAckMode;
         int replyLen, encLen;
         int myResume = 0, myStep = 0;

         if (wasAckMode)
            GDBSockSend("+", 1);

         /* `?` while the machine runs (a client attaching to a running
          * core, or racing its own resume): halt it, and let the stop
          * reply GDBHalt() sends be the answer. Answering S05 while the
          * machine kept running made the client's idea of "stopped" a
          * fiction -- its next 'c' sat unread until some later halt and
          * resumed THAT one, and the two stop replies desynchronised it. */
         if (payLen == 1 && payload[0] == '?' &&
             (gdbHaltedTarget < 0 || *resumeRequested))
         {
            GDBAsyncHaltRequest(GDB_STOP_USER);
            replyLen = -1;
         }
         else
            replyLen = GDBHandlePacket(&gdbSession, payload, payLen,
                                       reply, (int)sizeof(reply),
                                       &myResume, &myStep);

         /* RSP: an EMPTY packet ("$#00") is how a stub says "I do not
          * implement this".  Silence is not the same thing -- the client
          * waits for a reply that never comes, which is what hung LLDB's
          * attach.  GDBHandlePacket() returning 0 means exactly that,
          * EXCEPT for c/s/vCont, which also return 0 but set myResume:
          * there the next packet the client should see is the stop reply
          * once the machine halts, not an empty one now. */
         if (replyLen > 0)
         {
            encLen = GDBEncodePacket(reply, replyLen, encoded,
                                     (int)sizeof(encoded));
            if (encLen > 0)
               GDBSockSend(encoded, encLen);
         }
         else if (replyLen == 0 && !myResume &&
                  gdbSession.detachRequested != GDB_END_NOREPLY)
         {
            GDBSockSend("$#00", 4);
         }

         /* D / vKill / k: the client is done.  Reply (already sent
          * above, except 'k' which has none), then end the session
          * WITHOUT touching the emulator: disarm everything, close only
          * this client (the listener stays, so a reconnect works) and
          * report "disconnected" so a parked GDBHalt() resumes -- the
          * same outcome as the client's socket dying, but clean. */
         if (gdbSession.detachRequested)
         {
            gdbSession.detachRequested = 0;
            GDBSockDropClient();
            gdbRxLen = 0;
            gdbClientWasPresent = 0;
            GDBTargetClientGone();
            LOG_INF("[GDB] client detached\n");
            return 1;
         }

         if (myResume)
         {
            *resumeRequested = 1;
            *resumeIsStep     = myStep;
         }
      }
      else if (payLen == -2 && !gdbSession.noAckMode)
      {
         /* Checksum mismatch: ask the client to retransmit. */
         GDBSockSend("-", 1);
      }

      consumed  = hashAt + 3;
      remaining = gdbRxLen - consumed;
      memmove(gdbRxBuf, gdbRxBuf + consumed, (size_t)remaining);
      gdbRxLen = remaining;
   }

   return 0;
}

void GDBTargetServicePoll(void)
{
   int resumeRequested = 0, resumeIsStep = 0;

   /* Not halted: a 'c' has nothing to resume (the machine already runs;
    * the client gets its stop reply at the next breakpoint or ^C), so it
    * is dropped rather than left to leak into a future halt.  A 's' is
    * different: a client that attached to a running machine believes it
    * is stopped (`?` says so) and its first `stepi` would otherwise wait
    * forever.  Arm the selected processor's one-shot so it halts before
    * its next instruction -- "step" from a running machine is "stop
    * where you are". */
   if (GDBPumpOnce(&resumeRequested, &resumeIsStep))
      return;
   if (resumeRequested && resumeIsStep)
      GDBArmClientStep(GDBSessionStepTarget(&gdbSession));
   GDBStepStopWait();

   /* ^C / `?` (or a step of a 68K in STOP) whose one-shot has not fired
    * for GDB_ASYNC_HALT_FRAMES frames (a 68K in STOP never reaches its
    * hook): halt here, between frames, where every processor sits on an
    * instruction boundary. */
   if (gdbAsyncHaltPending && ++gdbAsyncHaltFrames >= GDB_ASYNC_HALT_FRAMES)
   {
      gdbBp[GDB_TGT_68K].oneShot       = 0;
      gdbBp[GDB_TGT_68K].oneShotClient = 0;
      gdbBp[GDB_TGT_68K].oneShotApp    = 0;
      GDBRecomputeArmed(GDB_TGT_68K);
      GDBHalt(GDB_TGT_68K, gdbAsyncHaltReason, m68k_get_reg(NULL, M68K_REG_PC));
   }
}

int GDBSockHasClientAttachEvent(void)
{
   if (!gdbClientAttachEventPending)
      return 0;
   gdbClientAttachEventPending = 0;
   return 1;
}

void GDBTargetSetHaltTimeout(int seconds)
{
   gdbHaltTimeoutSeconds = seconds;
}

void GDBTargetArmWaitAtBoot(void)
{
   gdbBp[GDB_TGT_68K].oneShot       = 1;
   gdbBp[GDB_TGT_68K].oneShotReason = GDB_STOP_USER;
   gdbBp[GDB_TGT_68K].oneShotClient = 0;
   gdbBp[GDB_TGT_68K].oneShotApp    = 0;
   GDBRecomputeArmed(GDB_TGT_68K);
}

void GDBTargetSetDebugHost(const struct vj_debug_host *h)
{
   gdbDbgHost = h;
}

const struct vj_debug_host *GDBTargetGetDebugHost(void)
{
   return gdbDbgHost;
}

/* Socket-less initialisation of the per-target tables (the part of
 * GDBTargetOpen() that does not need a listener): without it the PC
 * cache holds zeros, which would read as "breakpoint at $000000". Run
 * once per content load; GDBTargetClose() re-arms the latch. */
void GDBTargetEnsureTables(void)
{
   if (gdbTablesReady)
      return;
   GDBTargetResetState();
   gdbTablesReady = 1;
}

int GDBTargetBreakSet(int target, unsigned int addr)
{
   if (target < 0 || target >= GDB_NUM_TARGETS)
      return -1;
   GDBTargetEnsureTables();
   return GDBInsertExecBp(target, addr, GDB_BP_OWN_APP);
}

int GDBTargetBreakClear(int target, unsigned int addr)
{
   if (target < 0 || target >= GDB_NUM_TARGETS)
      return -1;
   GDBTargetEnsureTables();
   return GDBRemoveExecBp(target, addr, GDB_BP_OWN_APP);
}

/* Arms a halt on the target's very next instruction (monitor halt, the
 * gdb_wait boot halt and the app's "break now" share this one-shot). */
void GDBTargetHaltNext(int target)
{
   if (target < 0 || target >= GDB_NUM_TARGETS)
      return;
   GDBTargetEnsureTables();
   gdbBp[target].oneShot       = 1;
   gdbBp[target].oneShotReason = GDB_STOP_USER;
   gdbBp[target].oneShotClient = 0;
   gdbBp[target].oneShotApp    = 0;
   GDBRecomputeArmed(target);
}

int GDBTargetWatchSet(unsigned int addr, unsigned int len, int mask)
{
   if (!(mask & 3) || len == 0 || addr > 0x00FFFFFFu || len > 0x01000000u - addr)
      return -1;
   GDBTargetEnsureTables();
   if (gdbWatchArmed && gdbWatchAddr == addr)
      gdbWatchKindMask = 0;   /* same address: the new kind replaces the old */
   return GDBInsertWatchMask(addr, len, mask & 3);
}

void GDBTargetWatchClear(void)
{
   gdbWatchArmed    = 0;
   gdbWatchKindMask = 0;
   bpmActive        = false;
}

int GDBTargetHaltedTarget(void)
{
   return gdbHaltedTarget;
}

int GDBTargetHaltReason(void)
{
   return gdbHaltReason;
}

void GDBHalt(int target, int reason, unsigned int pc)
{
   time_t startTime;
   char stopMsg[32];
   char encoded[48];
   int encLen;
   int effectiveReason;
   int wasAsync;
   int hostVerdict = VJ_DBG_RESUME_NONE;

   if (target < 0 || target >= GDB_NUM_TARGETS)
      return;

   /* Nobody to resume us (no TCP client socket and no app attached): never
    * block.  Reachable only through a stale one-shot; drop it. */
   if (!gdbSocketOpen && !gdbDbgHost)
   {
      gdbBp[target].oneShot       = 0;
      gdbBp[target].oneShotClient = 0;
      gdbBp[target].oneShotApp    = 0;
      GDBRecomputeArmed(target);
      return;
   }

   effectiveReason = (reason == GDB_STOP_BREAKPOINT) ? gdbLastReason[target] : reason;
   /* A ^C / `?` halt freezes the machine for the client's sake: whichever
    * processor it caught, it is not news worth a console line. */
   wasAsync = gdbAsyncHaltPending && target == GDB_TGT_68K &&
              (effectiveReason == GDB_STOP_INTERRUPT || effectiveReason == GDB_STOP_USER);
   gdbAsyncHaltPending = 0;
   gdbHaltedTarget = target;
   gdbHaltReason   = effectiveReason;
   startTime = time(NULL);

   LOG_INF("[GDB] halt: target=%d reason=%d pc=$%06X\n", target, effectiveReason, pc);

   if (gdbSocketOpen)
   {
      /* gdb only knows one thread (qfThreadInfo reports thread 1 and
       * one tdesc covers the whole connection): thread 1 is whichever
       * processor `monitor target` selected (the 68K by default), and a
       * stop reply naming thread 2/3 would make gdb fetch the 136-byte
       * RISC register file with the 68K layout and error out.  So a halt
       * of another processor is reported as a stop of thread 1 -- the
       * whole machine is frozen right there -- plus a console line saying
       * which core it really was; inspect it with `monitor regs gpu|dsp`
       * (or select it with `monitor target` and reconnect). */
      if (target != gdbSession.selTarget && !wasAsync)
      {
         static const char *const names[GDB_NUM_TARGETS] = { "68K", "GPU", "DSP" };
         static const char *const lower[GDB_NUM_TARGETS] = { "", " gpu", " dsp" };
         char note[96];
         char hexNote[220];
         int noteLen, hexLen;

         noteLen = sprintf(note, "%s halted at $%06X -- see monitor regs%s\n",
                           names[target], pc, lower[target]);
         hexNote[0] = 'O';
         hexLen = GDBHexEncodeNote(note, noteLen, hexNote + 1, (int)sizeof(hexNote) - 1);
         if (hexLen > 0)
         {
            char enc2[240];
            int e2 = GDBEncodePacket(hexNote, hexLen + 1, enc2, (int)sizeof(enc2));

            if (e2 > 0)
               GDBSockSend(enc2, e2);
         }
      }
      encLen = GDBFormatStopReply(effectiveReason, stopMsg, (int)sizeof(stopMsg));
      if (encLen > 0)
         encLen = GDBEncodePacket(stopMsg, encLen, encoded, (int)sizeof(encoded));
      if (encLen > 0)
         GDBSockSend(encoded, encLen);
      GDBDisarmClientOneShots();
   }

   for (;;)
   {
      int resumeRequested = 0, resumeIsStep = 0;

      if (gdbSocketOpen && GDBPumpOnce(&resumeRequested, &resumeIsStep))
         break;   /* client disconnected -- GDBTargetClientGone() already ran */

      if (resumeRequested)
      {
         if (resumeIsStep)
         {
            /* The processor the client is debugging (monitor target), which
             * need not be the one that halted: stepping the GPU from a 68K
             * breakpoint halts it before its next instruction. A ^C sent
             * right behind the 's' (already armed by the pump) wins. */
            GDBArmClientStep(GDBSessionStepTarget(&gdbSession));
         }
         break;
      }

      /* The app's debug interface: one nested UI frame per call.  Either
       * side (socket or host) may resume the machine; whoever answers
       * first wins. */
      if (gdbDbgHost && gdbDbgHost->halt_pump)
      {
         hostVerdict = gdbDbgHost->halt_pump(gdbDbgHost->user, target, pc);
         if (hostVerdict == VJ_DBG_RESUME_STEP)
         {
            gdbBp[target].oneShot       = 1;
            gdbBp[target].oneShotReason = GDB_STOP_STEP;
            gdbBp[target].oneShotClient = 0;
            gdbBp[target].oneShotApp    = 0;
            GDBRecomputeArmed(target);
            break;
         }
         if (hostVerdict == VJ_DBG_RESUME_CONTINUE || hostVerdict == VJ_DBG_RESUME_DETACH)
            break;
      }
      else if (!gdbSocketOpen)
         break;   /* the host went away mid-halt (detached from inside the pump) */

      if (gdbHaltTimeoutSeconds > 0 &&
          (int)difftime(time(NULL), startTime) >= gdbHaltTimeoutSeconds)
      {
         LOG_WRN("[GDB] halt-timeout (%ds) with no continue -- auto-resuming "
                 "(breakpoints stay armed; expect this to repeat if the same "
                 "PC is hit again)\n", gdbHaltTimeoutSeconds);
         break;
      }

      GDBSleepMs(2);
   }

   gdbHaltedTarget = -1;
   gdbHaltReason   = -1;
}

/* keepOwners: breakpoint owners whose slots survive (0 = drop them all). */
static void GDBResetStateKeeping(unsigned int keepOwners)
{
   int t;

   for (t = 0; t < GDB_NUM_TARGETS; t++)
   {
      int i;

      gdbBp[t].count    = 0;
      gdbBp[t].oneShot  = 0;
      gdbBp[t].oneShotClient = 0;
      gdbBp[t].oneShotApp    = 0;
      for (i = 0; i < GDB_MAX_BP; i++)
      {
         gdbBp[t].own[i]  &= (int)keepOwners;
         gdbBp[t].used[i]  = gdbBp[t].used[i] && gdbBp[t].own[i] != 0;
         if (gdbBp[t].used[i])
            gdbBp[t].count++;
         else
            gdbBp[t].own[i] = 0;
      }
      for (i = 0; i < GDB_BP_CACHE_SIZE; i++)
         gdbBp[t].cache[i] = GDB_BP_EMPTY;
      GDBRecomputeArmed(t);
   }

   gdbWatchArmed    = 0;
   gdbWatchKindMask = 0;
   bpmActive        = false;
   gdbAsyncHaltPending = 0;
   gdbAsyncHaltFrames  = 0;

   /* A fresh client always starts in ack mode: QStartNoAckMode is
    * negotiated per connection.  Leaving this set meant the NEXT client
    * connected expecting acks and got none, and stalled. */
   gdbSession.noAckMode    = 0;

   gdbHaltedTarget         = -1;
   gdbRxLen                = 0;
   gdbClientWasPresent     = 0;
   gdbClientAttachEventPending = 0;
   gdbSession.threadG = 1;
   gdbSession.threadC = 1;
   gdbSession.stepThread = 0;
   gdbSession.detachRequested = 0;
   /* RSP mandates that every connection starts in ack mode: a new
    * client's first reply must carry the leading '+' until IT has
    * negotiated QStartNoAckMode itself. Leaving this latched from a
    * dead client makes the next client's very first qSupported reply a
    * protocol violation -- gdb/lldb block waiting for an ack that never
    * comes. This mirrors GDBSessionInit() (src/debug/gdbstub.c), which
    * only ever runs once per content load. */
   gdbSession.noAckMode = 0;
}

void GDBTargetResetState(void)
{
   GDBResetStateKeeping(0);
}

/* The RSP client went away (socket error, D, vKill, k): everything of its
 * session goes, but breakpoints the debug interface also armed stay -- an
 * attached app or vjagent session still lists them. */
void GDBTargetClientGone(void)
{
   GDBResetStateKeeping(GDB_BP_OWN_APP);
}

void GDBTargetOpen(void)
{
   GDBSessionInit(&gdbSession, GDBJaguarOps(), NULL);
   GDBSessionSetTargetOps(&gdbSession, GDB_TGT_GPU, GDBGpuOps(), NULL);
   GDBSessionSetTargetOps(&gdbSession, GDB_TGT_DSP, GDBDspOps(), NULL);
   gdbSession.sendPacket = GDBSendFramed;
   GDBTargetResetState();
   gdbTablesReady = 1;
   gdbSocketOpen  = 1;
}

void GDBTargetClose(void)
{
   GDBTargetResetState();
   gdbHaltTimeoutSeconds = 0;
   gdbSocketOpen  = 0;
   gdbTablesReady = 0;
   gdbHaltReason  = -1;
   gdbDbgHost     = NULL;
}
