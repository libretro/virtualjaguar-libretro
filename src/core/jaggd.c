/*
 * jaggd.c -- Jaguar GameDrive (JagGD) flash cartridge emulation
 *
 * Implements the two things game code actually touches on a GameDrive
 * (issue #312, spec: docs/jgd-interface-notes.md):
 *
 *   1. The ASIC SPI mailbox at $F16002/$F16004/$F16005 (JERRY GPIO2),
 *      exactly as driven by RetroHQ's published gdbios_bindings.s:
 *      the GDWaitData handshake (HAVE_DATA bit 3 sequencing), the
 *      byte-exchange data register (bit 15 busy, bit 5 rx latch), and
 *      the two micro commands games issue raw: 12 (HW version) and
 *      $80 (fetch the GDBIOS blob).
 *
 *   2. 1 MB-granular bank switching of a 16 MB SDRAM image into the
 *      six cart-window pages ($8xxxxx..$Dxxxxx), reached exclusively
 *      through the GDBIOS blob ABI (functions 5/6) -- and since the
 *      emulated micro serves the blob, we serve our own ~200-byte 68K
 *      blob whose banking functions poke an emulator-defined backdoor
 *      register at $F16006.  BigPEmu does the same thing structurally
 *      (it cannot ship RetroHQ's copyrighted blob either).
 *
 *   3. The SD-card file API (#783): blob functions 9-16, 20-23 and 26
 *      (GD_CardIn, GD_FileOpen..GD_FileSize, GD_FileInfo, GD_DirOpen..
 *      GD_DirClose, GD_DebugString) answered from a host folder acting as
 *      the card -- jaggd_fs.c.  Each of those blob slots is one backdoor
 *      write ($C000 | function); the core services the call during that
 *      write from the 68K's d0/d1/a0/a1 and leaves the result in d0.
 *
 * Out of scope: GD menu, GPU/async reads (functions 2, 17-19, and the
 * GD_FREAD_GPU modes of FileRead -- those return -1), encrypted .jgd
 * images, .MRQ sidecars.  Serial numbers return zeros-with-success.
 */

#include "jaggd.h"

#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "jaggd_fs.h"
#include "jaguar.h"
#include "vjag_memory.h"
#include "m68kinterface.h"
#include "settings.h"

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

uint8_t  jgdActive = 0;
uint8_t  jgdWriteEnabled = 0;
/* hardware hazard checks (virtualjaguar_hw_hazards, see JGDHazard) */
uint8_t jgdPendingCall;           /* strict-mode call waiting for completion */
static uint8_t jgdHazardSeen;     /* one bit per kind, logged once */
static uint8_t jgdDebugSeen;
uint8_t  jgdPage[6] = { 0, 1, 2, 3, 4, 5 };
uint8_t *jgdROM = NULL;

static int jgdMode = JGD_MODE_AUTO;

/* virtualjaguar_jgd_sd_timing: an SD call takes the time a console's
 * GameDrive takes (NTSC console, GDBIOS CPU reads, measured with the
 * frame and line counters):
 *   GD_FileRead/Write  1.03 ms a call + 3.274 us a byte (305 KB/s)
 *   GD_FileSeek        3.72 ms
 *   GD_FileOpen        7.25 ms (with its GD_FileClose)
 * The call's work is done at once; the served stub then waits on
 * $F16006 reading non-zero, so interrupts run meanwhile, as they do
 * on the console (its GDBIOS is 68K code). */
#define JGD_US_READ_CALL   1030.0
#define JGD_US_READ_BYTE   3.274
#define JGD_US_SEEK        3720.0
#define JGD_US_OPEN        7250.0

static double jgdBusyUntilUs;

/* SPI engine.  Transactions complete instantly, so the busy bit (15)
 * always reads clear; HAVE_DATA (bit 3) and LATCH_FULL (bit 5) are the
 * only synthesized status bits.  State machine mirrors the exact code
 * shape of gdbios_bindings.s (see JGDStatusWrite below). */
enum
{
   JGD_SPI_IDLE = 0,   /* nothing in flight */
   JGD_SPI_START,      /* $0010 seen, awaiting the $0011 handshake ack */
   JGD_SPI_CMD,        /* collecting cmd lo/hi + param-size lo/hi */
   JGD_SPI_PARAMS,     /* collecting declared parameter bytes */
   JGD_SPI_PROC,       /* header+params complete, awaiting "process it" */
   JGD_SPI_RESP        /* serving the response FIFO */
};

#define JGD_ST_SLAVE_SELECT 0x0001
#define JGD_ST_HAVE_DATA    0x0008
#define JGD_ST_PACKET_START 0x0010
#define JGD_ST_LATCH_FULL   0x0020

#define JGD_PARAM_MAX 64

static uint8_t  spiState = JGD_SPI_IDLE;
static uint8_t  spiHaveData = 0;
static uint8_t  spiLatchFull = 0;
static uint8_t  spiRxLatch = 0;
static uint8_t  spiHdrCount = 0;
static uint16_t spiCmd = 0;
static uint16_t spiParamLen = 0;
static uint16_t spiParamCount = 0;
static uint8_t  spiParams[JGD_PARAM_MAX];
static uint16_t spiFifoLen = 0;
static uint16_t spiFifoPos = 0;
static uint8_t  spiFifo[JGD_FIFO_SIZE];

/* Backdoor pages latch: op $9xxx stages pages 0-2, op $Axxx applies
 * pages 3-5 together with the staged half. */
static uint16_t pagesLatch = 0;

/* ------------------------------------------------------------------ */
/* The served GDBIOS blob                                             */
/* ------------------------------------------------------------------ */
/*
 * Hand-assembled 68000, position independent (bra.w only), poking the
 * $F16006 backdoor for banking / write enable.  Layout per the blob
 * ABI in docs/jgd-interface-notes.md section 4:
 *   +0  u16 version ($0100), +2 u16 highest function (26),
 *   +N*4 four-byte entry slot for function N (jsr N*4(a6)).
 *
 * Backdoor word encoding (JGDControlWriteWord):
 *   $8000 | page<<4 | bank   set one page          (GD_ROMSetPage)
 *   $9000 | nibbles 0-2      stage pages 0-2       (GD_ROMSetPages)
 *   $A000 | nibbles 3-5      apply pages 3-5 + staged half
 *   $B000 | enable bit 0     ROM write enable      (GD_ROMWriteEnable)
 *   $C000 | function         SD host call (#783), 68K writer only
 */
static const uint8_t jgdBlob[] =
{
   /* 000 */ 0x01, 0x00,                     /* dc.w $0100  version        */
   /* 002 */ 0x00, 0x1A,                     /* dc.w 26     function count */
   /* 004 */ 0x4E, 0x75, 0x4E, 0x71,         /* f1  GD_Init:        rts    */
   /* 008 */ 0x4E, 0x75, 0x4E, 0x71,         /* f2  GD_InitGPURead: rts    */
   /* 00C */ 0x60, 0x00, 0x00, 0x5E,         /* f3  bra.w biosver (06C)    */
   /* 010 */ 0x60, 0x00, 0x00, 0x60,         /* f4  bra.w wren    (072)    */
   /* 014 */ 0x60, 0x00, 0x00, 0x6C,         /* f5  bra.w setpage (082)    */
   /* 018 */ 0x60, 0x00, 0x00, 0x84,         /* f6  bra.w setpages(09E)    */
   /* 01C */ 0x60, 0x00, 0x00, 0xA6,         /* f7  bra.w serial  (0C4)    */
   /* 020 */ 0x60, 0x00, 0x00, 0xA2,         /* f8  bra.w serial  (0C4)    */
   /* 024 */ 0x60, 0x00, 0x00, 0xAA,         /* f9  bra.w GD_CardIn (host 0D0) */
   /* 028 */ 0x60, 0x00, 0x00, 0xB0,         /* f10 bra.w GD_FileOpen (host 0DA) */
   /* 02C */ 0x60, 0x00, 0x00, 0xB6,         /* f11 bra.w GD_FileClose (host 0E4) */
   /* 030 */ 0x60, 0x00, 0x00, 0xBC,         /* f12 bra.w GD_FileSeek (host 0EE) */
   /* 034 */ 0x60, 0x00, 0x00, 0xC2,         /* f13 bra.w GD_FileRead (host 0F8) */
   /* 038 */ 0x60, 0x00, 0x00, 0xC8,         /* f14 bra.w GD_FileWrite (host 102) */
   /* 03C */ 0x60, 0x00, 0x00, 0xCE,         /* f15 bra.w GD_FileTell (host 10C) */
   /* 040 */ 0x60, 0x00, 0x00, 0xD4,         /* f16 bra.w GD_FileSize (host 116) */
   /* 044 */ 0x70, 0xFF, 0x4E, 0x75,         /* f17 GD_FileAsyncPos    */
   /* 048 */ 0x70, 0xFF, 0x4E, 0x75,         /* f18 GD_FileAsyncWait   */
   /* 04C */ 0x70, 0xFF, 0x4E, 0x75,         /* f19 GD_FileAsyncActive */
   /* 050 */ 0x60, 0x00, 0x00, 0xCE,         /* f20 bra.w GD_FileInfo (host 120) */
   /* 054 */ 0x60, 0x00, 0x00, 0xD4,         /* f21 bra.w GD_DirOpen (host 12A) */
   /* 058 */ 0x60, 0x00, 0x00, 0xDA,         /* f22 bra.w GD_DirRead (host 134) */
   /* 05C */ 0x60, 0x00, 0x00, 0xE0,         /* f23 bra.w GD_DirClose (host 13E) */
   /* 060 */ 0x4E, 0x75, 0x4E, 0x71,         /* f24 GD_Reset:       rts */
   /* 064 */ 0x4E, 0x75, 0x4E, 0x71,         /* f25 GD_SetLED:      rts */
   /* 068 */ 0x60, 0x00, 0x00, 0xDE,         /* f26 bra.w GD_DebugString (host 148) */
   /* biosver: */
   /* 06C */ 0x30, 0x3C, 0x01, 0x00,         /* move.w #$0100,d0 */
   /* 070 */ 0x4E, 0x75,                     /* rts */
   /* wren: (d0 = 1 enable / 0 disable) */
   /* 072 */ 0x02, 0x40, 0x00, 0x01,         /* andi.w #1,d0     */
   /* 076 */ 0x00, 0x40, 0xB0, 0x00,         /* ori.w #$B000,d0  */
   /* 07A */ 0x33, 0xC0, 0x00, 0xF1, 0x60, 0x06, /* move.w d0,$F16006 */
   /* 080 */ 0x4E, 0x75,                     /* rts */
   /* setpage: (d0 = page<<16 | bank) */
   /* 082 */ 0x32, 0x00,                     /* move.w d0,d1     */
   /* 084 */ 0x02, 0x41, 0x00, 0x0F,         /* andi.w #$F,d1    */
   /* 088 */ 0x48, 0x40,                     /* swap d0          */
   /* 08A */ 0xE9, 0x48,                     /* lsl.w #4,d0      */
   /* 08C */ 0x02, 0x40, 0x00, 0x70,         /* andi.w #$70,d0   */
   /* 090 */ 0x82, 0x40,                     /* or.w d0,d1       */
   /* 092 */ 0x00, 0x41, 0x80, 0x00,         /* ori.w #$8000,d1  */
   /* 096 */ 0x33, 0xC1, 0x00, 0xF1, 0x60, 0x06, /* move.w d1,$F16006 */
   /* 09C */ 0x4E, 0x75,                     /* rts */
   /* setpages: (d0 = u32, one bank nibble per page, LSN = page 0) */
   /* 09E */ 0x22, 0x00,                     /* move.l d0,d1     */
   /* 0A0 */ 0x02, 0x41, 0x0F, 0xFF,         /* andi.w #$FFF,d1  */
   /* 0A4 */ 0x00, 0x41, 0x90, 0x00,         /* ori.w #$9000,d1  */
   /* 0A8 */ 0x33, 0xC1, 0x00, 0xF1, 0x60, 0x06, /* move.w d1,$F16006 */
   /* 0AE */ 0x22, 0x00,                     /* move.l d0,d1     */
   /* 0B0 */ 0xE0, 0x89,                     /* lsr.l #8,d1      */
   /* 0B2 */ 0xE8, 0x89,                     /* lsr.l #4,d1      */
   /* 0B4 */ 0x02, 0x41, 0x0F, 0xFF,         /* andi.w #$FFF,d1  */
   /* 0B8 */ 0x00, 0x41, 0xA0, 0x00,         /* ori.w #$A000,d1  */
   /* 0BC */ 0x33, 0xC1, 0x00, 0xF1, 0x60, 0x06, /* move.w d1,$F16006 */
   /* 0C2 */ 0x4E, 0x75,                     /* rts */
   /* serial: (a0 = 16-byte buffer; zeros-with-success) */
   /* 0C4 */ 0x72, 0x03,                     /* moveq #3,d1      */
   /* 0C6 */ 0x42, 0x98,                     /* .l: clr.l (a0)+  */
   /* 0C8 */ 0x51, 0xC9, 0xFF, 0xFC,         /* dbra d1,.l       */
   /* 0CC */ 0x70, 0x00,                     /* moveq #0,d0      */
   /* 0CE */ 0x4E, 0x75,                     /* rts */
   /* Host calls (#783): one backdoor write, $C000 | function.  The core
    * services the call during that write -- it reads d0/d1/a0/a1, does the
    * I/O against the host SD folder, and leaves the result in d0 -- so the
    * stub is just the write and an rts. */
   /* 0D0 */ 0x33, 0xFC, 0xC0, 0x09, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C009,$F16006 (GD_CardIn) */
   /* 0D8 */ 0x4E, 0x75,                     /* rts */
   /* 0DA */ 0x33, 0xFC, 0xC0, 0x0A, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00A,$F16006 (GD_FileOpen) */
   /* 0E2 */ 0x4E, 0x75,                     /* rts */
   /* 0E4 */ 0x33, 0xFC, 0xC0, 0x0B, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00B,$F16006 (GD_FileClose) */
   /* 0EC */ 0x4E, 0x75,                     /* rts */
   /* 0EE */ 0x33, 0xFC, 0xC0, 0x0C, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00C,$F16006 (GD_FileSeek) */
   /* 0F6 */ 0x4E, 0x75,                     /* rts */
   /* 0F8 */ 0x33, 0xFC, 0xC0, 0x0D, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00D,$F16006 (GD_FileRead) */
   /* 100 */ 0x4E, 0x75,                     /* rts */
   /* 102 */ 0x33, 0xFC, 0xC0, 0x0E, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00E,$F16006 (GD_FileWrite) */
   /* 10A */ 0x4E, 0x75,                     /* rts */
   /* 10C */ 0x33, 0xFC, 0xC0, 0x0F, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C00F,$F16006 (GD_FileTell) */
   /* 114 */ 0x4E, 0x75,                     /* rts */
   /* 116 */ 0x33, 0xFC, 0xC0, 0x10, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C010,$F16006 (GD_FileSize) */
   /* 11E */ 0x4E, 0x75,                     /* rts */
   /* 120 */ 0x33, 0xFC, 0xC0, 0x14, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C014,$F16006 (GD_FileInfo) */
   /* 128 */ 0x4E, 0x75,                     /* rts */
   /* 12A */ 0x33, 0xFC, 0xC0, 0x15, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C015,$F16006 (GD_DirOpen) */
   /* 132 */ 0x4E, 0x75,                     /* rts */
   /* 134 */ 0x33, 0xFC, 0xC0, 0x16, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C016,$F16006 (GD_DirRead) */
   /* 13C */ 0x4E, 0x75,                     /* rts */
   /* 13E */ 0x33, 0xFC, 0xC0, 0x17, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C017,$F16006 (GD_DirClose) */
   /* 146 */ 0x4E, 0x75,                     /* rts */
   /* 148 */ 0x33, 0xFC, 0xC0, 0x1A, 0x00, 0xF1, 0x60, 0x06, /* move.w #$C01A,$F16006 (GD_DebugString) */
   /* 150 */ 0x4E, 0x75                      /* rts */
};

#define JGD_BLOB_SIZE ((uint16_t)sizeof(jgdBlob))

/* HW version response (cmd 12): high word firmware, low word ASIC,
 * BCD.  Any firmware >= $0111 satisfies the GD_Install gate. */
#define JGD_FW_VERSION   0x0300
#define JGD_ASIC_VERSION 0x0102

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

void JGDSetMode(int mode)
{
   jgdMode = mode;
}


int JGDGetMode(void)
{
   return jgdMode;
}


static void JGDSpiReset(void)
{
   spiState = JGD_SPI_IDLE;
   spiHaveData = 0;
   spiLatchFull = 0;
   spiRxLatch = 0;
   spiHdrCount = 0;
   spiCmd = 0;
   spiParamLen = 0;
   spiParamCount = 0;
   spiFifoLen = 0;
   spiFifoPos = 0;
   memset(spiParams, 0, sizeof(spiParams));
   memset(spiFifo, 0, sizeof(spiFifo));
   pagesLatch = 0;
}


void JGDReset(void)
{
   unsigned i;

   for (i = 0; i < 6; i++)
      jgdPage[i] = (uint8_t)i;
   jgdWriteEnabled = 0;
   jgdPendingCall = 0;
   jgdHazardSeen = 0;
   jgdDebugSeen = 0;
   /* A call cut short by the reset must not delay the next one. */
   jgdBusyUntilUs = 0;
   JGDSpiReset();
   /* The program that opened them is gone. */
   JGDFSCloseAll();
}


void JGDUnload(void)
{
   JGDReset();
   jgdActive = 0;
   if (jgdROM)
   {
      free(jgdROM);
      jgdROM = NULL;
   }
}


void JGDDone(void)
{
   /* iOS cannot dlclose cores: every static must return to its
    * power-on value here (see CLAUDE.md / feedback_ios_static_state). */
   JGDUnload();
   jgdMode = JGD_MODE_AUTO;
   JGDFSDone();
}


void JGDLoadROM(const uint8_t *buffer, uint32_t size)
{
   int wantActive;

   JGDUnload();

   if (!buffer || size == 0 || size > JGD_ROM_SIZE)
      return;

   wantActive = (jgdMode == JGD_MODE_ENABLED)
      || (jgdMode == JGD_MODE_AUTO && size > JGD_AUTO_THRESHOLD);

   if (!wantActive)
      return;

   jgdROM = (uint8_t *)malloc(JGD_ROM_SIZE);
   if (!jgdROM)
   {
      LOG_ERR("[JGD] failed to allocate 16 MB SDRAM image; GameDrive disabled\n");
      return;
   }

   memcpy(jgdROM, buffer, size);
   if (size < JGD_ROM_SIZE)
      memset(jgdROM + size, 0, JGD_ROM_SIZE - size);

   jgdActive = 1;
   LOG_INF("[JGD] GameDrive emulation active (%s, image %u bytes)\n",
           jgdMode == JGD_MODE_ENABLED ? "forced" : "auto", (unsigned)size);
}


void JGDWriteROM8(uint32_t off, uint8_t v)
{
   jgdROM[((uint32_t)jgdPage[off >> 20] << 20) | (off & 0xFFFFF)] = v;
}

/* ------------------------------------------------------------------ */
/* SPI engine                                                         */
/* ------------------------------------------------------------------ */

static void JGDFifoPush(uint8_t b)
{
   if (spiFifoLen < JGD_FIFO_SIZE)
      spiFifo[spiFifoLen++] = b;
}


static uint8_t JGDFifoPop(void)
{
   if (spiFifoPos < spiFifoLen)
      return spiFifo[spiFifoPos++];
   return 0;
}


/* Fill the response FIFO for the completed command.  Responses stream
 * high byte first (GDExchangeWord reassembles rx1<<8 | rx2). */
static void JGDProcessCommand(void)
{
   uint16_t i;

   spiFifoLen = 0;
   spiFifoPos = 0;

   switch (spiCmd)
   {
      case 12:  /* HW version: u32, firmware word then ASIC word */
         JGDFifoPush((uint8_t)(JGD_FW_VERSION >> 8));
         JGDFifoPush((uint8_t)(JGD_FW_VERSION & 0xFF));
         JGDFifoPush((uint8_t)(JGD_ASIC_VERSION >> 8));
         JGDFifoPush((uint8_t)(JGD_ASIC_VERSION & 0xFF));
         break;

      case 0x80: /* Fetch GDBIOS: u16 size, then the blob */
         if (jgdSdTiming)
         {
            /* The timed blob: the SD stubs that take time end in a
             * branch to a wait appended after the blob, not an rts:
             *    wait: tst.w $F16006 / bne.s wait / rts */
            static const uint8_t wait[] = { 0x4A, 0x79, 0x00, 0xF1, 0x60, 0x06, 0x66, 0xF8, 0x4E, 0x75 };
            static const uint16_t rts_at[] = { 0x0E2, 0x0F6, 0x100, 0x10A };   /* open, seek, read, write */
            uint16_t size = (uint16_t)(JGD_BLOB_SIZE + sizeof(wait));
            unsigned k;
            JGDFifoPush((uint8_t)(size >> 8));
            JGDFifoPush((uint8_t)(size & 0xFF));
            for (i = 0; i < JGD_BLOB_SIZE; i++)
            {
               uint8_t b = jgdBlob[i];
               for (k = 0; k < sizeof(rts_at) / sizeof(rts_at[0]); k++)
               {
                  if (i == rts_at[k])
                     b = 0x60;                                   /* bra.s wait */
                  else if (i == (uint32_t)rts_at[k] + 1)
                     b = (uint8_t)(JGD_BLOB_SIZE - (rts_at[k] + 2));
               }
               JGDFifoPush(b);
            }
            for (k = 0; k < sizeof(wait); k++)
               JGDFifoPush(wait[k]);
            break;
         }
         JGDFifoPush((uint8_t)(JGD_BLOB_SIZE >> 8));
         JGDFifoPush((uint8_t)(JGD_BLOB_SIZE & 0xFF));
         for (i = 0; i < JGD_BLOB_SIZE; i++)
            JGDFifoPush(jgdBlob[i]);
         break;

      default:  /* unknown command: zero-filled response */
         break;
   }
}


/* ASIC_SPI_STATUS write.  Decoded per the gdbios_bindings.s sequences:
 *
 *   $0000            end of packet / deselect     -> engine idle
 *   $0010 (START)    "attention": begin a packet, or "process it GD!"
 *                    after the header/params, or a block boundary in
 *                    the response -> HAVE_DATA drops
 *   $0011 (START|SS) GDWaitData handshake ack -> HAVE_DATA rises
 */
static void JGDStatusWrite(uint16_t v)
{
   if (v == 0)
   {
      /* clr.w ASIC_SPI_STATUS: end of packet. */
      spiState = JGD_SPI_IDLE;
      spiHaveData = 0;
      spiFifoLen = 0;
      spiFifoPos = 0;
      spiHdrCount = 0;
      return;
   }

   if (!(v & JGD_ST_PACKET_START))
      return;

   if (v & JGD_ST_SLAVE_SELECT)
   {
      /* Handshake ack: slave raises HAVE_DATA. */
      spiHaveData = 1;
      if (spiState == JGD_SPI_START || spiState == JGD_SPI_IDLE)
      {
         spiState = JGD_SPI_CMD;
         spiHdrCount = 0;
      }
      /* JGD_SPI_RESP: stay -- next block ready. */
      return;
   }

   /* Plain PACKET_START. */
   spiHaveData = 0;
   if (spiState == JGD_SPI_IDLE)
   {
      spiState = JGD_SPI_START;
      spiFifoLen = 0;
      spiFifoPos = 0;
      spiHdrCount = 0;
   }
   else if (spiState == JGD_SPI_PROC)
   {
      JGDProcessCommand();
      spiState = JGD_SPI_RESP;
   }
   /* JGD_SPI_RESP / others: block boundary, nothing to do. */
}


/* ASIC_SPI_DATA write: clock one byte exchange (tx = low byte). */
static void JGDDataWrite(uint16_t v)
{
   uint8_t tx = (uint8_t)(v & 0xFF);
   uint8_t rx = 0;

   switch (spiState)
   {
      case JGD_SPI_CMD:
         switch (spiHdrCount)
         {
            case 0: spiCmd = tx;                            break;
            case 1: spiCmd |= (uint16_t)tx << 8;            break;
            case 2: spiParamLen = tx;                       break;
            default:
               spiParamLen |= (uint16_t)tx << 8;
               spiParamCount = 0;
               spiState = spiParamLen ? JGD_SPI_PARAMS : JGD_SPI_PROC;
               break;
         }
         if (spiHdrCount < 3)
            spiHdrCount++;
         break;

      case JGD_SPI_PARAMS:
         if (spiParamCount < JGD_PARAM_MAX)
            spiParams[spiParamCount] = tx;
         spiParamCount++;
         if (spiParamCount >= spiParamLen)
            spiState = JGD_SPI_PROC;
         break;

      case JGD_SPI_RESP:
         rx = JGDFifoPop();
         break;

      default:
         break;
   }

   spiRxLatch = rx;
   spiLatchFull = 1;
}


/* ------------------------------------------------------------------ */
/* SD host calls (#783)                                               */
/* ------------------------------------------------------------------ */

#define JGD_ADDR_LIMIT 0x01000000u   /* the 68K's 24-bit bus */
#define JGD_IO_CHUNK   4096u

/* NUL-terminated path/string from emulated memory, capped at 255 chars.
 * NULL if there is no terminator in range (the ROM is untrusted). */
static const char *JGDReadCString(uint32_t addr, char *out, uint32_t cap)
{
   uint32_t i;

   for (i = 0; i < cap; i++)
   {
      if (addr + i >= JGD_ADDR_LIMIT)
         return NULL;
      out[i] = (char)JaguarReadByte(addr + i, M68K);
      if (out[i] == '\0')
         return out;
   }
   return NULL;
}

static int JGDRangeOK(uint32_t addr, uint32_t len)
{
   return addr < JGD_ADDR_LIMIT && len <= JGD_ADDR_LIMIT - addr;
}

/* Copy host bytes into emulated memory through the bus, so every watcher
 * (vjtrace, blit memo, idle-skip) sees the write as the 68K's. */
static void JGDPutBytes(uint32_t addr, const uint8_t *src, uint32_t len)
{
   uint32_t i;
   for (i = 0; i < len; i++)
      JaguarWriteByte(addr + i, src[i], M68K);
}

static int32_t JGDHostRead(uint32_t handle, uint32_t flags, uint32_t addr,
                           uint32_t len, uint32_t *moved)
{
   uint8_t buf[JGD_IO_CHUNK];
   uint32_t done = 0;

   *moved = 0;

   /* GD_FREAD_GPU / _ASYNC need the GPU read handler: not emulated. */
   if (flags != 0 || !JGDRangeOK(addr, len))
      return -1;
   while (done < len)
   {
      uint32_t want = len - done, got = 0;
      if (want > JGD_IO_CHUNK)
         want = JGD_IO_CHUNK;
      if (JGDFSRead(handle, buf, want, &got) < 0)
         return -1;
      JGDPutBytes(addr + done, buf, got);
      done += got;
      if (got < want)
         break;               /* end of file: success, as FatFs */
   }
   *moved = done;
   return 0;
}

static int32_t JGDHostWrite(uint32_t handle, uint32_t addr, uint32_t len)
{
   uint8_t buf[JGD_IO_CHUNK];
   uint32_t done = 0, i;

   if (!JGDRangeOK(addr, len))
      return -1;
   while (done < len)
   {
      uint32_t n = len - done;
      if (n > JGD_IO_CHUNK)
         n = JGD_IO_CHUNK;
      for (i = 0; i < n; i++)
         buf[i] = JaguarReadByte(addr + done + i, M68K);
      if (JGDFSWrite(handle, buf, n) < 0)
         return -1;
      done += n;
   }
   return 0;
}

/* ---- hardware hazard checks (virtualjaguar_hw_hazards) ----
 *
 * Calls a real GameDrive hangs on -- no error back, no crash to catch, and no
 * uploads taken until the console is power-cycled -- that the folder-backed
 * stand-in otherwise answers.  Found on a console (NTSC, GameDrive with
 * GDBIOS 1.x): each is logged once (warn); strict also hangs the 68K until the mode changes or the console resets. */

static int JGDHazard(unsigned fn, unsigned kind, const char *what)
{
   if (hwHazards == HAZARDS_OFF)
      return 0;
   if (!(jgdHazardSeen & (1u << kind)))
   {
      jgdHazardSeen |= (uint8_t)(1u << kind);
      LOG_WRN("[hazard] JGD: %s%s\n", what,
              hwHazards == HAZARDS_STRICT ? " -- halted here, as the GameDrive hangs" : "");
   }
   if (hwHazards != HAZARDS_STRICT)
      return 0;
   jgdPendingCall = (uint8_t)fn;
   m68k_end_timeslice();
   return 1;
}

/* The call just answered keeps the card busy for us more microseconds. */
static void JGDBusy(double us)
{
   double from;

   if (!jgdSdTiming)
      return;
   /* A call made from an interrupt while another waits comes after it:
    * the card does one thing at a time, and the first call's wait must
    * not end early. */
   from = JaguarClockUs();
   if (jgdBusyUntilUs > from)
      from = jgdBusyUntilUs;
   jgdBusyUntilUs = from + us;
}

static void JGDHostCall(unsigned fn)
{
   uint32_t d0 = m68k_get_reg(NULL, M68K_REG_D0);
   uint32_t d1 = m68k_get_reg(NULL, M68K_REG_D1);
   uint32_t a0 = m68k_get_reg(NULL, M68K_REG_A0);
   uint32_t a1 = m68k_get_reg(NULL, M68K_REG_A1);
   uint32_t h  = d0 & 0xFFFF;
   uint32_t flags = d0 >> 16;
   char path[JGDFS_PATH_MAX];
   uint8_t info[JGDFS_INFO_LONG_SIZE];
   int32_t res = -1;
   int lng;
   uint32_t at, size;

   if (hwHazards != HAZARDS_OFF)
   {
      if (fn == 13 && d1 && !flags && JGDRangeOK(a0, d1) && JGDFSReadable(h))
      {
         if ((a0 & 3)
             && JGDHazard(fn, 1, "GD_FileRead into a buffer not on a 4-byte boundary"))
            return;
         at = JGDFSTell(h);
         size = JGDFSSize(h);
         if (d1 && at != 0xFFFFFFFFu && size != 0xFFFFFFFFu
             && (at >= size || d1 > size - at)
             && JGDHazard(fn, 2, "GD_FileRead past the end of the file (seen hanging with a 32 KB read)"))
            return;
      }
   }

   switch (fn)
   {
      case 9:   /* GD_CardIn */
         res = JGDFSCardIn() ? 1 : 0;
         break;
      case 10:  /* GD_FileOpen: a0 path, d0 mode */
         if (JGDReadCString(a0, path, sizeof(path)))
         {
            res = JGDFSOpenLimited(path, h, hwHazards == HAZARDS_OFF ? 0 : 5);
            if (res == JGDFS_OPEN_LIMIT)
            {
               if (JGDHazard(fn, 0, "GD_FileOpen with five files open (the GameDrive hangs on a sixth)"))
                  return;
               res = JGDFSOpen(path, h);
            }
         }
         JGDBusy(JGD_US_OPEN);
         break;
      case 11:  /* GD_FileClose */
         res = JGDFSClose(h);
         break;
      case 12:  /* GD_FileSeek: d0 whence<<16|handle, d1 offset */
         res = JGDFSSeek(h, flags, (int32_t)d1);
         JGDBusy(JGD_US_SEEK);
         break;
      case 13:  /* GD_FileRead: d0 flags<<16|handle, a0 buffer, d1 size */
      {
         uint32_t moved;
         res = JGDHostRead(h, flags, a0, d1, &moved);
         /* by the bytes moved: a read past the file's end is a short one */
         JGDBusy(JGD_US_READ_CALL + JGD_US_READ_BYTE * (double)moved);
      }
         break;
      case 14:  /* GD_FileWrite: d0 handle, a0 buffer, d1 size */
         res = JGDHostWrite(h, a0, d1);
         JGDBusy(JGD_US_READ_CALL + JGD_US_READ_BYTE * (res >= 0 ? (double)d1 : 0.0));
         break;
      case 15:  /* GD_FileTell */
         res = (int32_t)JGDFSTell(h);
         break;
      case 16:  /* GD_FileSize */
         res = (int32_t)JGDFSSize(h);
         break;
      case 20:  /* GD_FileInfo: a0 path, a1 buffer, d0 bit0 long name */
         lng = (d0 & 1) ? 1 : 0;
         if (JGDReadCString(a0, path, sizeof(path))
             && JGDRangeOK(a1, lng ? JGDFS_INFO_LONG_SIZE
                                    : JGDFS_INFO_SHORT_SIZE))
         {
            res = JGDFSInfo(path, info, lng);
            if (res >= 0)
               JGDPutBytes(a1, info, lng ? JGDFS_INFO_LONG_SIZE
                                          : JGDFS_INFO_SHORT_SIZE);
         }
         break;
      case 21:  /* GD_DirOpen: a0 path */
         if (JGDReadCString(a0, path, sizeof(path)))
            res = JGDFSDirOpen(path);
         break;
      case 22:  /* GD_DirRead: d0 flags<<16|handle, a0 buffer */
         lng = (flags & 1) ? 1 : 0;
         if (JGDRangeOK(a0, lng ? JGDFS_INFO_LONG_SIZE
                                : JGDFS_INFO_SHORT_SIZE))
         {
            /* JGDFSDirRead leaves `info` untouched on a bad handle; zero it
             * so no host stack bytes reach emulated RAM. */
            memset(info, 0, sizeof(info));
            res = JGDFSDirRead(h, info, lng);
            /* The end-of-directory record (zeroed name) is written too. */
            JGDPutBytes(a0, info, lng ? JGDFS_INFO_LONG_SIZE
                                       : JGDFS_INFO_SHORT_SIZE);
         }
         break;
      case 23:  /* GD_DirClose */
         res = JGDFSDirClose(h);
         break;
      case 26:  /* GD_DebugString: a0 C string -> the log */
         if (JGDReadCString(a0, path, sizeof(path)))
         {
            if (jgdDebugSeen && JGDHazard(fn, 3, "a repeated GD_DebugString with nothing reading the GameDrive's USB port"))
               return;
            jgdDebugSeen = 1;
            LOG_INF("[JGD] debug: %s\n", path);
         }
         res = 0;
         break;
      default:
         break;
   }
   m68k_set_reg(M68K_REG_D0, (unsigned int)res);
}

/* Backdoor register (see the blob's op encoding above). */
static void JGDBackdoorWrite(uint16_t v, uint32_t who)
{
   unsigned page;

   switch (v & 0xF000)
   {
      case 0x8000:
         page = (v >> 4) & 0x7;
         if (page < 6)
            jgdPage[page] = (uint8_t)(v & 0xF);
         break;
      case 0x9000:
         pagesLatch = v & 0x0FFF;
         break;
      case 0xA000:
         jgdPage[0] = (uint8_t)(pagesLatch & 0xF);
         jgdPage[1] = (uint8_t)((pagesLatch >> 4) & 0xF);
         jgdPage[2] = (uint8_t)((pagesLatch >> 8) & 0xF);
         jgdPage[3] = (uint8_t)(v & 0xF);
         jgdPage[4] = (uint8_t)((v >> 4) & 0xF);
         jgdPage[5] = (uint8_t)((v >> 8) & 0xF);
         break;
      case 0xB000:
         jgdWriteEnabled = (uint8_t)(v & 1);
         break;
      case 0xC000:
         /* Only the 68K runs the blob.  The write is synchronous on the
          * 68K bus and the stub's move.w #imm,abs.l never touches d0, so
          * the result set here is what the stub's rts returns. */
         if (who == M68K)
            JGDHostCall(v & 0xFF);
         break;
      default:
         break;
   }
}

/* ------------------------------------------------------------------ */
/* JERRY register window                                              */
/* ------------------------------------------------------------------ */

uint16_t JGDControlReadWord(uint32_t offset)
{
   switch (offset & 0xFFFFFFFE)
   {
      case JGD_ASIC_SPI_STATUS:
         /* Busy (bit 15) never set: exchanges complete instantly. */
         return (uint16_t)((spiHaveData ? JGD_ST_HAVE_DATA : 0)
                           | (spiLatchFull ? JGD_ST_LATCH_FULL : 0));
      case JGD_ASIC_SPI_DATA:
         /* Word read drains the rx latch (the pre-install "in case of
          * FIFO DMA termination" drain loop in GD_Install). */
         spiLatchFull = 0;
         return spiRxLatch;
      case JGD_BACKDOOR:
         /* The timed blob's wait: non-zero while an SD call's time runs. */
         return (uint16_t)(jgdSdTiming && JaguarClockUs() < jgdBusyUntilUs);
      default:
         return 0;
   }
}


uint8_t JGDControlReadByte(uint32_t offset)
{
   uint16_t w;

   if (offset == JGD_ASIC_SPI_DATA + 1)
   {
      /* ASIC_SPI_DATA_BYTE: the received byte. */
      spiLatchFull = 0;
      return spiRxLatch;
   }

   w = JGDControlReadWord(offset & 0xFFFFFFFE);
   return (offset & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);
}


/* What JGDControlReadByte returns, without draining the rx latch: for
 * the debugger.  STATUS and BACKDOOR reads change nothing already. */
uint8_t JGDControlPeekByte(uint32_t offset)
{
   uint16_t w;

   if ((offset & 0xFFFFFFFE) == JGD_ASIC_SPI_DATA)
      w = spiRxLatch;
   else
      w = JGDControlReadWord(offset & 0xFFFFFFFE);
   return (offset & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);
}


/* Finish the blocked call before releasing the CPU at its next instruction. */
void JGDResumeCall(void)
{
   unsigned fn = jgdPendingCall;
   jgdPendingCall = 0;
   JGDHostCall(fn);
}

void JGDControlWriteWord(uint32_t offset, uint16_t data, uint32_t who)
{
   switch (offset & 0xFFFFFFFE)
   {
      case JGD_ASIC_SPI_STATUS:
         JGDStatusWrite(data);
         break;
      case JGD_ASIC_SPI_DATA:
         JGDDataWrite(data);
         break;
      case JGD_BACKDOOR:
         JGDBackdoorWrite(data, who);
         break;
      default:
         break;
   }
}


void JGDControlWriteByte(uint32_t offset, uint8_t data, uint32_t who)
{
   /* Byte writes are not used by the published bindings; approximate
    * them as a word write carrying the byte in the low lane. */
   JGDControlWriteWord(offset & 0xFFFFFFFE, data, who);
}

/* ------------------------------------------------------------------ */
/* Savestate                                                          */
/* ------------------------------------------------------------------ */

#include "state.h"

/* Fixed-size chunk.  Deliberately all-zero while inactive so states of
 * non-GD content keep a zero tail (test_state_compat's dac_block_is_last
 * structural check relies on trailing chunks being zero there). */

size_t JGDStateSave(uint8_t *buf)
{
   uint8_t *start = buf;
   uint16_t zero16 = 0;
   unsigned i;

   if (!jgdActive)
   {
      static const uint8_t zeros[16] = { 0 };
      STATE_SAVE_BUF(buf, zeros, 16);            /* flags/pages/spi bytes */
      for (i = 0; i < 5; i++)
         STATE_SAVE_VAR(buf, zero16);            /* latch/cmd/len/count/fifoLen */
      STATE_SAVE_VAR(buf, zero16);               /* fifoPos */
      {
         uint8_t zfifo[JGD_FIFO_SIZE];
         memset(zfifo, 0, sizeof(zfifo));
         STATE_SAVE_BUF(buf, zfifo, JGD_FIFO_SIZE);
      }
      return (size_t)(buf - start);
   }

   STATE_SAVE_VAR(buf, jgdActive);
   STATE_SAVE_VAR(buf, jgdWriteEnabled);
   STATE_SAVE_BUF(buf, jgdPage, 6);
   STATE_SAVE_VAR(buf, spiState);
   STATE_SAVE_VAR(buf, spiHaveData);
   STATE_SAVE_VAR(buf, spiLatchFull);
   STATE_SAVE_VAR(buf, spiRxLatch);
   STATE_SAVE_VAR(buf, spiHdrCount);
   STATE_SAVE_VAR(buf, jgdPendingCall);
   STATE_SAVE_VAR(buf, jgdHazardSeen);
   STATE_SAVE_VAR(buf, jgdDebugSeen);
   STATE_SAVE_VAR(buf, pagesLatch);
   STATE_SAVE_VAR(buf, spiCmd);
   STATE_SAVE_VAR(buf, spiParamLen);
   STATE_SAVE_VAR(buf, spiParamCount);
   STATE_SAVE_VAR(buf, spiFifoLen);
   STATE_SAVE_VAR(buf, spiFifoPos);
   STATE_SAVE_BUF(buf, spiFifo, JGD_FIFO_SIZE);

   return (size_t)(buf - start);
}


size_t JGDStateLoad(const uint8_t *buf)
{
   const uint8_t *start = buf;
   uint8_t active;
   unsigned i;

   /* A state taken inside a timed SD call resumes with the call done:
    * the wait is not in the state (its chunk stays as it was). */
   jgdBusyUntilUs = 0;

   STATE_LOAD_VAR(buf, active);
   STATE_LOAD_VAR(buf, jgdWriteEnabled);
   STATE_LOAD_BUF(buf, jgdPage, 6);
   STATE_LOAD_VAR(buf, spiState);
   STATE_LOAD_VAR(buf, spiHaveData);
   STATE_LOAD_VAR(buf, spiLatchFull);
   STATE_LOAD_VAR(buf, spiRxLatch);
   STATE_LOAD_VAR(buf, spiHdrCount);
   STATE_LOAD_VAR(buf, jgdPendingCall);
   STATE_LOAD_VAR(buf, jgdHazardSeen);
   STATE_LOAD_VAR(buf, jgdDebugSeen);
   STATE_LOAD_VAR(buf, pagesLatch);
   STATE_LOAD_VAR(buf, spiCmd);
   STATE_LOAD_VAR(buf, spiParamLen);
   STATE_LOAD_VAR(buf, spiParamCount);
   STATE_LOAD_VAR(buf, spiFifoLen);
   STATE_LOAD_VAR(buf, spiFifoPos);
   STATE_LOAD_BUF(buf, spiFifo, JGD_FIFO_SIZE);

   if (!active || !jgdROM)
   {
      /* State written without GD banking (or the current session has
       * no 16 MB image to bank): back to the reset mapping. */
      JGDReset();
   }
   else
   {
      /* Sanitize untrusted fields so a corrupt state cannot index out
       * of range. */
      for (i = 0; i < 6; i++)
         jgdPage[i] &= 0xF;
      jgdWriteEnabled &= 1;
      if (jgdPendingCall != 10 && jgdPendingCall != 13 && jgdPendingCall != 26)
         jgdPendingCall = 0;
      if (spiState > JGD_SPI_RESP)
         spiState = JGD_SPI_IDLE;
      if (spiFifoLen > JGD_FIFO_SIZE)
         spiFifoLen = JGD_FIFO_SIZE;
      if (spiFifoPos > spiFifoLen)
         spiFifoPos = spiFifoLen;
      if (spiParamCount > JGD_PARAM_MAX)
         spiParamCount = JGD_PARAM_MAX;
      if (spiHdrCount > 3)
         spiHdrCount = 3;
   }

   return (size_t)(buf - start);
}
