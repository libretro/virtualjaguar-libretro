/*
 * test_bus_hazards.c -- bus-level hardware hazard checks and the deadlock
 * progress tracker (issue #1310).
 *
 * Drives the BusHazard* entry points directly (the same calls
 * src/core/jaguar.c and src/tom/blitter_mmio.c make) and counts the places
 * logged, so each check is pinned on both sides: it fires on its shape and
 * stays quiet on the nearby legal one, and nothing fires with the option
 * off.  Second half: CrashDetectSpinFrame, the per-processor "no progress"
 * classifier behind the "Deadlock at cycle N" line.
 *
 * Build: make TEST_EXPORTS=1 test/test_bus_hazards
 * Run:   ./test/test_bus_hazards ./virtualjaguar_libretro.so
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>

#include "../libretro-common/include/libretro.h"

/* src/core/vjag_memory.h */
enum { UNKNOWN, JAGUAR, DSP, GPU, TOM, JERRY, M68K, BLITTER, OP, DEBUGGER };
/* src/core/crash_detect.h */
enum
{
   BUS_HAZARD_DSP_LONG_STORE = 0,
   BUS_HAZARD_68K_GFLAGS,
   BUS_HAZARD_BUSHI_ACTIVE,
   BUS_HAZARD_GPU_DMAEN_ACTIVE,
   BUS_HAZARD_DSP_DMAEN,
   BUS_HAZARD_RISC_CART_READ,
   BUS_HAZARD_BLIT_NEVER_ENDS,
   BUS_HAZARD_GPU_DMAEN_SET_ACTIVE,
   BUS_HAZARD_DSP_DMAEN_SET_ACTIVE,
   BUS_HAZARD_KINDS
};
enum { CD_DL_STOPPED = 0, CD_DL_NO_ISSUE, CD_DL_STOP_INSN, CD_DL_SPIN, CD_DL_PROGRESS };
#define CD_DL_POLL_MAX 32
struct CrashDetectSpin
{
   uint32_t anchor; unsigned streak; unsigned outside; int state;
   uint32_t poll_addr[CD_DL_POLL_MAX]; uint32_t poll_val[CD_DL_POLL_MAX];
   uint8_t poll_size[CD_DL_POLL_MAX];
   unsigned poll_n; unsigned poll_more; int poll_changed;
   uint32_t lo, hi;
};
#define M68K_REG_PC 16   /* src/m68000/m68kinterface.h */
#define M68K_REG_SR 17

static void (*reset_fn)(void);
static void (*risc_fn)(uint32_t, uint32_t, unsigned, int);
static void (*m68k_fn)(uint32_t, uint32_t);
static void (*blit_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static void (*tick_fn)(void);
static unsigned (*count_fn)(unsigned);
static int (*spin_fn)(struct CrashDetectSpin *, int, int, int, uint32_t);
static void (*dsp_set_pc)(uint32_t);
static void (*gpu_set_pc)(uint32_t);
static void (*dsp_set_flags)(uint32_t);
static uint32_t *hw_hazards;
static uint32_t *dsp_ops;
static uint32_t *gpu_ops;
static uint32_t *joy_reads;
static uint16_t (*jerry_read_word)(uint32_t, uint32_t);
static uint8_t (*jerry_read_byte)(uint32_t, uint32_t);
static uint8_t (*jaguar_read_byte)(uint32_t, uint32_t);
static unsigned int (*m68k_read16)(unsigned int);
static unsigned int (*m68k_read8)(unsigned int);
static unsigned int (*m68k_disasm16)(unsigned int);
static void (*tom_exec_halfline)(uint16_t, bool);
static int (*tom_op_line_active)(void);
static void (*gpu_set_flags)(uint32_t);
static uint8_t *tom_ram;
static void (*poll_note)(struct CrashDetectSpin *, uint32_t, uint32_t, unsigned, uint32_t);
static void (*cd_init)(void);
static void (*cd_reset)(void);
static void (*cd_tick)(const uint32_t *, unsigned, unsigned);
static unsigned (*cd_fires)(void);
static int *poll_watch;
static void (*m68k_set_reg)(int, unsigned int);
static uint32_t *pc_queue;
static uint32_t *pc_qptr;
static uint8_t **main_ram;
static unsigned (*m68k_get_reg)(void *, int);
static uint32_t (*jaguar_read_long)(uint32_t, uint32_t);
static void (*gpu_write_long)(uint32_t, uint32_t, uint32_t);
static void (*gpu_write_word)(uint32_t, uint16_t, uint32_t);
static void (*dsp_write_long)(uint32_t, uint32_t, uint32_t);
static void (*state_loaded)(void);
static unsigned int (*m68k_fetch16)(unsigned int);
typedef retro_log_printf_t log_fn_t;
static log_fn_t *log_cb;

static unsigned fails;

static void expect(const char *name, unsigned kind, unsigned want)
{
   unsigned got = count_fn(kind);
   if (got != want)
   {
      fprintf(stderr, "FAIL: %s: kind %u logged %u place(s), want %u\n", name, kind, got, want);
      fails++;
   }
}

/* One DSP instruction at pc (the interpreter has advanced past it). */
static void dsp_insn(uint32_t pc)
{
   dsp_set_pc(pc + 2);
   (*dsp_ops)++;
}

static void bus_cases(void)
{
   unsigned i;

   /* Off: nothing, whatever the shapes. */
   *hw_hazards = 0;
   reset_fn();
   dsp_insn(0xF1B000);
   risc_fn(DSP, 0x001000, 4, 1);
   tick_fn();
   m68k_fn(0xF02100, 0x4000);
   blit_fn(M68K, 0, 0x00010010, 0x10, 0);
   for (i = 0; i < BUS_HAZARD_KINDS; i++)
      expect("option off", i, 0);

   *hw_hazards = 1;   /* HAZARDS_WARN */
   reset_fn();

   /* DSP long store to DRAM, then an external load: legal. */
   dsp_insn(0xF1B010);
   risc_fn(DSP, 0x001000, 4, 1);
   dsp_insn(0xF1B012);
   risc_fn(DSP, 0x002000, 4, 0);
   tick_fn();
   expect("long store then load", BUS_HAZARD_DSP_LONG_STORE, 0);

   /* ... then another store: flagged at the first store. */
   dsp_insn(0xF1B020);
   risc_fn(DSP, 0x001000, 4, 1);
   dsp_insn(0xF1B022);
   risc_fn(DSP, 0x001004, 2, 1);
   expect("long store then store", BUS_HAZARD_DSP_LONG_STORE, 1);
   /* the word store left nothing pending */
   tick_fn();
   expect("word store pends nothing", BUS_HAZARD_DSP_LONG_STORE, 1);

   /* ... and nothing after it before the frame ends. */
   dsp_insn(0xF1B030);
   risc_fn(DSP, 0x001000, 4, 1);
   tick_fn();
   expect("long store, frame ends", BUS_HAZARD_DSP_LONG_STORE, 2);

   /* The same place again: logged once. */
   dsp_insn(0xF1B030);
   risc_fn(DSP, 0x001000, 4, 1);
   tick_fn();
   expect("same place once", BUS_HAZARD_DSP_LONG_STORE, 2);

   /* JaguarWriteLong's two word halves (same instruction) are one store;
    * JERRY's own space is not the external bus. */
   dsp_insn(0xF1B040);
   risc_fn(DSP, 0x001000, 4, 1);
   risc_fn(DSP, 0x001000, 2, 1);
   risc_fn(DSP, 0x001002, 2, 1);
   risc_fn(DSP, 0xF1A100, 4, 1);
   dsp_insn(0xF1B042);
   risc_fn(DSP, 0x003000, 2, 0);
   tick_fn();
   expect("split halves, JERRY space", BUS_HAZARD_DSP_LONG_STORE, 2);

   /* A long store to TOM or cartridge space crosses JERRY's 16-bit bus
    * too (#1318 review, round 5): checked like DRAM.  Its two word halves
    * (JaguarWriteLong splits a long outside DRAM) are the same store. */
   dsp_insn(0xF1B050);
   risc_fn(DSP, 0xF02114, 4, 1);
   risc_fn(DSP, 0xF02114, 2, 1);
   risc_fn(DSP, 0xF02116, 2, 1);
   tick_fn();
   expect("store to TOM", BUS_HAZARD_DSP_LONG_STORE, 3);
   dsp_insn(0xF1B046);
   risc_fn(DSP, 0x800100, 4, 1);
   risc_fn(DSP, 0x800100, 2, 1);
   risc_fn(DSP, 0x800102, 2, 1);
   dsp_insn(0xF1B048);
   risc_fn(DSP, 0x800104, 4, 1);
   expect("cartridge store then store", BUS_HAZARD_DSP_LONG_STORE, 4);
   /* the second one, then a load: legal */
   dsp_insn(0xF1B04A);
   risc_fn(DSP, 0x800200, 2, 0);
   tick_fn();
   expect("cartridge store then load", BUS_HAZARD_DSP_LONG_STORE, 4);

   /* Not one to unpopulated $200000-$7FFFFF: JaguarWriteLong discards it,
    * nothing reaches DRAM (#1318 review). */
   dsp_insn(0xF1B054);
   risc_fn(DSP, 0x300000, 4, 1);
   tick_fn();
   dsp_insn(0xF1B056);
   risc_fn(DSP, 0x7FFFFC, 4, 1);
   dsp_insn(0xF1B058);
   risc_fn(DSP, 0x200000, 4, 1);
   tick_fn();
   expect("store to unpopulated space", BUS_HAZARD_DSP_LONG_STORE, 4);
   /* The last DRAM long still counts. */
   dsp_insn(0xF1B05A);
   risc_fn(DSP, 0x1FFFFC, 4, 1);
   tick_fn();
   expect("store to the last DRAM long", BUS_HAZARD_DSP_LONG_STORE, 5);

   /* A savestate loaded after a long store: the store belongs to the run
    * before the load, nothing is reported for it (#1318 review). */
   dsp_insn(0xF1B05C);
   risc_fn(DSP, 0x001100, 4, 1);
   state_loaded();
   tick_fn();
   expect("store, then savestate load", BUS_HAZARD_DSP_LONG_STORE, 5);

   /* DSP DMAEN: any external access. */
   dsp_set_flags(0x8000);
   dsp_insn(0xF1B060);
   risc_fn(DSP, 0x004000, 4, 0);
   dsp_set_flags(0);
   dsp_insn(0xF1B062);
   risc_fn(DSP, 0x004000, 4, 0);
   expect("DSP DMAEN", BUS_HAZARD_DSP_DMAEN, 1);

   /* 68000 reads of G_FLAGS, and of G_MTXC next to it. */
   m68k_fn(0xF02100, 0x4000);
   m68k_fn(0xF02102, 0x4000);
   m68k_fn(0xF02104, 0x4010);
   expect("68K G_FLAGS", BUS_HAZARD_68K_GFLAGS, 1);

   /* Phrase-mode 4bpp fill (never ends) vs the same at 8bpp. */
   blit_fn(M68K, 0x00000000, 0x00010010, 2u << 3, 0);
   blit_fn(GPU, 0x00000000, 0x00010010, 3u << 3, 0);
   expect("never-ending blit", BUS_HAZARD_BLIT_NEVER_ENDS, 1);

   /* BUSHI with the display not active (no OP pass has run): quiet. */
   blit_fn(M68K, 0x20000000, 0x00010010, 4u << 3, 0);
   expect("BUSHI, display inactive", BUS_HAZARD_BUSHI_ACTIVE, 0);

   /* Cartridge reads: none before play, then a data read flags and an
    * instruction fetch at the PC does not. */
   gpu_set_pc(0xF03102);
   risc_fn(GPU, 0x800100, 4, 0);
   expect("cart read during boot", BUS_HAZARD_RISC_CART_READ, 0);
   for (i = 0; i < 60; i++)
      tick_fn();   /* 68K PC (0 here) is outside the boot ROM */
   risc_fn(GPU, 0x800100, 4, 0);
   expect("cart data read", BUS_HAZARD_RISC_CART_READ, 1);
   gpu_set_pc(0x802000);
   risc_fn(GPU, 0x802000, 2, 0);   /* fetch */
   gpu_set_pc(0x802002);
   risc_fn(GPU, 0x802002, 2, 0);   /* MOVEI immediate, first word */
   risc_fn(GPU, 0x802004, 2, 0);   /* MOVEI immediate, second word */
   expect("cart fetch", BUS_HAZARD_RISC_CART_READ, 1);
   /* Data next to the code: a word just behind the PC (the instruction
    * running reads it as data, it was fetched before) and a long or a
    * word just past the MOVEI immediate are data reads (#1318 review). */
   gpu_set_pc(0x803002);
   risc_fn(GPU, 0x803000, 2, 0);   /* load of the word at PC - 2 */
   expect("cart data at PC - 2", BUS_HAZARD_RISC_CART_READ, 2);
   gpu_set_pc(0x804002);
   risc_fn(GPU, 0x804006, 2, 0);   /* PC + 4 */
   expect("cart data at PC + 4", BUS_HAZARD_RISC_CART_READ, 3);
   gpu_set_pc(0x805002);
   risc_fn(GPU, 0x805002, 1, 0);   /* byte load at the PC: not a fetch */
   expect("cart byte at PC", BUS_HAZARD_RISC_CART_READ, 4);
}

/* TOM register, big-endian, straight into tomRam8 (offset from $F00000). */
static void tom_set16(unsigned off, uint16_t v)
{
   tom_ram[off] = (uint8_t)(v >> 8);
   tom_ram[off + 1] = (uint8_t)v;
}

/* Run one odd halfline: TOMExecHalfline returns before the OP pass on odd
 * halflines, so this only updates HC and the display-active flag. */
static int active_at(uint16_t halfline)
{
   tom_exec_halfline(halfline, false);
   return tom_op_line_active();
}

/* The active-display flag the BUSHI / GPU DMAEN checks read follows the
 * OP window on odd halflines too, where a window can begin or end
 * (#1318 review), and the two checks fire inside it. */
static void display_cases(void)
{
   tom_set16(0x3E, 523);   /* VP */
   tom_set16(0x46, 25);    /* VDB: odd */
   tom_set16(0x48, 511);   /* VDE: odd */

   if (active_at(23) || !active_at(25) || !active_at(509) || active_at(511))
   {
      fprintf(stderr, "FAIL: OP window on odd halflines: 23=%d 25=%d 509=%d 511=%d\n",
              active_at(23), active_at(25), active_at(509), active_at(511));
      fails++;
   }

   *hw_hazards = 1;
   reset_fn();
   active_at(25);
   gpu_set_pc(0xF03202);
   gpu_set_flags(0x8000);            /* DMAEN */
   risc_fn(GPU, 0x001000, 4, 0);
   gpu_set_flags(0);
   gpu_set_pc(0xF03212);
   risc_fn(GPU, 0x001000, 4, 0);     /* DMAEN clear: legal */
   expect("GPU DMAEN, display active", BUS_HAZARD_GPU_DMAEN_ACTIVE, 1);
   /* B_CMD bit 29 is BUSHI (docs/jtrm-blitter.md); bit 26 is BCOMPEN. */
   blit_fn(GPU, 0x20000000, 0x00010010, 4u << 3, 0);
   blit_fn(M68K, 0x04000000, 0x00010010, 4u << 3, 0);
   expect("BUSHI, display active", BUS_HAZARD_BUSHI_ACTIVE, 1);

   active_at(23);
   gpu_set_pc(0xF03222);
   gpu_set_flags(0x8000);
   risc_fn(GPU, 0x001000, 4, 0);
   gpu_set_flags(0);
   expect("GPU DMAEN, display inactive", BUS_HAZARD_GPU_DMAEN_ACTIVE, 1);
   *hw_hazards = 0;
}

/* Last 68000 PC the bus checks name (pcQueue[pcQPtr - 1]). */
static void m68k_at(uint32_t pc)
{
   pc_queue[(*pc_qptr - 1) & 0x3FF] = pc;
}

/* The write that sets DMAEN in G_FLAGS / D_FLAGS during active display is
 * reported by itself, with no external access after it (#1318 review):
 * through the real GPUWriteLong / DSPWriteLong register paths, a clear ->
 * set transition only, once per place, not outside the window, not for a
 * debugger, and not with the option off. */
static void dmaen_write_cases(void)
{
   *hw_hazards = 0;
   reset_fn();
   active_at(25);
   gpu_set_flags(0);
   m68k_at(0x004000);
   gpu_write_long(0xF02100, 0x8000, M68K);
   gpu_set_flags(0);
   expect("G_FLAGS DMAEN write, option off", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 0);

   *hw_hazards = 1;
   reset_fn();

   /* 68000 sets it during active display: one place.  The low word of a
    * long write is where DMAEN lives (the high word first is quiet). */
   active_at(25);
   gpu_set_flags(0);
   m68k_at(0x004000);
   gpu_write_word(0xF02100, 0x0000, M68K);
   gpu_write_word(0xF02102, 0x8000, M68K);
   expect("G_FLAGS DMAEN set by 68K, active", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 1);
   /* Already set: no transition, nothing new (other PC). */
   m68k_at(0x004010);
   gpu_write_long(0xF02100, 0x8000, M68K);
   expect("G_FLAGS DMAEN already set", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 1);
   /* Same place again after a clear: logged once. */
   gpu_set_flags(0);
   m68k_at(0x004000);
   gpu_write_long(0xF02100, 0x8000, M68K);
   expect("G_FLAGS DMAEN same place once", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 1);
   /* A write leaving DMAEN clear is legal. */
   gpu_set_flags(0);
   m68k_at(0x004020);
   gpu_write_long(0xF02100, 0x0020, M68K);
   expect("G_FLAGS write, DMAEN clear", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 1);
   /* The GPU setting it in its own G_FLAGS: a second place. */
   gpu_set_flags(0);
   gpu_set_pc(0xF03302);
   gpu_write_long(0xF02100, 0x8000, GPU);
   expect("G_FLAGS DMAEN set by GPU, active", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 2);
   /* A debugger poke is not the program. */
   gpu_set_flags(0);
   gpu_write_long(0xF02100, 0x8000, DEBUGGER);
   expect("G_FLAGS DMAEN set by debugger", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 2);
   /* Outside the OP window: legal. */
   active_at(23);
   gpu_set_flags(0);
   m68k_at(0x004030);
   gpu_write_long(0xF02100, 0x8000, M68K);
   expect("G_FLAGS DMAEN set, inactive", BUS_HAZARD_GPU_DMAEN_SET_ACTIVE, 2);
   gpu_set_flags(0);
   /* None of these was an external GPU access. */
   expect("no GPU access check", BUS_HAZARD_GPU_DMAEN_ACTIVE, 0);

   /* D_FLAGS: the 68000 sets it during active display; not outside. */
   active_at(25);
   dsp_set_flags(0);
   m68k_at(0x005000);
   dsp_write_long(0xF1A100, 0x8000, M68K);
   expect("D_FLAGS DMAEN set by 68K, active", BUS_HAZARD_DSP_DMAEN_SET_ACTIVE, 1);
   dsp_set_flags(0);
   active_at(23);
   m68k_at(0x005010);
   dsp_write_long(0xF1A100, 0x8000, M68K);
   expect("D_FLAGS DMAEN set, inactive", BUS_HAZARD_DSP_DMAEN_SET_ACTIVE, 1);
   dsp_set_flags(0);
   expect("no DSP access check", BUS_HAZARD_DSP_DMAEN, 0);
   *hw_hazards = 0;
}

/* The deadlock report's pad-poll counter counts the program's reads of
 * JOYSTICK/JOYBUTS, through the real read paths, and not a debugger's or
 * the 68000 disassembler's (#1318 review). */
static void pad_read_case(const char *name, uint32_t before, uint32_t want)
{
   uint32_t got = *joy_reads - before;
   if (got != want)
   {
      fprintf(stderr, "FAIL: %s: pad read counter moved by %u, want %u\n",
              name, (unsigned)got, (unsigned)want);
      fails++;
   }
}

static void pad_cases(void)
{
   uint32_t n;

   n = *joy_reads; m68k_read16(0xF14000);            pad_read_case("68K word", n, 1);
   n = *joy_reads; m68k_read16(0xF14002);            pad_read_case("68K JOYBUTS", n, 1);
   n = *joy_reads; jerry_read_word(0xF14000, GPU);   pad_read_case("GPU word", n, 1);
   n = *joy_reads; jerry_read_byte(0xF14001, DSP);   pad_read_case("DSP byte", n, 1);
   n = *joy_reads; m68k_disasm16(0xF14000);          pad_read_case("68K disassembler", n, 0);
   n = *joy_reads; jaguar_read_byte(0xF14000, DEBUGGER); pad_read_case("debugger byte", n, 0);
   n = *joy_reads; jerry_read_word(0xF14002, DEBUGGER);  pad_read_case("debugger word", n, 0);
   /* and a real 68000 read right after a disassembler one still counts */
   n = *joy_reads; m68k_read16(0xF14000);            pad_read_case("68K after disasm", n, 1);
}

static void spin_cases(void)
{
   struct CrashDetectSpin s;
   unsigned i, idle;

   /* A tight loop: idle every frame, streak grows. */
   memset(&s, 0, sizeof(s));
   s.state = CD_DL_PROGRESS;
   idle = 0;
   for (i = 0; i < 400; i++)
      idle += (unsigned)spin_fn(&s, 1, 1, 0, 0xF03100 + (i & 7) * 2);
   if (idle != 400 || s.state != CD_DL_SPIN || s.streak != 400)
   {
      fprintf(stderr, "FAIL: spin loop: idle %u state %d streak %u\n", idle, s.state, s.streak);
      fails++;
   }

   /* An ISR caught at the frame edge now and then: still a spin. */
   for (i = 0; i < 40; i++)
      spin_fn(&s, 1, 1, 0, (i % 10 == 0) ? 0x004000 : 0xF03104);
   if (s.state != CD_DL_SPIN || s.streak < 400)
   {
      fprintf(stderr, "FAIL: spin with outliers: state %d streak %u\n", s.state, s.streak);
      fails++;
   }

   /* A program moving about: progress. */
   memset(&s, 0, sizeof(s));
   s.state = CD_DL_PROGRESS;
   idle = 0;
   for (i = 0; i < 100; i++)
      idle += (unsigned)spin_fn(&s, 1, 1, 0, 0x4000 + i * 0x100);
   if (idle > 50 || s.streak > 2)
   {
      fprintf(stderr, "FAIL: progressing program: idle %u streak %u\n", idle, s.streak);
      fails++;
   }

   /* Stopped, no instruction issued, STOP. */
   memset(&s, 0, sizeof(s));
   for (i = 0; i < 5; i++)
      spin_fn(&s, 0, 0, 0, 0xF03000);
   if (s.state != CD_DL_STOPPED || s.streak != 5)
   {
      fprintf(stderr, "FAIL: stopped: state %d streak %u\n", s.state, s.streak);
      fails++;
   }
   spin_fn(&s, 1, 0, 0, 0xF03000);
   if (s.state != CD_DL_NO_ISSUE || s.streak != 1)
   {
      fprintf(stderr, "FAIL: no issue: state %d streak %u\n", s.state, s.streak);
      fails++;
   }
   spin_fn(&s, 1, 1, 1, 0x4000);
   if (s.state != CD_DL_STOP_INSN || s.streak != 1)
   {
      fprintf(stderr, "FAIL: STOP: state %d streak %u\n", s.state, s.streak);
      fails++;
   }

   /* What a spinning loop reads (#1318 review): kept from inside the
    * window only, a new value marks it changed, the table caps. */
   memset(&s, 0, sizeof(s));
   s.state = CD_DL_PROGRESS;
   spin_fn(&s, 1, 1, 0, 0x4000);
   spin_fn(&s, 1, 1, 0, 0x4004);
   poll_note(&s, 0x4002, 0x1000, 2, 7);
   poll_note(&s, 0x4002, 0x1000, 2, 7);
   poll_note(&s, 0x9000, 0x2000, 2, 1);   /* an interrupt handler's read */
   if (s.poll_n != 1 || s.poll_addr[0] != 0x1000 || s.poll_val[0] != 7 || s.poll_changed)
   {
      fprintf(stderr, "FAIL: poll note: n %u addr %X val %u changed %d\n",
              s.poll_n, (unsigned)s.poll_addr[0], (unsigned)s.poll_val[0], s.poll_changed);
      fails++;
   }
   poll_note(&s, 0x4002, 0x1000, 2, 8);
   if (!s.poll_changed || s.poll_val[0] != 8)
   {
      fprintf(stderr, "FAIL: poll change not seen\n");
      fails++;
   }
   /* A fifth address whose value changes is seen, though the report
    * names only four (#1318 review). */
   s.poll_changed = 0;
   for (i = 0; i < 3; i++)
      poll_note(&s, 0x4002, 0x3000 + i * 4, 2, 0);
   poll_note(&s, 0x4002, 0x3100, 2, 1);
   poll_note(&s, 0x4002, 0x1000, 2, 8);
   for (i = 0; i < 3; i++)
      poll_note(&s, 0x4002, 0x3000 + i * 4, 2, 0);
   if (s.poll_changed)
   {
      fprintf(stderr, "FAIL: poll change seen with no value changed\n");
      fails++;
   }
   poll_note(&s, 0x4002, 0x3100, 2, 2);
   if (!s.poll_changed)
   {
      fprintf(stderr, "FAIL: change of the fifth polled address not seen\n");
      fails++;
   }
   for (i = 0; i < 40; i++)
      poll_note(&s, 0x4002, 0x3000 + i * 4, 2, 0);
   /* 0x1000, 0x3100 and 0x3000.. already kept: 40 + 2 addresses */
   if (s.poll_n != CD_DL_POLL_MAX || s.poll_more != 1)
   {
      fprintf(stderr, "FAIL: poll table cap: n %u more %u\n", s.poll_n, s.poll_more);
      fails++;
   }
   /* Past the table: a flag, not a count of reads (#1318 review, round 5). */
   for (i = 0; i < 10; i++)
      poll_note(&s, 0x4002, 0x3100 + 0x400, 2, 0);
   if (s.poll_more != 1)
   {
      fprintf(stderr, "FAIL: repeated read past the table counted: more %u\n", s.poll_more);
      fails++;
   }
   /* Leaving the window (progress) forgets it all. */
   for (i = 0; i < 4; i++)
      spin_fn(&s, 1, 1, 0, 0x8000 + i * 0x1000);
   if (s.poll_n || s.poll_changed)
   {
      fprintf(stderr, "FAIL: poll table kept after progress: n %u\n", s.poll_n);
      fails++;
   }
   /* Not spinning: nothing kept. */
   memset(&s, 0, sizeof(s));
   spin_fn(&s, 0, 0, 0, 0xF03000);
   poll_note(&s, 0xF03000, 0x1000, 2, 1);
   if (s.poll_n)
   {
      fprintf(stderr, "FAIL: poll kept while stopped\n");
      fails++;
   }
}

/* The whole deadlock report through CrashDetectFrameTick, with the 68000
 * spinning at $4000 and the GPU and DSP stopped (never started), on a
 * frozen picture.  Each frame the loop reads DRAM $1000 through the real
 * 68000 read path.  A value that never changes is a deadlock; one an
 * interrupt keeps bumping (a frame counter) is a healthy wait and must not
 * be reported (#1318 review). */
/* frames of the loop at $4000 reading the word at addr (bump: its value
 * moves every frame).  fetch: the read is the 68000's instruction fetch
 * (m68k_fetch_16), not data.  present 0: presentation skipped (fb NULL).
 * pad: the program reads the pad every frame.  Returns 1 if the watch was
 * seen armed. */
static int dl_frames(unsigned frames, uint32_t addr, int bump, int fetch,
                     int present, int pad, uint16_t *seen)
{
   static const uint32_t fb[64];
   unsigned f;
   uint16_t v;
   int watched = 0;

   for (f = 0; f < frames; f++)
   {
      pc_queue[(*pc_qptr - 1) & 0x3FF] = 0x4000;   /* instruction running */
      v = (uint16_t)(fetch ? m68k_fetch16(addr) : m68k_read16(addr));
      if (seen && v != (((*main_ram)[addr] << 8) | (*main_ram)[addr + 1]))
         *seen = v;                                /* value differs: bug */
      if (*poll_watch)
         watched = 1;
      if (bump)
         (*main_ram)[addr + 1]++;
      if (pad)
         (*joy_reads)++;
      cd_tick(present ? fb : NULL, 8, 8);
   }
   return watched;
}

static unsigned run_deadlock(int bump, unsigned frames, uint16_t *seen)
{
   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   m68k_set_reg(M68K_REG_PC, 0x4000);
   cd_reset();
   if (!dl_frames(frames, 0x1000, bump, 0, 1, 0, seen) && cd_fires() == 0 && !bump)
   {
      fprintf(stderr, "FAIL: deadlock watch never armed\n");
      fails++;
   }
   return cd_fires();
}

static void want_fires(const char *name, unsigned want)
{
   if (cd_fires() != want)
   {
      fprintf(stderr, "FAIL: %s: %u deadlock report(s), want %u\n", name, cd_fires(), want);
      fails++;
   }
}

/* The deadlock line, captured through the core's log callback, and how
 * many were logged; and the hazard table's cap notice. */
static char dl_line[1024];
static unsigned dl_lines;
static char cap_line[1024];

static void capture_log(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   char line[1024];
   (void)level;
   va_start(ap, fmt);
   vsnprintf(line, sizeof(line), fmt, ap);
   va_end(ap);
   if (strncmp(line, "[CRASH-DETECT] deadlock", 23) == 0)
   {
      memcpy(dl_line, line, sizeof(dl_line));
      dl_lines++;
   }
   else if (strncmp(line, "[hazard] ", 9) == 0 && strstr(line, "places logged"))
      memcpy(cap_line, line, sizeof(cap_line));
}

/* A loop reading more addresses than the table keeps (#1318 review,
 * round 5): 32 kept, then one more address read five times a frame.  The
 * line must not count those reads as addresses: "and over 28 more", not
 * "and 328 more". */
static void poll_overflow_case(void)
{
   static const uint32_t fb[64];
   unsigned f, i;

   *log_cb = capture_log;
   dl_line[0] = 0;
   m68k_set_reg(M68K_REG_PC, 0x4000);
   cd_reset();
   for (f = 0; f < 400; f++)
   {
      pc_queue[(*pc_qptr - 1) & 0x3FF] = 0x4000;
      for (i = 0; i < 32; i++)
         (void)m68k_read16(0x5000 + i * 2);
      for (i = 0; i < 5; i++)
         (void)m68k_read16(0x5100);
      cd_tick(fb, 8, 8);
   }
   *log_cb = NULL;
   want_fires("33 polled addresses", 1);
   if (!strstr(dl_line, "polls $005000=$") || !strstr(dl_line, " and over 28 more (unchanged)"))
   {
      fprintf(stderr, "FAIL: poll overflow line: %s\n", dl_line);
      fails++;
   }
   cd_reset();
}

static void deadlock_cases(void)
{
   uint16_t bad = 0;
   unsigned n;

   cd_init();
   n = run_deadlock(0, 400, &bad);
   if (n != 1 || bad)
   {
      fprintf(stderr, "FAIL: deadlock, value fixed: %u report(s), want 1 (read error %04X)\n", n, bad);
      fails++;
   }
   n = run_deadlock(1, 900, &bad);
   if (n != 0 || bad)
   {
      fprintf(stderr, "FAIL: healthy wait on a moving counter: %u report(s), want 0\n", n);
      fails++;
   }

   /* A savestate load re-arms a fired report (#1318 review): the frozen
    * loop after the load is reported again, once it has been watched for
    * the full window, and not before. */
   n = run_deadlock(0, 400, NULL);
   dl_frames(400, 0x1000, 0, 0, 1, 0, NULL);
   want_fires("fired report stays latched", 1);
   state_loaded();
   dl_frames(250, 0x1000, 0, 0, 1, 0, NULL);
   want_fires("after load, short of the window", 1);
   dl_frames(100, 0x1000, 0, 0, 1, 0, NULL);
   want_fires("after load, full window", 2);

   /* Skipped frames do not complete a deadlock (#1318 review): a frozen
    * picture with the program reading the pad, then a long run with the
    * presentation skipped and no progress: nothing.  Presented frames
    * after it build the window from zero. */
   cd_reset();
   dl_frames(400, 0x1000, 0, 0, 1, 1, NULL);
   want_fires("frozen picture, pad read", 0);
   dl_frames(400, 0x1000, 0, 0, 0, 0, NULL);
   want_fires("skipped frames after a frozen picture", 0);
   dl_frames(250, 0x1000, 0, 0, 1, 0, NULL);
   want_fires("presented frames after a skipped run, short", 0);
   dl_frames(100, 0x1000, 0, 0, 1, 0, NULL);
   want_fires("presented frames after a skipped run, full window", 1);

   /* A data read right next to the loop's own code counts (#1318 review):
    * a counter 4 bytes past the instruction that moves is a healthy wait.
    * The same word read as an instruction fetch is code, not a poll. */
   (*main_ram)[0x4004] = 0;
   (*main_ram)[0x4005] = 0;
   cd_reset();
   dl_frames(900, 0x4004, 1, 0, 1, 0, &bad);
   want_fires("moving data next to the code", 0);
   cd_reset();
   dl_frames(400, 0x4004, 1, 1, 1, 0, NULL);
   want_fires("moving word fetched as code", 1);
   if (bad)
   {
      fprintf(stderr, "FAIL: read through the poll watch returned %04X\n", bad);
      fails++;
   }

   /* A GPU read made through the watch returns what the plain read does. */
   *poll_watch = 1;
   (*main_ram)[0x2000] = 0xAB;
   (*main_ram)[0x2003] = 0xCD;
   if (jaguar_read_long(0x2000, GPU) != ((uint32_t)0xAB << 24 | (((*main_ram)[0x2001]) << 16)
                                         | ((*main_ram)[0x2002] << 8) | 0xCD))
   {
      fprintf(stderr, "FAIL: GPU read through the poll watch\n");
      fails++;
   }
   *poll_watch = 0;
   cd_reset();
}

/* One loop reading the same unchanged word as a byte and as a word
 * (#1318 review): $12 and $1234 are the same memory, not a value that
 * moves, so the frozen loop is still reported. */
static void mixed_width_case(void)
{
   static const uint32_t fb[64];
   unsigned f;

   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   m68k_set_reg(M68K_REG_PC, 0x4000);
   cd_reset();
   for (f = 0; f < 400; f++)
   {
      pc_queue[(*pc_qptr - 1) & 0x3FF] = 0x4000;
      (void)m68k_read8(0x1000);
      (void)m68k_read16(0x1000);
      cd_tick(fb, 8, 8);
   }
   want_fires("byte and word reads of one unchanged address", 1);
   cd_reset();
}

/* A loop longer than the window, first sampled at its start (#1318
 * follow-up): frame ends land across $4000-$4040, the read of a counter
 * an interrupt bumps sits at $4058, 88 bytes past the anchor.  The read
 * is the loop's own, so the moving value is a healthy wait, not a
 * deadlock.  A read far from every sample (an interrupt handler) is
 * still not the loop's, and neither is one 64 bytes past the last sample
 * ($4080, Qodo on #1335). */
static void long_loop_case(void)
{
   static const uint32_t fb[64];
   struct CrashDetectSpin s;
   unsigned f;

   memset(&s, 0, sizeof(s));
   s.state = CD_DL_PROGRESS;
   for (f = 0; f < 5; f++)
      spin_fn(&s, 1, 1, 0, 0x4000 + f * 0x10);
   poll_note(&s, 0x4058, 0x1000, 2, 7);
   poll_note(&s, 0x9000, 0x2000, 2, 1);   /* an interrupt handler's read */
   poll_note(&s, 0x4080, 0x3000, 2, 1);   /* a handler 64 bytes past it */
   poll_note(&s, 0x4080, 0x3000, 2, 2);
   poll_note(&s, 0x4058, 0x1000, 2, 8);
   if (s.state != CD_DL_SPIN || s.poll_n != 1 || s.poll_addr[0] != 0x1000
       || !s.poll_changed)
   {
      fprintf(stderr, "FAIL: long loop poll note: state %d n %u changed %d\n",
              s.state, s.poll_n, s.poll_changed);
      fails++;
   }

   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   cd_reset();
   for (f = 0; f < 900; f++)
   {
      m68k_set_reg(M68K_REG_PC, 0x4000 + (f % 5) * 0x10);   /* frame end */
      pc_queue[(*pc_qptr - 1) & 0x3FF] = 0x4058;            /* the read */
      (void)m68k_read16(0x1000);
      (*main_ram)[0x1001]++;
      cd_tick(fb, 8, 8);
   }
   want_fires("long loop, moving value read past the anchor's window", 0);
   cd_reset();
}

/* A 68000 loop over $4000-$4040 whose level-3 interrupt handler sits at
 * $4060, 32 bytes past the last sample and so within reach of the loop's
 * code, and reads a counter it bumps (Qodo on #1335).  Made at a higher
 * interrupt mask than the loop's, the read is the handler's and does not
 * hide the deadlock; the same read at the loop's own mask is a healthy
 * wait. */
static unsigned m68k_irq_frames(unsigned read_sr)
{
   static const uint32_t fb[64];
   unsigned f, sr;

   sr = m68k_get_reg(NULL, M68K_REG_SR);
   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   cd_reset();
   for (f = 0; f < 400; f++)
   {
      m68k_set_reg(M68K_REG_SR, 0x2000);
      m68k_set_reg(M68K_REG_PC, 0x4000 + (f % 5) * 0x10);   /* frame end */
      pc_queue[(*pc_qptr - 1) & 0x3FF] = 0x4060;            /* the read */
      m68k_set_reg(M68K_REG_SR, read_sr);
      (void)m68k_read16(0x1000);
      (*main_ram)[0x1001]++;
      m68k_set_reg(M68K_REG_SR, 0x2000);
      cd_tick(fb, 8, 8);
   }
   f = cd_fires();
   m68k_set_reg(M68K_REG_SR, sr);
   cd_reset();
   return f;
}

static void m68k_irq_read_case(void)
{
   unsigned n;

   n = m68k_irq_frames(0x2300);
   if (n != 1)
   {
      fprintf(stderr, "FAIL: 68K handler read near the loop hid a deadlock: %u reports\n", n);
      fails++;
   }
   n = m68k_irq_frames(0x2000);
   if (n != 0)
   {
      fprintf(stderr, "FAIL: 68K loop's moving read reported: %u reports\n", n);
      fails++;
   }
}

/* A GPU or DSP loop whose interrupt handler, 16 bytes away, reads a
 * counter it bumps (Qodo on #1335).  The read is made by the loop itself
 * (RISC_LOOP), by the handler with IMASK set (RISC_IMASK), or by the
 * handler's instruction still in flight behind its own IMASK-clearing
 * flags store, which has not retired (RISC_RETIRING).  Only the loop's
 * moving read is a healthy wait. */
enum { RISC_LOOP, RISC_IMASK, RISC_RETIRING };

static unsigned risc_irq_frames(uint32_t who, int mode)
{
   static const uint32_t fb[64];
   uint32_t base = (who == GPU) ? 0xF03100 : 0xF1B100;
   uint32_t flags = (who == GPU) ? 0xF02100 : 0xF1A100;
   unsigned f;

   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   m68k_set_reg(M68K_REG_PC, 0x4000);
   if (who == GPU)
   {
      gpu_set_flags(0);
      gpu_write_long(0xF02114, 1, M68K);       /* GPUGO */
   }
   else
   {
      dsp_set_flags(0);
      dsp_write_long(0xF1A114, 1, M68K);       /* DSPGO */
   }
   cd_reset();
   for (f = 0; f < 400; f++)
   {
      if (who == GPU)
      {
         gpu_set_pc(base + 0x10);
         if (mode != RISC_LOOP)
            gpu_set_flags(0x08);               /* IMASK */
         if (mode == RISC_RETIRING)
            gpu_write_long(flags, 0, GPU);     /* the handler's own store */
      }
      else
      {
         dsp_set_pc(base + 0x10);
         if (mode != RISC_LOOP)
            dsp_set_flags(0x08);
         if (mode == RISC_RETIRING)
            dsp_write_long(flags, 0, DSP);
      }
      (void)jaguar_read_long(0x1000, who);
      (*main_ram)[0x1001]++;
      if (who == GPU)
      {
         gpu_write_long(flags, 0, M68K);        /* retired, IMASK clear */
         gpu_set_pc(base);                      /* frame end */
         (*gpu_ops)++;
      }
      else
      {
         dsp_write_long(flags, 0, M68K);
         dsp_set_pc(base);
         (*dsp_ops)++;
      }
      cd_tick(fb, 8, 8);
   }
   f = cd_fires();
   if (who == GPU)
      gpu_write_long(0xF02114, 0, M68K);
   else
      dsp_write_long(0xF1A114, 0, M68K);
   cd_reset();
   return f;
}

static void risc_irq_read_case(void)
{
   static const char *const name[] = { "GPU", "DSP" };
   static const char *const what[] = { "loop's moving read reported",
                                       "handler read hid a deadlock",
                                       "read behind an unretired IMASK clear hid a deadlock" };
   uint32_t who;
   int mode;
   unsigned n, want;

   for (who = 0; who < 2; who++)
      for (mode = RISC_LOOP; mode <= RISC_RETIRING; mode++)
      {
         n = risc_irq_frames(who ? DSP : GPU, mode);
         want = (mode == RISC_LOOP) ? 0 : 1;
         if (n != want)
         {
            fprintf(stderr, "FAIL: %s %s: %u reports\n", name[who], what[mode], n);
            fails++;
         }
      }
}

/* A second deadlock that reaches its window while the log throttle still
 * holds from the first report (#1318 review) is reported once the
 * throttle allows it, not dropped for as long as it lasts. */
static void throttled_deadlock_case(void)
{
   *log_cb = capture_log;
   dl_lines = 0;
   (*main_ram)[0x1000] = 0x12;
   (*main_ram)[0x1001] = 0x34;
   m68k_set_reg(M68K_REG_PC, 0x4000);
   cd_reset();
   dl_frames(400, 0x1000, 0, 0, 1, 0, NULL);   /* first report, ~frame 300 */
   dl_frames(1, 0x1000, 0, 0, 1, 1, NULL);     /* a pad read: progress */
   dl_frames(700, 0x1000, 0, 0, 1, 0, NULL);   /* frozen again */
   *log_cb = NULL;
   if (dl_lines != 2)
   {
      fprintf(stderr, "FAIL: deadlock during the log throttle: %u line(s), want 2\n",
              dl_lines);
      fails++;
   }
   cd_reset();
}

/* The hazard table's cap notice names the processor, PC and cycle like
 * every other [hazard] line (#1318 review). */
static void cap_notice_case(void)
{
   unsigned i;

   *log_cb = capture_log;
   cap_line[0] = 0;
   *hw_hazards = 1;
   reset_fn();
   for (i = 0; i <= 64; i++)
   {
      dsp_insn(0xF1B100 + i * 4);
      risc_fn(DSP, 0x001000, 4, 1);
      tick_fn();
   }
   *log_cb = NULL;
   if (!strstr(cap_line, "[hazard] DSP $F1B200 cycle=") || !strstr(cap_line, "64 places logged"))
   {
      fprintf(stderr, "FAIL: hazard cap notice: %s\n", cap_line);
      fails++;
   }
   reset_fn();
}

#define SYM(var, name) \
   do { *(void **)(&var) = dlsym(handle, name); \
        if (!var) { fprintf(stderr, "FAIL: %s not exported (build with TEST_EXPORTS=1)\n", name); return 1; } \
   } while (0)

int main(int argc, char **argv)
{
#ifdef __APPLE__
   const char *core = argc > 1 ? argv[1] : "./virtualjaguar_libretro.dylib";
#else
   const char *core = argc > 1 ? argv[1] : "./virtualjaguar_libretro.so";
#endif
   void *handle = dlopen(core, RTLD_LAZY);
   if (!handle)
   {
      fprintf(stderr, "FAIL: dlopen(%s): %s\n", core, dlerror());
      return 1;
   }
   SYM(reset_fn, "BusHazardReset");
   SYM(risc_fn, "BusHazardRiscAccess");
   SYM(m68k_fn, "BusHazardM68KRead");
   SYM(blit_fn, "BusHazardBlit");
   SYM(tick_fn, "BusHazardFrameTick");
   SYM(count_fn, "BusHazardCount");
   SYM(spin_fn, "CrashDetectSpinFrame");
   SYM(dsp_set_pc, "DSPSetPC");
   SYM(gpu_set_pc, "GPUSetPC");
   SYM(dsp_set_flags, "DSPSetFlags");
   SYM(hw_hazards, "hwHazards");
   SYM(dsp_ops, "dsp_exec_opcode_count");
   SYM(gpu_ops, "gpu_exec_opcode_count");
   SYM(joy_reads, "joystickReadCount");
   SYM(jerry_read_word, "JERRYReadWord");
   SYM(jerry_read_byte, "JERRYReadByte");
   SYM(jaguar_read_byte, "JaguarReadByte");
   SYM(m68k_read16, "m68k_read_memory_16");
   SYM(m68k_read8, "m68k_read_memory_8");
   SYM(m68k_disasm16, "m68k_read_disassembler_16");
   SYM(tom_exec_halfline, "TOMExecHalfline");
   SYM(tom_op_line_active, "TOMOPLineActive");
   SYM(gpu_set_flags, "GPUSetFlags");
   SYM(tom_ram, "tomRam8");
   SYM(poll_note, "CrashDetectPollNote");
   SYM(cd_init, "CrashDetectInit");
   SYM(cd_reset, "CrashDetectReset");
   SYM(cd_tick, "CrashDetectFrameTick");
   SYM(cd_fires, "CrashDetectDeadlockFires");
   SYM(poll_watch, "crashDetectPollWatch");
   SYM(m68k_set_reg, "m68k_set_reg");
   SYM(m68k_get_reg, "m68k_get_reg");
   SYM(pc_queue, "pcQueue");
   SYM(pc_qptr, "pcQPtr");
   SYM(main_ram, "jaguarMainRAM");
   SYM(jaguar_read_long, "JaguarReadLong");
   SYM(gpu_write_long, "GPUWriteLong");
   SYM(gpu_write_word, "GPUWriteWord");
   SYM(dsp_write_long, "DSPWriteLong");
   SYM(state_loaded, "CrashDetectStateLoaded");
   SYM(m68k_fetch16, "m68k_fetch_16");
   SYM(log_cb, "vj_log_cb");

   bus_cases();
   pad_cases();
   display_cases();
   dmaen_write_cases();
   spin_cases();
   deadlock_cases();
   poll_overflow_case();
   mixed_width_case();
   long_loop_case();
   m68k_irq_read_case();
   risc_irq_read_case();
   throttled_deadlock_case();
   cap_notice_case();
   *hw_hazards = 0;

   if (fails)
   {
      fprintf(stderr, "test_bus_hazards: %u failure(s)\n", fails);
      return 1;
   }
   printf("test_bus_hazards: PASS\n");
   return 0;
}
