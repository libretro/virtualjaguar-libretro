/*
 * budboot.h -- budboot, a free boot ROM for the Atari Jaguar.
 *
 * budboot is Copyright (c) 2026 Budfolk and is used under the MIT licence.
 * See src/bios/budboot/LICENSE and src/bios/budboot/README.md.
 */

#ifndef __BUDBOOT_H__
#define __BUDBOOT_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <boolean.h>

/* The boot ROM window at $E00000 is 128 KB.  budboot's code is far smaller;
 * upstream pads the rest of the image with $FF, and so does BudbootStage. */
#define BUDBOOT_ROM_SIZE   0x20000
#define BUDBOOT_CODE_SIZE  1260

/* budboot's own BRA.S * (the halt loop of its 'rejected' routine).  The
 * reset code parks unset exception vectors on a boot ROM halt loop; the
 * Atari images have theirs at another address (BIOS_ROM_PARK_PC). */
#define BUDBOOT_PARK_PC    0x00E002C8UL

extern const uint8_t budbootCode[BUDBOOT_CODE_SIZE];

/* Fill the 128 KB boot ROM window with the budboot image. */
void BudbootStage(uint8_t *window);

/* True when the boot ROM window holds this budboot build. */
bool BudbootIsStaged(const uint8_t *window);

#ifdef __cplusplus
}
#endif

#endif /* __BUDBOOT_H__ */
