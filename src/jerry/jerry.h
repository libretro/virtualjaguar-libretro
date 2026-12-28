//
// JERRY.H: Header file
//

#ifndef __JERRY_H__
#define __JERRY_H__

#include <boolean.h>

#include "vjag_memory.h"

#ifdef __cplusplus
extern "C" {
#endif

void JERRYInit(void);
void JERRYReset(void);
void JERRYDone(void);

uint8_t JERRYReadByte(uint32_t offset, uint32_t who);
/* JERRYReadByte(offset, DEBUGGER) without any register read side effect. */
uint8_t JERRYPeekByte(uint32_t offset);
uint16_t JERRYReadWord(uint32_t offset, uint32_t who);
void JERRYWriteByte(uint32_t offset, uint8_t data, uint32_t who);
void JERRYWriteWord(uint32_t offset, uint16_t data, uint32_t who);

void JERRYExecPIT(uint32_t cycles);
void JERRYI2SExec(uint32_t cycles);

int JERRYGetPIT1Frequency(void);
int JERRYGetPIT2Frequency(void);

/* Read-only snapshot for the hardware-state dump (src/debug/hwdump.c,
 * issue #1324): the programmed timer values, whether each timer has an
 * event scheduled (and how long until it fires), and the J_INT enable /
 * pending latches.  Reads only; never touches the event queue. */
typedef struct
{
	uint32_t pit1_pre, pit1_div; /* JPIT1 / JPIT2 as programmed */
	uint32_t pit2_pre, pit2_div; /* JPIT3 / JPIT4 as programmed */
	int pit1_running, pit2_running;
	double pit1_due_us, pit2_due_us; /* until the next expiry; -1 when stopped */
	int i2s_running;
	double i2s_due_us;
	uint16_t int_enable;  /* J_INT enables (bits 0-5)          */
	uint16_t int_pending; /* J_INT pending latches (bits 0-5)  */
} JERRYDbgState;
void JERRYDbgGetState(JERRYDbgState *o);

// 68000 Interrupt bit positions (enabled at $F10020)

enum
{
   IRQ2_EXTERNAL=0x01,
   IRQ2_DSP=0x02,
   IRQ2_TIMER1=0x04,
   IRQ2_TIMER2=0x08,
   IRQ2_ASI=0x10,
   IRQ2_SSI=0x20
};

bool JERRYIRQEnabled(int irq);
bool JERRYIRQRequestActive(void);
void JERRYSetPendingIRQ(int irq);

// This should stay inside this file, but it's here for now...
// Need to set up an interface function so that this can go back
void JERRYI2SCallback(void);
void JERRYRescheduleI2S(void);

// External variables

extern int32_t JERRYI2SInterruptTimer;

#ifdef __cplusplus
}
#endif

#endif
