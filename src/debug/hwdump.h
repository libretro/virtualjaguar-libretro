/*
 * hwdump.h -- one-shot hardware-state dump (issue #1324).
 *
 * Decodes the machine's registers into named fields, the way a development
 * emulator's --dump-hw does: TOM video timing and mode, the Object
 * Processor's display list (walked from OLP), the blitter, JERRY's timers,
 * interrupts and I2S, the GPU and DSP (both register banks), the 68000, and
 * the interrupt routing between them.  Plain text for people, JSON for tools.
 *
 * READ-ONLY.  The dump reads the emulator's register storage directly and
 * never goes through a bus read handler (several of those have side
 * effects: the blitter charges bus time, the D_FLAGS/G_FLAGS reads write the
 * live flags back, D_CTRL runs an HLE auto-clear, the 68000's SR read
 * rewrites regs.sr).  A dump taken between two retro_run() calls leaves the
 * machine, and therefore every later frame, bit-identical.
 *
 * Callers: the app debug interface (vj_debug_iface.hw_dump) and, through
 * it, test/tools/vjbench --dump-hw.  Format and fields:
 * docs/hw-state-dump.md.
 *
 * Strict C89.
 */
#ifndef VJ_HWDUMP_H
#define VJ_HWDUMP_H

#ifdef __cplusplus
extern "C" {
#endif

/* Flags for VJHwDump(); the same bits as VJ_DBG_HWDUMP_* in vj_debug_iface.h. */
#define VJ_HWDUMP_JSON 0x1u /* JSON instead of plain text */

/* The display-list walk stops after this many objects (the rest is reported
 * as truncated), so a corrupt or circular list can never run away. */
#define VJ_HWDUMP_MAX_OP_OBJECTS 512

/* Writes the dump to out[0..max-1], always NUL-terminated when max > 0, and
 * returns the length of the WHOLE dump (excluding the NUL), like snprintf:
 * a return >= max means it was cut; call again with return + 1 bytes.
 * out may be NULL when max is 0 (a size query).  `frame` is printed as the
 * dump's frame number.  It dumps whatever the storage holds; the caller
 * decides whether content is loaded (vj_debug_iface.hw_dump returns
 * VJ_DBG_ERR_STATE when it is not). */
int VJHwDump(char *out, unsigned max, unsigned flags, unsigned frame);

#ifdef __cplusplus
}
#endif

#endif /* VJ_HWDUMP_H */
