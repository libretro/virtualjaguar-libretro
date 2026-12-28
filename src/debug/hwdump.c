/*
 * hwdump.c -- one-shot hardware-state dump (issue #1324).  See hwdump.h and
 * docs/hw-state-dump.md.
 *
 * Every value here is read straight from the emulator's own register
 * storage (tomRam8, blitter_ram, the GPU/DSP/JERRY snapshot accessors, the
 * UAE `regs` struct) or, for the Object Processor's list, from DRAM / ROM
 * by pointer.  No bus read handler is called, so nothing is charged, latched,
 * acknowledged or written back: the emulation after a dump is bit-identical
 * to the emulation without one (test/test_hw_dump.c checks the savestate).
 *
 * Register layouts: docs/jtrm-register-map.md, docs/jtrm-object-processor.md,
 * docs/jtrm-blitter.md, cross-checked against the decode the emulator itself
 * uses (src/tom/tom.c, op.c, blitter.c, src/jerry/jerry.c, dac.c).
 *
 * Strict C89 (the core builds under MSVC 2005).
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#include <compat/msvc.h> /* vsnprintf shim for MSVC < 2015 */
#endif

#include "hwdump.h"
#include "jaguar.h"
#include "vjag_memory.h"
#include "settings.h"
#include "event.h"
#include "cpudefs.h"
#include "tom.h"
#include "gpu.h"
#include "dsp.h"
#include "jerry.h"
#include "blitter.h"
#include "blitter_internal.h"
#include "jaggd.h"

/* ------------------------------------------------------------------ */
/* Output: one writer for both formats                                  */
/* ------------------------------------------------------------------ */

#define HW_MAX_DEPTH 8

#define HW_KIND_OBJ 0
#define HW_KIND_ARR 1
#define HW_KIND_INLINE 2

typedef struct
{
	char *buf;
	unsigned size;
	unsigned len; /* bytes the whole dump needs           */
	int json;
	int opening; /* JSON: the member being keyed opens a { or [ */
	int depth;
	int count[HW_MAX_DEPTH]; /* members written at each level        */
	int kind[HW_MAX_DEPTH];  /* HW_KIND_* of each open level         */
} HWOut;

static void HWPut(HWOut *o, const char *s) {
	unsigned n = (unsigned)strlen(s);
	unsigned room;

	if (o->len < o->size) {
		room = o->size - 1 - o->len; /* keep one byte for the NUL */
		if (o->size == 0)
			room = 0;
		memcpy(o->buf + o->len, s, n < room ? n : room);
	}
	o->len += n;
}

static void HWPrintf(HWOut *o, const char *fmt, ...) {
	char tmp[160];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	tmp[sizeof(tmp) - 1] = '\0';
	HWPut(o, tmp);
}

static void HWIndent(HWOut *o) {
	int i;

	for (i = 0; i < o->depth; i++)
		HWPut(o, "  ");
}

/* The innermost open level, or -1 at the top level.  Levels past
 * HW_MAX_DEPTH are still counted in depth (so HWEnd pairs up) but have
 * no slot: they read as plain objects and their member counts are not
 * kept. */
static int HWTop(const HWOut *o) {
	if (o->depth <= 0 || o->depth > HW_MAX_DEPTH)
		return -1;
	return o->depth - 1;
}

static int HWTopKind(const HWOut *o) {
	int t = HWTop(o);
	return t >= 0 ? o->kind[t] : HW_KIND_OBJ;
}

static void HWCountMember(HWOut *o) {
	int t = HWTop(o);
	if (t >= 0)
		o->count[t]++;
}

static int HWInline(const HWOut *o) {
	return o->depth > 0 && HWTopKind(o) == HW_KIND_INLINE;
}

/* Starts a member: JSON comma + key, text indent + key. */
static void HWKey(HWOut *o, const char *key) {
	int d = o->depth;
	int t = HWTop(o);

	if (o->json) {
		if (t >= 0 && o->count[t] > 0)
			HWPut(o, ",");
		/* One line per section, sub-object and list element. */
		if (d == 1 || (o->opening && d <= 3))
			HWPut(o, "\n");
		if (key && (d == 0 || HWTopKind(o) != HW_KIND_ARR))
			HWPrintf(o, "\"%s\":", key);
	} else if (HWInline(o))
		HWPrintf(o, " %s=", key ? key : "");
	else {
		HWIndent(o);
		HWPrintf(o, "%-16s ", key ? key : "");
	}
	HWCountMember(o);
}

static void HWValue(HWOut *o, const char *text) {
	HWPut(o, text);
	if (!o->json && !HWInline(o))
		HWPut(o, "\n");
}

static void HWOpen(HWOut *o, int kind) {
	if (o->depth < HW_MAX_DEPTH) {
		o->kind[o->depth] = kind;
		o->count[o->depth] = 0;
	}
	o->depth++;
}

/* A named object.  Text: "[key]" at the top level, "key:" below it. */
static void HWObj(HWOut *o, const char *key) {
	if (o->json) {
		o->opening = 1;
		HWKey(o, key);
		o->opening = 0;
		HWPut(o, "{");
	} else {
		if (o->depth == 0)
			HWPrintf(o, "\n[%s]\n", key);
		else {
			HWIndent(o);
			HWPrintf(o, "%s:\n", key);
		}
		HWCountMember(o);
	}
	HWOpen(o, HW_KIND_OBJ);
}

/* An array of inline objects (HWItem) or of scalars (HWArrU / HWArrS). */
static void HWArr(HWOut *o, const char *key) {
	if (o->json) {
		o->opening = 1;
		HWKey(o, key);
		o->opening = 0;
		HWPut(o, "[");
	} else {
		HWIndent(o);
		HWPrintf(o, "%s:\n", key);
		HWCountMember(o);
	}
	HWOpen(o, HW_KIND_ARR);
}

/* One element of an HWArr: an object that text prints on a single line,
 * starting with `label`. */
static void HWItem(HWOut *o, const char *label) {
	if (o->json) {
		o->opening = 1;
		HWKey(o, NULL);
		o->opening = 0;
		HWPut(o, "{");
	} else {
		HWIndent(o);
		HWPut(o, label);
		HWCountMember(o);
	}
	HWOpen(o, HW_KIND_INLINE);
}

static void HWEnd(HWOut *o) {
	int kind;

	if (o->depth <= 0)
		return;
	o->depth--;
	kind = o->depth < HW_MAX_DEPTH ? o->kind[o->depth] : HW_KIND_OBJ;
	if (o->json)
		HWPut(o, kind == HW_KIND_ARR ? "]" : "}");
	else if (kind == HW_KIND_INLINE)
		HWPut(o, "\n");
}

/* ---- scalar members ---------------------------------------------------- */

static void HWU(HWOut *o, const char *key, unsigned v) {
	char t[24];

	HWKey(o, key);
	sprintf(t, "%u", v);
	HWValue(o, t);
}

static void HWI(HWOut *o, const char *key, int v) {
	char t[24];

	HWKey(o, key);
	sprintf(t, "%d", v);
	HWValue(o, t);
}

/* Hex in text ("$0F00"), a plain number in JSON. */
static void HWX(HWOut *o, const char *key, unsigned v, int digits) {
	char t[24];

	HWKey(o, key);
	if (o->json)
		sprintf(t, "%u", v);
	else
		sprintf(t, "$%0*X", digits, v);
	HWValue(o, t);
}

/* A 64-bit value: a "0x..." string in JSON (a double cannot hold it). */
static void HWX64(HWOut *o, const char *key, unsigned hi, unsigned lo) {
	char t[32];

	HWKey(o, key);
	if (o->json)
		sprintf(t, "\"0x%08X%08X\"", hi, lo);
	else
		sprintf(t, "$%08X%08X", hi, lo);
	HWValue(o, t);
}

static void HWB(HWOut *o, const char *key, int b) {
	HWKey(o, key);
	HWValue(o, o->json ? (b ? "true" : "false") : (b ? "yes" : "no"));
}

/* A fixed-point number with a '.' whatever LC_NUMERIC the host set: printf
 * writes the locale's radix (',' in de_DE, a two-byte one in some), which is
 * no JSON number.  %f writes no grouping, so everything that is not a sign
 * or a digit is the radix; it is replaced by one '.'.  The caller's locale is
 * left alone (setlocale is process-wide and not thread-safe). */
static void HWF(HWOut *o, const char *key, double v, int prec) {
	char t[400], f[400];
	const char *s;
	char *d = f;
	int radix = 0;

	HWKey(o, key);
	if (v != v || v > 1e300 || v < -1e300)
		v = 0.0; /* never: every caller divides by a non-zero count */
	sprintf(t, "%.*f", prec, v);
	for (s = t; *s; s++) {
		if ((*s >= '0' && *s <= '9') || *s == '-')
			*d++ = *s;
		else if (!radix) {
			*d++ = '.';
			radix = 1;
		}
	}
	*d = '\0';
	HWValue(o, f);
}

/* Static strings only (names from the tables below): nothing to escape. */
static void HWS(HWOut *o, const char *key, const char *s) {
	HWKey(o, key);
	if (o->json) {
		HWPut(o, "\"");
		HWPut(o, s);
		HWPut(o, "\"");
	} else
		HWValue(o, s);
}

/* The names of the set bits of v: a JSON array of strings, or "A|B" in
 * text ("-" when none).  names[i] names bit i; NULL entries are skipped. */
static void HWBits(HWOut *o, const char *key, unsigned v,
                   const char *const *names, int nbits) {
	int i, any = 0;

	HWKey(o, key);
	if (o->json)
		HWPut(o, "[");
	for (i = 0; i < nbits; i++) {
		if (!(v & (1u << i)) || !names[i])
			continue;
		if (any)
			HWPut(o, o->json ? "," : "|");
		if (o->json)
			HWPrintf(o, "\"%s\"", names[i]);
		else
			HWPut(o, names[i]);
		any = 1;
	}
	if (o->json)
		HWPut(o, "]");
	else
		HWValue(o, any ? "" : "-");
}

/* 32 registers: a JSON array, or four per line in text. */
static void HWRegs(HWOut *o, const char *key, const uint32_t *v, int n) {
	int i;

	if (o->json) {
		HWKey(o, key);
		HWPut(o, "[");
		for (i = 0; i < n; i++)
			HWPrintf(o, i ? ",%u" : "%u", (unsigned)v[i]);
		HWPut(o, "]");
		return;
	}
	HWIndent(o);
	HWPrintf(o, "%s:\n", key);
	for (i = 0; i < n; i++) {
		if ((i & 3) == 0) {
			HWIndent(o);
			HWPut(o, " ");
		}
		HWPrintf(o, " r%02d=$%08X", i, (unsigned)v[i]);
		if ((i & 3) == 3 || i == n - 1)
			HWPut(o, "\n");
	}
	HWCountMember(o);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

static unsigned HWTom16(unsigned off) {
	return ((unsigned)tomRam8[off] << 8) | (unsigned)tomRam8[off + 1];
}

static unsigned HWBlit32(unsigned off) {
	return ((unsigned)blitter_ram[off] << 24) | ((unsigned)blitter_ram[off + 1] << 16) | ((unsigned)blitter_ram[off + 2] << 8) | (unsigned)blitter_ram[off + 3];
}

static int HWS16(unsigned v) {
	v &= 0xFFFFu;
	return (v & 0x8000u) ? (int)v - 0x10000 : (int)v;
}

static double HWSysClock(void) {
	return vjs.hardwareTypeNTSC ? 26590906.0 : 26593900.0;
}

/* One byte of the bus, by pointer, for the regions an object list can live
 * in (DRAM and its mirrors, cartridge, boot ROM).  Anything else (TOM /
 * JERRY space, CD registers) is refused: reading it would mean calling a
 * register read handler.  Returns 1 and fills *b, or 0. */
static int HWBusByte(uint32_t addr, uint8_t *b) {
	addr &= 0xFFFFFFu;
	if (addr < 0x800000u) {
		if (!jaguarMainRAM)
			return 0;
		*b = jaguarMainRAM[addr & 0x1FFFFFu];
		return 1;
	}
	if (addr < 0xDFFF00u) {
		if (JGD_BANKING())
			*b = JGDReadROM8(addr - 0x800000u);
		else if (jaguarMainROM)
			*b = jaguarMainROM[addr - 0x800000u];
		else
			return 0;
		return 1;
	}
	if (addr >= 0xE00000u && addr < 0xE40000u) {
		*b = jagMemSpace[addr];
		return 1;
	}
	return 0;
}

static int HWBusPhrase(uint32_t addr, unsigned *hi, unsigned *lo) {
	uint8_t b[8];
	int i;

	addr &= 0xFFFFF8u;
	for (i = 0; i < 8; i++)
		if (!HWBusByte(addr + (uint32_t)i, &b[i]))
			return 0;
	*hi = ((unsigned)b[0] << 24) | ((unsigned)b[1] << 16) | ((unsigned)b[2] << 8) | b[3];
	*lo = ((unsigned)b[4] << 24) | ((unsigned)b[5] << 16) | ((unsigned)b[6] << 8) | b[7];
	return 1;
}

/* ------------------------------------------------------------------ */
/* Name tables                                                          */
/* ------------------------------------------------------------------ */

static const char *const hwTomIntNames[5] =
    {"video", "gpu", "op", "pit", "jerry"};
static const char *const hwJerryIntNames[6] =
    {"external", "dsp", "timer1", "timer2", "async_serial", "sync_serial"};
static const char *const hwGpuIntNames[5] =
    {"cpu", "dsp", "pit", "op", "blitter"};
/* DSP ints 2 and 3 are fired by JERRY timer 1 and timer 2
 * (src/jerry/jerry.c raises DSPIRQ_TIMER0 from IRQ2_TIMER1 and
 * DSPIRQ_TIMER1 from IRQ2_TIMER2).  The names follow the JERRY timers,
 * as the jerry section and jerry_jint do (docs/jtrm-gpu-dsp.md), not the
 * zero-based DSPIRQ_* enum, so one timer has one name in the dump. */
static const char *const hwDspIntNames[6] =
    {"cpu", "i2s", "timer1", "timer2", "ext0", "ext1"};
static const char *const hwBlitCmdNames[31] =
    {
        "SRCEN", "SRCENZ", "SRCENX", "DSTEN", "DSTENZ", "DSTWRZ", "CLIP_A1", NULL,
        "UPDA1F", "UPDA1", "UPDA2", "DSTA2", "GOURD", "GOURZ", "TOPBEN", "TOPNEN",
        "PATDSEL", "ADDDSEL", NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, "CMPDST", "BCOMPEN", "DCOMPEN", "BKGWREN", "BUSHI", "SRCSHADE"};
static const char *const hwLfuNames[16] =
    {
        "CLEAR", "~S&~D", "~S&D", "~S", "S&~D", "~D", "S^D", "~(S&D)",
        "S&D", "~(S^D)", "D", "~S|D", "S", "S|~D", "S|D", "ONE"};
static const char *const hwVideoModeNames[4] =
    {"CRY16", "RGB24", "DIRECT16", "RGB16"};
/* OP bitmap DEPTH (phrase 1 bits 12-14) -> bits per pixel.  0-5 per
 * docs/jtrm-object-processor.md and the render paths in src/tom/op.c; code 5
 * is 24-bit RGB, stored 32 bits per pixel (two pixels per phrase).  op.c
 * renders nothing for 6 and 7 (no depth path, phraseWidthToPixels 0), so they
 * report 0.  Not a power of two: 1 << 5 would say 32. */
static const unsigned hwOpDepthBpp[8] = {1, 2, 4, 8, 16, 24, 0, 0};
/* MEMCON1 ROMSPEED -> ROM cycle in system clocks, as the emulator charges it
 * (src/core/bus_arbiter.c rom_speed_table; FASTROM overrides to 2). */
static const unsigned hwRomClocks[4] = {10, 8, 6, 5};

/* ------------------------------------------------------------------ */
/* Sections                                                             */
/* ------------------------------------------------------------------ */

static void HWDumpMeta(HWOut *o, unsigned frame) {
	HWObj(o, "meta");
	HWU(o, "format_version", 1);
	HWU(o, "frame", frame);
	HWS(o, "video_standard", vjs.hardwareTypeNTSC ? "NTSC" : "PAL");
	HWF(o, "system_clock_hz", HWSysClock(), 0);
	HWEnd(o);
}

static void HWOpLatched(HWOut *o, unsigned hi, unsigned lo);

static void HWDumpTom(HWOut *o) {
	unsigned vmode = HWTom16(0x28);
	unsigned mode = (vmode >> 1) & 3u;
	unsigned pwidth = ((vmode >> 9) & 7u) + 1u;
	unsigned hc = HWTom16(0x04);
	unsigned vc = HWTom16(0x06);
	unsigned hp = HWTom16(0x2E);
	unsigned vp = HWTom16(0x3E);
	unsigned hclks = (hp & 0x3FFu) + 1u;
	unsigned vhalf = (vp & 0x7FFu) + 1u;
	unsigned bord1 = HWTom16(0x2A);
	unsigned bord2 = HWTom16(0x2C);
	unsigned olp = HWTom16(0x20) | (HWTom16(0x22) << 16);
	unsigned obf = HWTom16(0x26);
	unsigned obhi = (HWTom16(0x16) << 16) | HWTom16(0x14);
	unsigned oblo = (HWTom16(0x12) << 16) | HWTom16(0x10);
	unsigned mc1 = HWTom16(0x00);
	unsigned mc2 = HWTom16(0x02);
	unsigned pre = tomTimerPrescaler & 0xFFFFu;
	unsigned div = tomTimerDivider & 0xFFFFu;
	double clk = HWSysClock();

	HWObj(o, "tom");

	HWObj(o, "video");
	HWX(o, "vmode", vmode, 4);
	HWB(o, "video_enable", vmode & 0x0001u);
	if ((vmode & 0x0100u) && mode == 0)
		HWS(o, "mode", "CRY16+RGB16 (VARMOD)");
	else
		HWS(o, "mode", hwVideoModeNames[mode]);
	HWU(o, "bits_per_pixel", mode == 1 ? 24u : 16u);
	HWB(o, "genlock", vmode & 0x0008u);
	HWB(o, "incen", vmode & 0x0010u);
	HWB(o, "binc", vmode & 0x0020u);
	HWB(o, "csync", vmode & 0x0040u);
	HWB(o, "bgen", vmode & 0x0080u);
	HWB(o, "varmod", vmode & 0x0100u);
	HWU(o, "pwidth_clocks", pwidth);
	HWF(o, "pixel_clock_hz", clk / (double)pwidth, 0);
	HWU(o, "output_width", (unsigned)tomWidth);
	HWU(o, "output_height", (unsigned)tomHeight);
	HWEnd(o);

	HWObj(o, "timing");
	HWX(o, "hc", hc, 4);
	HWU(o, "hc_count", hc & 0x3FFu);
	HWU(o, "hc_half", (hc >> 10) & 1u);
	HWX(o, "vc", vc, 4);
	HWU(o, "vc_halfline", vc & 0x7FFu);
	HWU(o, "vc_field", (vc >> 11) & 1u);
	HWX(o, "hp", hp, 4);
	HWU(o, "halfline_clocks", hclks);
	HWF(o, "halfline_us", (double)hclks * 1000000.0 / clk, 4);
	HWF(o, "line_rate_hz", clk / (2.0 * (double)hclks), 3);
	HWX(o, "vp", vp, 4);
	HWU(o, "field_halflines", vhalf);
	HWB(o, "interlaced", vhalf & 1u);
	HWF(o, "field_rate_hz", clk / ((double)hclks * (double)vhalf), 4);
	HWX(o, "hbb", HWTom16(0x30), 4);
	HWX(o, "hbe", HWTom16(0x32), 4);
	HWX(o, "hs", HWTom16(0x34), 4);
	HWX(o, "hvs", HWTom16(0x36), 4);
	HWX(o, "heq", HWTom16(0x54), 4);
	HWX(o, "hdb1", HWTom16(0x38), 4);
	HWX(o, "hdb2", HWTom16(0x3A), 4);
	HWX(o, "hde", HWTom16(0x3C), 4);
	HWX(o, "vbb", HWTom16(0x40), 4);
	HWX(o, "vbe", HWTom16(0x42), 4);
	HWX(o, "vs", HWTom16(0x44), 4);
	HWX(o, "vdb", HWTom16(0x46), 4);
	HWX(o, "vde", HWTom16(0x48), 4);
	HWX(o, "veb", HWTom16(0x4A), 4);
	HWX(o, "vee", HWTom16(0x4C), 4);
	HWX(o, "vi", HWTom16(0x4E), 4);
	HWEnd(o);

	HWObj(o, "border");
	HWX(o, "bord1", bord1, 4);
	HWX(o, "bord2", bord2, 4);
	/* The renderer's decode (tom.c): green = BORD1 high byte, red = BORD1
    * low byte, blue = BORD2 low byte. */
	HWU(o, "red", bord1 & 0xFFu);
	HWU(o, "green", (bord1 >> 8) & 0xFFu);
	HWU(o, "blue", bord2 & 0xFFu);
	HWX(o, "bg", HWTom16(0x58), 4);
	HWEnd(o);

	HWObj(o, "object_processor");
	HWX(o, "olp", olp, 6);
	HWX(o, "obf", obf, 4);
	/* Only bit 0 is defined: the flag BRANCH CC=3 tests (op.c). */
	HWB(o, "obf_flag", obf & 1u);
	/* OB0-3 ($F00010-16): the phrase of the object the OP latched last,
    * least significant word at the lowest address. */
	HWX64(o, "current_object", obhi, oblo);
	HWOpLatched(o, obhi, oblo);
	HWEnd(o);

	/* MEMCON1/2 fields: docs/jtrm-register-map.md (JTRM Rev 8 pp.10-11),
    * the bit map in src/tom/tom.c, codes for widths and column counts. */
	HWObj(o, "memory");
	HWX(o, "memcon1", mc1, 4);
	HWB(o, "romhi", mc1 & 1u);
	HWU(o, "romwidth", (mc1 >> 1) & 3u);
	HWU(o, "rom_width_bits", 8u << ((mc1 >> 1) & 3u));
	HWU(o, "romspeed", (mc1 >> 3) & 3u);
	HWU(o, "dramspeed", (mc1 >> 5) & 3u);
	HWB(o, "fastrom", mc1 & 0x80u);
	HWU(o, "rom_clocks", (mc1 & 0x80u) ? 2u : hwRomClocks[(mc1 >> 3) & 3u]);
	HWU(o, "iospeed", (mc1 >> 11) & 3u);
	HWB(o, "cpu32", mc1 & 0x4000u);
	HWX(o, "memcon2", mc2, 4);
	HWU(o, "cols0", mc2 & 3u);
	HWU(o, "dram0_columns", 256u << (mc2 & 3u));
	HWU(o, "dwidth0", (mc2 >> 2) & 3u);
	HWU(o, "dram0_width_bits", 8u << ((mc2 >> 2) & 3u));
	HWU(o, "cols1", (mc2 >> 4) & 3u);
	HWU(o, "dram1_columns", 256u << ((mc2 >> 4) & 3u));
	HWU(o, "dwidth1", (mc2 >> 6) & 3u);
	HWU(o, "dram1_width_bits", 8u << ((mc2 >> 6) & 3u));
	HWU(o, "refrate", (mc2 >> 8) & 0xFu);
	HWB(o, "bigend", mc2 & 0x1000u);
	HWB(o, "hilo", mc2 & 0x2000u);
	HWEnd(o);

	HWObj(o, "pit");
	HWX(o, "prescaler", pre, 4);
	HWX(o, "divider", div, 4);
	HWB(o, "enabled", pre != 0);
	HWF(o, "rate_hz", pre ? clk / ((double)(pre + 1u) * (double)(div + 1u)) : 0.0, 3);
	HWEnd(o);

	HWEnd(o);
}

static void HWDumpInterrupts(HWOut *o, const GPUDbgRegs *g, const DSPDbgRegs *d,
                             const JERRYDbgState *j) {
	unsigned gctrl = GPUGetControl();
	unsigned dctrl = DSPGetControl();
	unsigned sr = (unsigned)((regs.s << 13) | (regs.intmask << 8));

	HWObj(o, "interrupts");

	HWObj(o, "m68k");
	HWU(o, "mask", (sr >> 8) & 7u);
	HWU(o, "ipl_requested", (unsigned)regs.intLevel);
	HWB(o, "stopped", regs.stopped);
	HWEnd(o);

	HWObj(o, "tom_int1");
	HWBits(o, "enabled", tomRam8[0xE1], hwTomIntNames, 5);
	HWBits(o, "pending", TOMIRQControlReg(), hwTomIntNames, 5);
	HWB(o, "asserting", TOMIRQRequestActive());
	HWEnd(o);

	HWObj(o, "jerry_jint");
	HWBits(o, "enabled", j->int_enable, hwJerryIntNames, 6);
	HWBits(o, "pending", j->int_pending, hwJerryIntNames, 6);
	HWEnd(o);

	HWObj(o, "gpu");
	HWB(o, "imask", g->flags & 0x08u);
	HWBits(o, "enabled", (g->flags >> 4) & 0x1Fu, hwGpuIntNames, 5);
	HWBits(o, "latched", (gctrl >> 6) & 0x1Fu, hwGpuIntNames, 5);
	HWEnd(o);

	HWObj(o, "dsp");
	HWB(o, "imask", d->flags & 0x08u);
	HWBits(o, "enabled", ((d->flags >> 4) & 0x1Fu) | ((d->flags >> 11) & 0x20u),
	       hwDspIntNames, 6);
	HWBits(o, "latched", ((dctrl >> 6) & 0x1Fu) | ((dctrl >> 11) & 0x20u),
	       hwDspIntNames, 6);
	HWEnd(o);

	HWEnd(o);
}

static void HWDumpJerry(HWOut *o, const JERRYDbgState *j) {
	unsigned sclk_v = (unsigned)*sclk;
	unsigned smode_v = (unsigned)(*smode & 0xFFFFu);
	int internal = (smode_v & 0x01u) != 0;
	double clk = HWSysClock();

	HWObj(o, "jerry");

	HWObj(o, "timer1");
	HWX(o, "prescaler", j->pit1_pre, 4);
	HWX(o, "divider", j->pit1_div, 4);
	HWF(o, "rate_hz", clk / (((double)j->pit1_pre + 1.0) * ((double)j->pit1_div + 1.0)), 3);
	HWB(o, "running", j->pit1_running);
	HWF(o, "next_expiry_us", j->pit1_due_us, 3);
	HWEnd(o);

	HWObj(o, "timer2");
	HWX(o, "prescaler", j->pit2_pre, 4);
	HWX(o, "divider", j->pit2_div, 4);
	HWF(o, "rate_hz", clk / (((double)j->pit2_pre + 1.0) * ((double)j->pit2_div + 1.0)), 3);
	HWB(o, "running", j->pit2_running);
	HWF(o, "next_expiry_us", j->pit2_due_us, 3);
	HWEnd(o);

	HWObj(o, "i2s");
	HWX(o, "sclk", sclk_v, 2);
	HWX(o, "smode", smode_v, 4);
	HWB(o, "internal_clock", internal);
	HWB(o, "wsen", smode_v & 0x04u);
	HWB(o, "rising", smode_v & 0x08u);
	HWB(o, "falling", smode_v & 0x10u);
	HWB(o, "everyword", smode_v & 0x20u);
	/* Master mode: bit clock = sysclk / (2 (SCLK + 1)), 32 bits per stereo
    * word, so sample rate = sysclk / (64 (SCLK + 1)) (src/jerry/dac.c).
    * Slave mode: the word clock is external (CD audio, 44.1 kHz). */
	HWF(o, "bit_clock_hz", internal ? clk / (2.0 * (double)(sclk_v + 1u)) : 0.0, 1);
	HWF(o, "sample_rate_hz", internal ? clk / (64.0 * (double)(sclk_v + 1u)) : 44100.0, 2);
	HWB(o, "running", j->i2s_running);
	HWF(o, "next_word_us", j->i2s_due_us, 3);
	HWX(o, "ltxd", (unsigned)*ltxd, 4);
	HWX(o, "rtxd", (unsigned)*rtxd, 4);
	HWEnd(o);

	HWEnd(o);
}

/* ---- blitter ------------------------------------------------------------ */

static const char *HWXaddName(unsigned flags) {
	switch ((flags >> 16) & 3u) {
	case 0:
		return "phrase";
	case 1:
		return "pixel";
	case 2:
		return "zero";
	default:
		return "increment";
	}
}

static void HWBlitFlags(HWOut *o, unsigned flags, int is_a2) {
	static const unsigned pitchDist[4] = {1, 2, 4, 3};
	unsigned depth = (flags >> 3) & 7u;
	unsigned e = (flags >> 11) & 0xFu, m = (flags >> 9) & 3u;

	HWX(o, "flags", flags, 8);
	HWU(o, "pitch_phrases", pitchDist[flags & 3u]);
	HWU(o, "pixel_bpp", depth <= 5 ? (1u << depth) : 0u);
	HWU(o, "zoffs", (flags >> 6) & 7u);
	HWU(o, "width", ((4u | m) << e) >> 2);
	HWS(o, "xadd", HWXaddName(flags));
	HWB(o, "yadd1", flags & 0x040000u);
	HWB(o, "xsign_sub", flags & 0x080000u);
	HWB(o, "ysign_sub", flags & 0x100000u);
	if (is_a2)
		HWB(o, "mask_enable", flags & 0x8000u);
}

static void HWDumpBlitter(HWOut *o) {
	unsigned a1f = HWBlit32(0x04), a2f = HWBlit32(0x28);
	unsigned cmd = HWBlit32(0x38);
	unsigned count = HWBlit32(0x3C);
	unsigned dstf = (cmd & 0x800u) ? a2f : a1f;
	unsigned v;

	HWObj(o, "blitter");

	HWObj(o, "a1");
	HWX(o, "base", HWBlit32(0x00), 6);
	HWBlitFlags(o, a1f, 0);
	v = HWBlit32(0x08);
	HWU(o, "clip_width", v & 0x7FFFu);
	HWU(o, "clip_height", (v >> 16) & 0x7FFFu);
	v = HWBlit32(0x0C);
	HWI(o, "x", HWS16(v));
	HWI(o, "y", HWS16(v >> 16));
	v = HWBlit32(0x18);
	HWX(o, "frac_x", v & 0xFFFFu, 4);
	HWX(o, "frac_y", (v >> 16) & 0xFFFFu, 4);
	v = HWBlit32(0x10);
	HWI(o, "step_x", HWS16(v));
	HWI(o, "step_y", HWS16(v >> 16));
	v = HWBlit32(0x14);
	HWX(o, "fstep_x", v & 0xFFFFu, 4);
	HWX(o, "fstep_y", (v >> 16) & 0xFFFFu, 4);
	v = HWBlit32(0x1C);
	HWI(o, "inc_x", HWS16(v));
	HWI(o, "inc_y", HWS16(v >> 16));
	v = HWBlit32(0x20);
	HWX(o, "finc_x", v & 0xFFFFu, 4);
	HWX(o, "finc_y", (v >> 16) & 0xFFFFu, 4);
	HWEnd(o);

	HWObj(o, "a2");
	HWX(o, "base", HWBlit32(0x24), 6);
	HWBlitFlags(o, a2f, 1);
	v = HWBlit32(0x2C);
	HWX(o, "mask_x", v & 0xFFFFu, 4);
	HWX(o, "mask_y", (v >> 16) & 0xFFFFu, 4);
	v = HWBlit32(0x30);
	HWI(o, "x", HWS16(v));
	HWI(o, "y", HWS16(v >> 16));
	v = HWBlit32(0x34);
	HWI(o, "step_x", HWS16(v));
	HWI(o, "step_y", HWS16(v >> 16));
	HWEnd(o);

	HWObj(o, "command");
	HWX(o, "b_cmd", cmd, 8);
	HWBits(o, "bits", cmd, hwBlitCmdNames, 31);
	HWU(o, "lfu", (cmd >> 21) & 0xFu);
	HWS(o, "lfu_function", hwLfuNames[(cmd >> 21) & 0xFu]);
	HWU(o, "zmode", (cmd >> 18) & 7u);
	HWS(o, "destination", (cmd & 0x800u) ? "A2" : "A1");
	HWS(o, "mode", ((dstf >> 16) & 3u) == 0 ? "phrase" : "pixel");
	HWX(o, "b_count", count, 8);
	HWU(o, "inner_count", (count & 0xFFFFu) ? (count & 0xFFFFu) : 0x10000u);
	HWU(o, "outer_count", (count >> 16) ? (count >> 16) : 0x10000u);
	HWEnd(o);

	HWObj(o, "data");
	HWX64(o, "srcd", HWBlit32(0x40), HWBlit32(0x44));
	HWX64(o, "dstd", HWBlit32(0x48), HWBlit32(0x4C));
	HWX64(o, "dstz", HWBlit32(0x50), HWBlit32(0x54));
	HWX64(o, "srcz1", HWBlit32(0x58), HWBlit32(0x5C));
	HWX64(o, "srcz2", HWBlit32(0x60), HWBlit32(0x64));
	HWX64(o, "patd", HWBlit32(0x68), HWBlit32(0x6C));
	HWX(o, "iinc", HWBlit32(0x70), 8);
	HWX(o, "zinc", HWBlit32(0x74), 8);
	HWX(o, "stop", HWBlit32(0x78), 8);
	HWEnd(o);

	HWObj(o, "state");
	HWB(o, "hung", BlitterIsHung());
	HWU(o, "busy_clocks", (unsigned)BlitterTimingGetBusy());
	HWEnd(o);

	HWEnd(o);
}

/* ---- Object Processor: walk the display list ------------------------------ */

typedef struct
{
	uint32_t addr;
	unsigned p0h, p0l, p1h, p1l, p2h, p2l;
	int type; /* 0-7, or -1: a phrase could not be read     */
	int nsucc;
	uint32_t succ[2]; /* bitmap/scaled: link; GPU, undefined (5-7):
                              next phrase; branch: [0] fall-through,
                              [1] taken link                            */
	int succ_idx[2];  /* object index, or -1 (zero: the list ends
                              there; or not walked: limit)              */
	int succ_loop[2]; /* this edge closes a cycle                   */
} HWOpNode;

static int HWOpFind(const HWOpNode *n, int count, uint32_t addr) {
	int i;

	for (i = 0; i < count; i++)
		if (n[i].addr == addr)
			return i;
	return -1;
}

/* Does object `from` reach object `to` along resolved edges? */
static int HWOpReaches(const HWOpNode *n, int count, int from, int to,
                       int *stack, unsigned char *seen) {
	int sp = 0, k;

	memset(seen, 0, (size_t)count);
	stack[sp++] = from;
	seen[from] = 1;
	while (sp > 0) {
		int u = stack[--sp];

		if (u == to)
			return 1;
		for (k = 0; k < n[u].nsucc; k++) {
			int v = n[u].succ_idx[k];

			if (v >= 0 && !seen[v]) {
				seen[v] = 1;
				stack[sp++] = v;
			}
		}
	}
	return 0;
}

/* Phrase-0 decodes shared by the list walk and the latched OB phrase. */

/* Bitmap / scaled LINK: the OP's own decode, mirror kludge included (op.c). */
static uint32_t HWOpBitmapLink(unsigned hi, unsigned lo) {
	uint32_t link = (((lo >> 24) & 0xFFu) | ((hi & 0x7FFu) << 8)) << 3;

	if (link > 0x1FFFFFu && link < 0x800000u)
		link &= 0xFF1FFFFFu;
	return link & 0xFFFFF8u;
}

/* Branch LINK (taken arm). */
static uint32_t HWOpBranchLink(unsigned hi, unsigned lo) {
	return ((((lo >> 24) & 0xFFu) | ((hi & 0x7FFu) << 8)) << 3) & 0x3FFFF8u;
}

/* GPU object DATA: phrase bits 14-63 shifted down (what OB0-3 expose). */
static void HWOpGpuData(HWOut *o, const char *key, unsigned hi, unsigned lo) {
	HWX64(o, key, (hi >> 14) & 0x3FFFFu,
	      ((lo >> 14) & 0x3FFFFu) | ((hi & 0x3FFFu) << 18));
}

static const char *HWOpTypeName(int type) {
	switch (type) {
	case -1:
		return "unreadable";
	case 0:
		return "bitmap";
	case 1:
		return "scaled";
	case 2:
		return "gpu";
	case 3:
		return "branch";
	case 4:
		return "stop";
	default:
		return "undefined";
	}
}

/* cc 0 also matches every VC when YPOS is $7FF (op.c: halfline == ypos ||
 * ypos == 0x7FF; docs/jtrm-object-processor.md), so that branch is always
 * taken and is reported as such. */
static const char *HWBranchCond(unsigned cc, unsigned ypos) {
	switch (cc) {
	case 0:
		return ypos == 0x7FFu ? "always" : "ypos==vc";
	case 1:
		return "ypos>vc";
	case 2:
		return "ypos<vc";
	case 3:
		return "obf_set";
	case 4:
		return "second_half";
	default:
		return "undefined";
	}
}

static void HWOpEdge(HWOut *o, const char *key, const char *idxkey,
                     const char *loopkey, const HWOpNode *n, int k) {
	HWX(o, key, n->succ[k], 6);
	HWI(o, idxkey, n->succ_idx[k]);
	HWB(o, loopkey, n->succ_loop[k]);
}

/* The OB0-3 phrase, decoded.  OB latches only the FIRST phrase of an object
 * (OB.NET; op.c latches it for GPU and stop objects), so a bitmap's phrase-1
 * fields (xpos, depth, ...) are not available here. */
static void HWOpLatched(HWOut *o, unsigned hi, unsigned lo) {
	unsigned type = lo & 7u;

	HWObj(o, "current_object_decoded");
	HWS(o, "type", HWOpTypeName((int)type));
	/* YPOS for every defined type but stop (bit 3 is its interrupt flag). */
	if (type < 4)
		HWU(o, "ypos", (lo >> 3) & 0x7FFu);
	switch (type) {
	case 0:
	case 1:
		HWU(o, "height", (lo >> 14) & 0x3FFu);
		HWX(o, "data", (hi >> 11) << 3, 6);
		HWX(o, "link", HWOpBitmapLink(hi, lo), 6);
		break;
	case 2:
		HWOpGpuData(o, "data", hi, lo);
		break;
	case 3:
		HWU(o, "cc", (lo >> 14) & 7u);
		HWS(o, "condition", HWBranchCond((lo >> 14) & 7u, (lo >> 3) & 0x7FFu));
		HWX(o, "link", HWOpBranchLink(hi, lo), 6);
		break;
	case 4:
		HWB(o, "interrupt", (lo >> 3) & 1u);
		break;
	default:
		break;
	}
	HWEnd(o);
}

static void HWOpObject(HWOut *o, const HWOpNode *n, int idx) {
	char label[32];
	unsigned depth;

	sprintf(label, "#%d", idx);
	HWItem(o, label);
	if (o->json)
		HWI(o, "obj", idx);
	HWX(o, "address", n->addr, 6);
	HWS(o, "type", HWOpTypeName(n->type));
	if (n->type < 0) {
		HWEnd(o);
		return;
	}
	/* YPOS (bits 3-13) belongs to every type but stop, whose bit 3 is its
    * interrupt flag (docs/jtrm-object-processor.md). */
	if (n->type != 4)
		HWU(o, "ypos", (n->p0l >> 3) & 0x7FFu);
	switch (n->type) {
	case 0:
	case 1:
		depth = (n->p1l >> 12) & 7u;
		HWU(o, "height", (n->p0l >> 14) & 0x3FFu);
		HWX(o, "data", (n->p0h >> 11) << 3, 6);
		HWI(o, "xpos", (n->p1l & 0x800u) ? (int)(n->p1l & 0xFFFu) - 0x1000 : (int)(n->p1l & 0xFFFu));
		HWU(o, "depth", depth);
		HWU(o, "bpp", hwOpDepthBpp[depth]);
		HWU(o, "pitch", (n->p1l >> 15) & 7u);
		HWU(o, "dwidth", (n->p1l >> 18) & 0x3FFu);
		HWU(o, "iwidth", ((n->p1l >> 28) & 0xFu) | ((n->p1h & 0x3Fu) << 4));
		HWU(o, "palette_index", (n->p1h >> 6) & 0x7Fu);
		HWB(o, "reflect", (n->p1h >> 13) & 1u);
		HWB(o, "rmw", (n->p1h >> 14) & 1u);
		HWB(o, "trans", (n->p1h >> 15) & 1u);
		HWB(o, "release", (n->p1h >> 16) & 1u);
		HWU(o, "firstpix", (n->p1h >> 17) & 0x3Fu);
		if (n->type == 1) {
			HWX(o, "hscale", n->p2l & 0xFFu, 2);
			HWX(o, "vscale", (n->p2l >> 8) & 0xFFu, 2);
			HWX(o, "remainder", (n->p2l >> 16) & 0xFFu, 2);
		}
		HWOpEdge(o, "link", "link_obj", "link_loop", n, 0);
		break;
	case 2:
		HWOpGpuData(o, "data", n->p0h, n->p0l);
		HWOpEdge(o, "next", "next_obj", "next_loop", n, 0);
		break;
	case 3:
		HWU(o, "cc", (n->p0l >> 14) & 7u);
		HWS(o, "condition", HWBranchCond((n->p0l >> 14) & 7u, (n->p0l >> 3) & 0x7FFu));
		HWOpEdge(o, "next", "next_obj", "next_loop", n, 0);
		HWOpEdge(o, "link", "link_obj", "link_loop", n, 1);
		break;
	case 4:
		HWB(o, "interrupt", (n->p0l >> 3) & 1u);
		break;
	default:
		HWOpEdge(o, "next", "next_obj", "next_loop", n, 0);
		break;
	}
	HWX64(o, "p0", n->p0h, n->p0l);
	if (n->type == 0 || n->type == 1)
		HWX64(o, "p1", n->p1h, n->p1l);
	if (n->type == 1)
		HWX64(o, "p2", n->p2h, n->p2l);
	HWEnd(o);
}

static void HWDumpOp(HWOut *o) {
	uint32_t olp = (uint32_t)(HWTom16(0x20) | (HWTom16(0x22) << 16));
	HWOpNode *nodes;
	uint32_t *stack;
	int *istack;
	unsigned char *seen;
	int count = 0, sp = 0, truncated = 0, loops = 0, i, k;
	const int cap = VJ_HWDUMP_MAX_OP_OBJECTS;

	HWObj(o, "op_list");
	HWX(o, "olp", olp, 6);
	HWU(o, "limit", (unsigned)cap);

	nodes = (HWOpNode *)calloc((size_t)cap, sizeof(HWOpNode));
	stack = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(2 * cap + 2));
	istack = (int *)malloc(sizeof(int) * (size_t)cap);
	seen = (unsigned char *)malloc((size_t)cap);
	if (!nodes || !stack || !istack || !seen) {
		HWS(o, "error", "out of memory");
		free(nodes);
		free(stack);
		free(istack);
		free(seen);
		HWEnd(o);
		return;
	}

	/* Depth first, each object once, BOTH arms of every branch (the OP takes
    * one per halfline).  The fall-through arm is listed first.  A zero
    * pointer ends the list (OPProcessList: while (op_pointer)), so neither a
    * zero OLP nor a zero successor is fetched; a successor keeps its address
    * in the output with no object behind it. */
	if (olp)
		stack[sp++] = olp & 0xFFFFF8u;
	while (sp > 0) {
		uint32_t addr = stack[--sp];
		HWOpNode *n;

		if (HWOpFind(nodes, count, addr) >= 0)
			continue;
		if (count >= cap) {
			truncated = 1;
			break;
		}
		n = &nodes[count++];
		n->addr = addr;
		n->succ_idx[0] = n->succ_idx[1] = -1;
		if (!HWBusPhrase(addr, &n->p0h, &n->p0l)) {
			n->type = -1;
			continue;
		}
		n->type = (int)(n->p0l & 7u);
		if ((n->type == 0 || n->type == 1) && !HWBusPhrase(addr + 8u, &n->p1h, &n->p1l))
			n->type = -1;
		if (n->type == 1 && !HWBusPhrase(addr + 16u, &n->p2h, &n->p2l))
			n->type = -1;

		switch (n->type) {
		case 0:
		case 1:
			n->succ[0] = HWOpBitmapLink(n->p0h, n->p0l);
			n->nsucc = 1;
			break;
		case 2:
		case 5:
		case 6:
		case 7:
			/* GPU and undefined objects: the OP goes on at the next phrase
			 * (op.c: the default case falls out of the switch). */
			n->succ[0] = (addr + 8u) & 0xFFFFF8u;
			n->nsucc = 1;
			break;
		case 3:
			n->succ[0] = (addr + 8u) & 0xFFFFF8u;
			n->succ[1] = HWOpBranchLink(n->p0h, n->p0l);
			n->nsucc = 2;
			break;
		default:
			n->nsucc = 0; /* stop, unreadable: the arm ends */
			break;
		}
		for (k = n->nsucc - 1; k >= 0; k--)
			if (n->succ[k])
				stack[sp++] = n->succ[k];
	}

	for (i = 0; i < count; i++)
		for (k = 0; k < nodes[i].nsucc; k++)
			nodes[i].succ_idx[k] = nodes[i].succ[k] ? HWOpFind(nodes, count, nodes[i].succ[k]) : -1;
	for (i = 0; i < count; i++)
		for (k = 0; k < nodes[i].nsucc; k++) {
			int v = nodes[i].succ_idx[k];

			if (v >= 0 && HWOpReaches(nodes, count, v, i, istack, seen)) {
				nodes[i].succ_loop[k] = 1;
				loops++;
			}
		}

	HWU(o, "objects", (unsigned)count);
	HWB(o, "truncated", truncated);
	HWU(o, "loop_edges", (unsigned)loops);
	HWArr(o, "list");
	for (i = 0; i < count; i++)
		HWOpObject(o, &nodes[i], i);
	HWEnd(o);
	HWEnd(o);

	free(nodes);
	free(stack);
	free(istack);
	free(seen);
}

/* ---- GPU / DSP ---------------------------------------------------------------- */

static void HWRiscCommon(HWOut *o, unsigned pc, unsigned flags, unsigned ctrl,
                         int running, const char *const *intNames, int nints,
                         unsigned intEnable, unsigned intLatch) {
	HWB(o, "running", running);
	HWX(o, "pc", pc, 6);
	HWX(o, "flags", flags, 8);
	HWB(o, "z", flags & 1u);
	HWB(o, "c", (flags >> 1) & 1u);
	HWB(o, "n", (flags >> 2) & 1u);
	HWB(o, "imask", (flags >> 3) & 1u);
	HWBits(o, "int_enabled", intEnable, intNames, nints);
	HWB(o, "regpage", (flags >> 14) & 1u);
	HWB(o, "dmaen", (flags >> 15) & 1u);
	HWU(o, "active_bank", ((flags & 0x4000u) && !(flags & 0x0008u)) ? 1u : 0u);
	HWX(o, "ctrl", ctrl, 8);
	HWB(o, "go", ctrl & 1u);
	HWB(o, "single_step", (ctrl >> 3) & 1u);
	HWBits(o, "int_latched", intLatch, intNames, nints);
	HWB(o, "bus_hog", (ctrl >> 11) & 1u);
	HWU(o, "version", (ctrl >> 12) & 0xFu);
}

static void HWDumpGpu(HWOut *o, const GPUDbgRegs *g) {
	unsigned ctrl = GPUGetControl();

	HWObj(o, "gpu");
	HWRiscCommon(o, GPUGetPC(), g->flags, ctrl, GPUIsRunning(), hwGpuIntNames, 5,
	             (g->flags >> 4) & 0x1Fu, (ctrl >> 6) & 0x1Fu);
	HWX(o, "mtxc", g->mtxc, 8);
	HWX(o, "mtxa", g->mtxa, 8);
	HWX(o, "end", g->end, 8);
	HWX(o, "hidata", g->hidata, 8);
	HWX(o, "remain", g->remain, 8);
	HWX(o, "divctrl", g->divctrl, 8);
	HWRegs(o, "bank0", gpu_reg_bank_0, 32);
	HWRegs(o, "bank1", gpu_reg_bank_1, 32);
	HWEnd(o);
}

static void HWDumpDsp(HWOut *o, const DSPDbgRegs *d) {
	unsigned ctrl = DSPGetControl();

	HWObj(o, "dsp");
	HWRiscCommon(o, DSPGetPC(), d->flags, ctrl, DSPIsRunning() ? 1 : 0, hwDspIntNames, 6,
	             ((d->flags >> 4) & 0x1Fu) | ((d->flags >> 11) & 0x20u),
	             ((ctrl >> 6) & 0x1Fu) | ((ctrl >> 11) & 0x20u));
	HWX(o, "mtxc", d->mtxc, 8);
	HWX(o, "mtxa", d->mtxa, 8);
	HWX(o, "end", d->end, 8);
	HWX(o, "mod", d->mod, 8);
	HWX(o, "remain", d->remain, 8);
	HWX(o, "divctrl", d->divctrl, 8);
	HWX(o, "machi", d->acc_hi, 8);
	HWX(o, "acc_lo", d->acc_lo, 8);
	HWRegs(o, "bank0", dsp_reg_bank_0, 32);
	HWRegs(o, "bank1", dsp_reg_bank_1, 32);
	HWEnd(o);
}

/* ---- 68000 ------------------------------------------------------------------------ */

static void HWDump68k(HWOut *o) {
	/* MakeSR() would write regs.sr: build the same value without it. */
	unsigned sr = (unsigned)((regs.s << 13) | (regs.intmask << 8) | ((GET_XFLG ? 1u : 0u) << 4) | ((GET_NFLG ? 1u : 0u) << 3) | ((GET_ZFLG ? 1u : 0u) << 2) | ((GET_VFLG ? 1u : 0u) << 1) | (GET_CFLG ? 1u : 0u));
	uint32_t d[8], a[8];
	int i;

	for (i = 0; i < 8; i++) {
		d[i] = regs.regs[i];
		a[i] = regs.regs[8 + i];
	}
	HWObj(o, "m68k");
	HWX(o, "pc", (unsigned)regs.pc, 6);
	HWX(o, "sr", sr, 4);
	HWB(o, "supervisor", (sr >> 13) & 1u);
	HWU(o, "int_mask", (sr >> 8) & 7u);
	HWB(o, "x", (sr >> 4) & 1u);
	HWB(o, "n", (sr >> 3) & 1u);
	HWB(o, "z", (sr >> 2) & 1u);
	HWB(o, "v", (sr >> 1) & 1u);
	HWB(o, "c", sr & 1u);
	HWB(o, "stopped", regs.stopped);
	/* UAE keeps the CURRENT stack pointer in A7 and parks the other. */
	HWX(o, "usp", (unsigned)((sr & 0x2000u) ? regs.usp : regs.regs[15]), 8);
	HWX(o, "ssp", (unsigned)((sr & 0x2000u) ? regs.regs[15] : regs.isp), 8);
	if (o->json) {
		HWRegs(o, "d", d, 8);
		HWRegs(o, "a", a, 8);
	} else {
		HWIndent(o);
		HWPrintf(o, "d0-d3  $%08X $%08X $%08X $%08X\n", (unsigned)d[0], (unsigned)d[1], (unsigned)d[2], (unsigned)d[3]);
		HWIndent(o);
		HWPrintf(o, "d4-d7  $%08X $%08X $%08X $%08X\n", (unsigned)d[4], (unsigned)d[5], (unsigned)d[6], (unsigned)d[7]);
		HWIndent(o);
		HWPrintf(o, "a0-a3  $%08X $%08X $%08X $%08X\n", (unsigned)a[0], (unsigned)a[1], (unsigned)a[2], (unsigned)a[3]);
		HWIndent(o);
		HWPrintf(o, "a4-a7  $%08X $%08X $%08X $%08X\n", (unsigned)a[4], (unsigned)a[5], (unsigned)a[6], (unsigned)a[7]);
	}
	HWEnd(o);
}

/* ------------------------------------------------------------------ */
/* Entry point                                                          */
/* ------------------------------------------------------------------ */

int VJHwDump(char *out, unsigned max, unsigned flags, unsigned frame) {
	HWOut o;
	GPUDbgRegs g;
	DSPDbgRegs d;
	JERRYDbgState j;

	memset(&o, 0, sizeof(o));
	o.buf = out;
	o.size = out ? max : 0;
	o.json = (flags & VJ_HWDUMP_JSON) ? 1 : 0;

	GPUDbgGetRegs(&g);
	DSPDbgGetRegs(&d);
	JERRYDbgGetState(&j);

	if (o.json) {
		HWPut(&o, "{");
		HWOpen(&o, HW_KIND_OBJ); /* sections are its members */
	} else
		HWPut(&o, "# Virtual Jaguar hardware state (docs/hw-state-dump.md)\n");
	HWDumpMeta(&o, frame);
	HWDumpTom(&o);
	HWDumpOp(&o);
	HWDumpBlitter(&o);
	HWDumpJerry(&o, &j);
	HWDumpInterrupts(&o, &g, &d, &j);
	HWDumpGpu(&o, &g);
	HWDumpDsp(&o, &d);
	HWDump68k(&o);
	if (o.json) {
		HWPut(&o, "\n");
		HWEnd(&o);
		HWPut(&o, "\n");
	}

	if (o.size > 0)
		o.buf[o.len < o.size ? o.len : o.size - 1] = '\0';
	return (int)o.len;
}
