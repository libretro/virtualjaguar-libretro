//
// FILE.CPP
//
// File support
// by James Hammons
// (C) 2010 Underground Software
//
// JLH = James Hammons <jlhamm@acm.org>
//
// Who  When        What
// ---  ----------  -------------------------------------------------------------
// JLH  01/16/2010  Created this log ;-)
// JLH  02/28/2010  Added functions to look inside .ZIP files and handle contents
// JLH  06/01/2012  Added function to check ZIP file CRCs against file DB
//

#include "file.h"

#include <stdarg.h>
#include <string.h>
#include "crc32.h"
#include "filedb.h"
#include "eeprom.h"
#include "jaggd.h"
#include "jaguar.h"
#include "log.h"
#include "vjag_memory.h"

/* Some circulating cartridge dumps carry a copier/dumper header glued to the
 * front of an otherwise byte-perfect image.  "Brutal Sports Football (1994)
 * (Telegames).jag" is the known case: 2 MiB + 512 bytes, where the payload's
 * CRC32 ($BCB1A4BF) matches the FF_VERIFIED row in filedb.c exactly, while the
 * whole-file CRC ($0FDCEB66) is catalogued as FF_BAD_DUMP.  Nothing about the
 * image data is wrong, so skip the header instead of refusing the file.
 *
 * Detection is deliberately narrow.  The payload must carry the cartridge
 * universal-header marker ($04040404 at payload $400), AND the file must
 * shape-wise look like copier output:
 *
 *   - payload is a whole number of megabytes (the circulating Brutal Sports
 *     class), or
 *   - payload is smaller than 1 MiB (sub-1 MiB homebrew with the same 512-byte
 *     header; without this arm those files fell through to the headerless
 *     JST_ROM fallback and loaded skewed).
 *
 * An exact-megabyte file is never stripped (copier output is always
 * N MiB + 512), so an incidental $04040404 at file $600 on a full-size
 * native ROM cannot take the header off.  A native small cart already
 * has the marker at file $400 and is left alone.
 */
#define CART_HEADER_SKIP_SIZE   512
#define CART_UNIVERSAL_MARKER_OFFSET   0x400
#define CART_UNIVERSAL_MARKER          0x04040404

uint32_t DetectPrependedHeaderSize(uint8_t *buffer, uint32_t size)
{
   uint32_t payloadSize;

   /* Need room for the header plus the payload's $400 marker longword. */
   if (size < CART_HEADER_SKIP_SIZE + CART_UNIVERSAL_MARKER_OFFSET + 4)
      return 0;

   /* Exact-megabyte files are native dumps.  A copier-headered image is
    * always N MiB + 512, so this excludes the incidental-$600 case on
    * full-size commercial ROMs before any payload math runs. */
   if ((size % 1048576) == 0)
      return 0;

   payloadSize = size - CART_HEADER_SKIP_SIZE;

   if (GET32(buffer, CART_HEADER_SKIP_SIZE + CART_UNIVERSAL_MARKER_OFFSET)
         != CART_UNIVERSAL_MARKER)
      return 0;

   /* Classic copier dump (Brutal Sports: 2 MiB + 512). */
   if ((payloadSize % 1048576) == 0)
      return CART_HEADER_SKIP_SIZE;

   /* Sub-1 MiB homebrew with a copier header.  A native small cart has
    * the marker at file $400 already -- do not strip those. */
   if (payloadSize < 1048576
         && GET32(buffer, CART_UNIVERSAL_MARKER_OFFSET) != CART_UNIVERSAL_MARKER)
      return CART_HEADER_SKIP_SIZE;

   return 0;
}

/* Say what we were handed when ParseFileType came up empty. Several images in
 * the CRC database are known to be unloadable -- bad dumps, and dumps with a
 * header glued to the front -- so name the one in front of us instead of
 * leaving the caller to print a generic "invalid content" line. */
static void ReportUnrecognizedContent(uint32_t crc, uint32_t size)
{
   const struct RomIdentifier *entry = FindRomIdentifier(crc);
   const struct RomIdentifier *verified;

   if (!entry)
   {
      LOG_ERR("[CART] unrecognized content format: %u bytes, CRC32 $%08X (no matching row in the ROM database)\n",
            (unsigned)size, (unsigned)crc);
      return;
   }

   if (entry->flags & FF_BAD_DUMP)
      LOG_ERR("[CART] known bad dump: \"%s\" -- %u bytes, CRC32 $%08X\n",
            entry->name, (unsigned)size, (unsigned)crc);
   else
      LOG_ERR("[CART] \"%s\" (%u bytes, CRC32 $%08X) is a known image, but this container is not loadable\n",
            entry->name, (unsigned)size, (unsigned)crc);

   verified = FindVerifiedRomVariant(entry);

   if (verified)
      LOG_ERR("[CART] a verified dump of the same title exists (CRC32 $%08X) -- re-dump, or strip any header prepended to this image\n",
            (unsigned)verified->crc32);
}

/* A dump can be bad and still load: every FF_BAD_DUMP row in the database is
 * cart-sized, so ParseFileType takes it as a plain JST_ROM and the game runs
 * subtly wrong with nothing said. Say it, so a glitch report can be attributed to
 * the image rather than to the emulator. */
static void ReportKnownBadDumpLoaded(uint32_t crc)
{
   const struct RomIdentifier *entry = FindRomIdentifier(crc);
   const struct RomIdentifier *verified;

   if (!entry || !(entry->flags & FF_BAD_DUMP))
      return;

   LOG_WRN("[CART] this is a known bad dump: \"%s\" (CRC32 $%08X) -- it will run, but expect glitches\n",
         entry->name, (unsigned)crc);

   verified = FindVerifiedRomVariant(entry);

   if (verified)
      LOG_WRN("[CART] a verified dump of the same title exists (CRC32 $%08X)\n",
            (unsigned)verified->crc32);
}

static int cart_entry_looks_like_68k(uint16_t op);

/* Is the long at cart+$404 a start address a 68000 could execute from?
 * Even, and inside main RAM ($000000-$1FFFFF), cart ROM ($800000-$DFFEFF)
 * or the boot ROM window ($E00000-$E1FFFF).  JaguarLoadFileInternal has
 * the full reasoning; JaguarCartHasEntryVector asks the same question
 * before the cart is mapped. */
static bool cart_entry_vector_valid(uint32_t candidate)
{
   uint32_t masked = candidate & 0x00FFFFFF;

   return ((masked & 1) == 0)
         && ((masked < 0x200000)
            || (masked >= 0x800000 && masked <= 0xDFFEFF)
            || (masked >= 0xE00000 && masked <= 0xE1FFFF));
}

/* Alpine / dev-board ROM images put offset 0 at cart address $802000 and
 * often open with a stub that reads its own header through cart addresses
 * before copying the program to RAM (issue #973).  BadCode4 (Metal) and
 * (Modified) "(rom)": moveq #0,d1; movea.l $802054,a0 (source); movea.l
 * $802048,a1 (dest $4000); move.l $80204C,d0 (count); copy; movea.l
 * $802050,a0; jmp (a0) -- the (bin) build follows at offset $60.  Their
 * sizes are not "N MiB - 8 KiB", so the Alpine size test missed them, and
 * the raw scorer loaded them at $4000 (the copied payload's base), where the
 * stub ran off into the ILLEGAL guard.  Two or more MOVE.L/MOVEA.L abs.L
 * loads from the image's own first $100 bytes, as seen from $802000, in its
 * first $40 bytes: nothing else in the corpus does that. */
static bool LooksLikeAlpineHeaderStub(const uint8_t *buffer, uint32_t size)
{
   uint32_t window = size < 0x100 ? size : 0x100;
   uint32_t offset;
   unsigned hits = 0;

   for (offset = 0; offset + 6 <= size && offset < 0x40; offset += 2)
   {
      uint16_t op = GET16(buffer, offset);
      uint32_t target;

      if ((op & 0xF1FF) != 0x2039 && (op & 0xF1FF) != 0x2079)
         continue;
      target = GET32(buffer, offset + 2);
      if (target >= 0x802000 && target < 0x802000 + window)
         hits++;
   }
   return hits >= 2;
}

/* Headerless BJL upload images that the raw scorer cannot place (issue
 * #972: Hubble Fade and Hubble Nebula open with BSR, Drumpad2 with LEA
 * abs.L,A7 -- one absolute reference or none in their first 2 KiB, so they
 * score 0-1 against the bar of 8).  They used to fall through to the
 * sub-1 MiB cartridge fallback and run from cart+$404 / $800000, which is
 * not where they were linked.  An image that starts with a 68K instruction
 * and has no encrypted boot block (byte 0 $F6-$FE, the real BootIntro
 * carts and the CD BIOS) is a RAM program: load it at the BJL default,
 * $4000. */
static bool LooksLikeBjlRamImage(const uint8_t *buffer, uint32_t size)
{
   if (size < (CART_UNIVERSAL_MARKER_OFFSET + 8) || size >= 1048576)
      return false;
   if (buffer[0] >= 0xF6 && buffer[0] <= 0xFE)
      return false;
   return cart_entry_looks_like_68k(GET16(buffer, 0)) != 0;
}

static bool InferRawBinaryLoadAddress(uint8_t *buffer, uint32_t size, uint32_t *loadAddress)
{
   /* $5000 is listed after $4000 so a pure containment tie still resolves
    * to $4000 exactly as before; only entry-point evidence (below) can pick
    * it.  $10000 is last for the same reason (issue #972: Painter (bin) is
    * byte-identical to the payload of the JAGR Painter, whose header puts
    * it at $10000). */
   static const uint32_t candidates[] = { 0x00802000, 0x00020000, 0x00004000, 0x00005000,
      0x00010000 };
   unsigned bestCandidate = 0;
   unsigned bestScore = 0;
   unsigned bestHw = 0;
   unsigned bestEntry = 0;
   unsigned entryCandidate = 0;
   unsigned entryScore = 0;
   unsigned minScore;
   bool knownStartup;
   unsigned i;
   uint32_t offset;
   /* One bit per even offset of the scanned 2 KiB: an abs.L instruction
    * of the kind scored below starts there. */
   uint8_t decoded[2048 / 16];

   if (size < 16 || !loadAddress)
      return false;

   memset(decoded, 0, sizeof(decoded));
   for (offset = 0; offset + 6 <= size && offset < 2048; offset += 2)
   {
      uint16_t op = GET16(buffer, offset);

      if (op == 0x4EB9 || op == 0x4EF9 || (op & 0xF1FF) == 0x41F9
            || op == 0x2039 || op == 0x2079 || op == 0x2279)
         decoded[offset >> 4] |= (uint8_t)(1u << ((offset >> 1) & 7));
   }

   /* One known homebrew startup idiom writes big-endian mode before
    * touching TOM.  It used to be a hard REQUIREMENT, which rejected any
    * raw binary that opens differently -- the majority of the PD/BJL
    * corpus.  Measured over the local homebrew set: 56 images that this
    * gate refused score 17-56 on the absolute-reference test below (i.e.
    * overwhelmingly consistent with one candidate base), while genuine
    * non-binaries -- .zip files, headered dev images like the AvP alpha --
    * score 0-1.  So the idiom is now a confidence hint, not an entry
    * requirement: recognised startup keeps the permissive threshold, and
    * anything else has to clear a much higher bar of self-consistent
    * absolute references before we will claim to know its load address. */
   knownStartup = (GET16(buffer, 0) == 0x23FC
         && GET32(buffer, 2) == 0x00070007
         && GET32(buffer, 6) == 0x00F0210C);
   minScore = knownStartup ? 2 : 8;

   /* Containment alone cannot tell overlapping bases apart.  Chroma-Luma
    * (bin) and JagMania (issue #818) are linked at $5000, and a $4000
    * window also contains almost every target they reference, so $4000
    * won and every call landed $1000 low -- JSR $5804 ran Chroma's font
    * data.  The decider is entry-point consistency: under the right base a
    * JSR/JMP abs.L target is the start of the image or the instruction
    * right after an RTS/RTE/RTR, i.e. the start of a subroutine; a JMP
    * abs.L target may also be any instruction, and the abs.L instructions
    * this scan decodes are ones we know.  Under a wrong base that is a
    * coincidence.  Painter (bin) (issue #972) has only the JMP kind: its
    * JMP $10012 lands on the LEA $1FFFFC,A7 at image offset $12 under base
    * $10000 alone, while one LEA $4000,A0 (a RAM buffer below the image)
    * tips containment to $4000.  (A JSR onto a decoded instruction is not
    * counted: over the corpus that only ever happened by coincidence.)  Among the bases that clear the
    * containment bar, the one with the most such hits wins; with no hit for
    * any base the containment winner stands, so images without the signal
    * load where they always did. */
   for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++)
   {
      unsigned score = 0;
      unsigned entry = 0;
      unsigned hw = 0;
      uint32_t base = candidates[i];

      for (offset = 0; offset + 6 <= size && offset < 2048; offset += 2)
      {
         uint16_t op = GET16(buffer, offset);
         uint32_t target;

         /* (op & 0xF1FF) == 0x41F9 is LEA abs.L into ANY address register
          * (A0-A7): $41F9/$43F9/.../$4FF9.  Matching only A0 scored
          * PlaySFX (issue #739, a BJL image linked at $4000 that loads its
          * library base with LEA abs.L,A6) at 2 against the minimum of 8,
          * so it fell through to the headerless-cart fallback and ran from
          * a garbage cart+$404 vector. */
         if (op != 0x4EB9 && op != 0x4EF9 && (op & 0xF1FF) != 0x41F9
               && op != 0x2039 && op != 0x2079 && op != 0x2279)
            continue;

         target = GET32(buffer, offset + 2);
         if (target >= base && target < base + size)
         {
            uint32_t rel = target - base;

            score++;

            /* LEA abs.L at a table whose first long is a Jaguar I/O
             * address ($F00000-$F1FFFF): the descriptor idiom of a
             * startup that uploads GPU/DSP code ({dest, size, src}).
             * Random data lands there with probability ~2^-15, so this
             * only ever fires under the base the image was linked at. */
            if ((op & 0xF1FF) == 0x41F9 && !(rel & 1) && rel + 4 <= size)
            {
               uint32_t first = GET32(buffer, rel);

               if (first >= 0x00F00000 && first <= 0x00F1FFFF)
                  hw++;
            }

            if ((op == 0x4EB9 || op == 0x4EF9) && !(rel & 1)
                  && (rel == 0 || GET16(buffer, rel - 2) == 0x4E75
                     || GET16(buffer, rel - 2) == 0x4E73
                     || GET16(buffer, rel - 2) == 0x4E77
                     || (op == 0x4EF9 && rel < 2048 && rel != offset
                        && (decoded[rel >> 4] & (1u << ((rel >> 1) & 7))))))
               entry++;
         }
      }

      /* A pure containment tie falls to the base with more descriptor
       * hits.  Native Demo (bin) is linked at $5000 but every one of its
       * references also fits a $4000 window (15 vs 15, no JSR/JMP entry
       * hits to decide it), so $4000 won and the image ran 4 KiB low. */
      if (score > bestScore || (score == bestScore && hw > bestHw))
      {
         bestScore = score;
         bestHw = hw;
         bestCandidate = i;
      }

      if (score >= minScore && entry > 0
            && (entry > bestEntry || (entry == bestEntry && score > entryScore)))
      {
         bestEntry = entry;
         entryScore = score;
         entryCandidate = i;
      }
   }

   if (bestScore < minScore)
      return false;

   *loadAddress = candidates[bestEntry ? entryCandidate : bestCandidate];
   return true;
}

/* GEMDOS / DRI executable header (Atari ST "PRG" layout, issue #971):
 *   $00 $601A  $02 text size  $06 data size  $0A bss size  $0E symbol size
 *   $12-$19 reserved  $1A absflag (0 = a relocation table follows the
 *   symbols)  $1C text, then data, then symbols, then relocations.
 * Mandelbrot Demo (PD) is one: 601A with no "JAG" at $1C, text $EBE,
 * symbols $2CD8, and a zero relocation long.  The older reading of that
 * shape (JST_WTFOMGBBQ: load address little-endian at $1C) took the first
 * instruction, $46FC2700, as $0027FC46 and copied the program outside main
 * RAM.  Only claim the layout when the sizes add up to the file. */
#define DRI_HEADER_SIZE 0x1C

static bool DriHeaderIsConsistent(const uint8_t *buffer, uint32_t size)
{
   uint32_t text, data, bss, syms;

   if (size < DRI_HEADER_SIZE + 2)
      return false;

   text = GET32(buffer, 0x02);
   data = GET32(buffer, 0x06);
   bss  = GET32(buffer, 0x0A);
   syms = GET32(buffer, 0x0E);

   /* Each field bounded on its own so the sums below cannot wrap. */
   if (text == 0 || text > size || data > size || syms > size
         || bss > 0x200000)
      return false;

   return DRI_HEADER_SIZE + text + data + syms <= size;
}

/* Apply a GEMDOS relocation table to a program already copied to `base`.
 * Table: a long offset of the first fixup (0 = none), then one byte per
 * further fixup: 1 = advance 254 without fixing, 0 = end, else advance that
 * many bytes and fix.  Each fixup adds `base` to the long at that text
 * offset.  Returns false on a table that runs off the image. */
static bool DriRelocate(const uint8_t *buffer, uint32_t size, uint32_t base,
      uint32_t imageSize)
{
   uint32_t pos = DRI_HEADER_SIZE + GET32(buffer, 0x02) + GET32(buffer, 0x06)
      + GET32(buffer, 0x0E);
   uint32_t fix;

   if (GET16(buffer, 0x1A) != 0 || pos + 4 > size)
      return true;                  /* absolute image, or no table at all */

   fix = GET32(buffer, pos);
   pos += 4;
   if (fix == 0)
      return true;

   for (;;)
   {
      uint8_t step;

      if (fix + 4 > imageSize)
         return false;
      SET32(jagMemSpace, base + fix, GET32(jagMemSpace, base + fix) + base);

      do
      {
         if (pos >= size)
            return false;
         step = buffer[pos++];
         if (step == 0)
            return true;
         fix += (step == 1) ? 254 : step;
      } while (step == 1);
   }
}

/* Parse the file type based upon file size and/or headers. */
static uint32_t ParseFileType(uint8_t * buffer, uint32_t size)
{
   uint32_t rawLoadAddress;

   // Check headers first...

   // ABS/COFF type 1
   if (buffer[0] == 0x60 && buffer[1] == 0x1B)
      return JST_ABS_TYPE1;

   // ABS/COFF type 2
   if (buffer[0] == 0x01 && buffer[1] == 0x50)
      return JST_ABS_TYPE2;

   // Jag Server and older RAM-loaded formats
   if (buffer[0] == 0x60 && buffer[1] == 0x1A)
   {
      if (buffer[0x1C] == 'J' && buffer[0x1D] == 'A' && buffer[0x1E] == 'G')
         return JST_JAGSERVER;
      if (DriHeaderIsConsistent(buffer, size))
         return JST_DRI;
      return JST_WTFOMGBBQ;
   }

   // And if that fails, try file sizes...

   // If the file size is divisible by 1M, we probably have a regular ROM.
   // We can also check our CRC32 against the internal ROM database to be sure.
   // (We also check for the Memory Track cartridge size here as well...)
   if ((size % 1048576) == 0 || size == 131072)
   {
      /* Rayman Demo (1995) (UBI Soft) (issue #973) is exactly 2 MiB but has
       * no universal header at $400: offset 0 is $802000 (its startup does
       * JSR $802BE6, JSR $80271C, ...).  Mapped at $800000 every call
       * landed $2000 low, mid-instruction.  Every commercial cart carries
       * the $400 marker; without it, let the raw scorer's $802000 verdict
       * stand and load it like an Alpine image. */
      if ((size % 1048576) == 0
            && GET32(buffer, CART_UNIVERSAL_MARKER_OFFSET) != CART_UNIVERSAL_MARKER
            && InferRawBinaryLoadAddress(buffer, size, &rawLoadAddress)
            && rawLoadAddress == 0x00802000)
         return JST_ALPINE;
      return JST_ROM;
   }

   /* Homebrew / bootintro carts are rarely a whole megabyte and are often
    * well under the Memory Track size of 128K.  The universal header at
    * $400 is the same marker DetectPrependedHeaderSize uses, and is
    * enough on its own to call the file a cartridge (issue #462). */
   if (size >= (CART_UNIVERSAL_MARKER_OFFSET + 8)
         && GET32(buffer, CART_UNIVERSAL_MARKER_OFFSET) == CART_UNIVERSAL_MARKER)
      return JST_ROM;

   // If the file size + 8192 bytes is divisible by 1M, we probably have an
   // Alpine format ROM.
   if (((size + 8192) % 1048576) == 0 || LooksLikeAlpineHeaderStub(buffer, size))
      return JST_ALPINE;

   if (InferRawBinaryLoadAddress(buffer, size, &rawLoadAddress))
      return JST_RAW_BINARY;

   /* Last resort for headerless bootintros smaller than 1 MiB: map them
    * as a cartridge so real-BIOS mode can boot them from $800000.  Must
    * be at least large enough to hold the $400 universal-header slot
    * (otherwise DetectPrependedHeaderSize's 512-byte floor is a cart).
    * RAM-load BJL binaries with recognizable absolute refs already
    * returned JST_RAW_BINARY above, and ones that open with a 68K
    * instruction and carry no boot block do so here (issue #972).  Files
    * >= 1 MiB that are not an
    * exact megabyte multiple stay unrecognized (the bad-dump /
    * leftover-header class ReportUnrecognizedContent names). */
   if (LooksLikeBjlRamImage(buffer, size))
      return JST_RAW_BINARY;
   if (size >= (CART_UNIVERSAL_MARKER_OFFSET + 8) && size < 1048576)
      return JST_ROM;

   // Headerless crap
   return JST_NONE;
}

/* Standalone IPS preflight uses the same cartridge classification as the loader. */
bool JaguarIsHeaderlessCartridge(uint8_t *buffer, size_t size)
{
   uint32_t type;

   if (size < CART_UNIVERSAL_MARKER_OFFSET + 8 || size > JGD_ROM_SIZE
         || DetectPrependedHeaderSize(buffer, (uint32_t)size) != 0)
      return false;

   type = ParseFileType(buffer, (uint32_t)size);
   return type == JST_ROM || (type == JST_ALPINE && size <= JGD_AUTO_THRESHOLD - 0x2000);
}

/* Cartridge address decode (issue #851).
 *
 * The cart slot decodes $800000-$DFFEFF, but a ROM only drives the address
 * lines it has: a 2 MB cart repeats at $A00000 and $C00000.  Flip Out depends
 * on it -- its routine at $11EE94 does a "cmpa.l $A02000.l,a2" that must read
 * the cart's own word at $2000, and an unmirrored window returns 0 there and
 * falls into the ILLEGAL that follows.
 *
 * Ground truth is the MiSTer Jaguar core (Jaguar.sv: cart_mask[22:20] ANDed
 * into the cart address): the mask is armed ONLY for an image of exactly
 * 1, 2 or 4 MiB (mask 000 / 001 / 011) and every other size is left as-is,
 * so those are the only sizes mirrored here.  Sizes are the physical ROM
 * (jaguarROMSize, taken after a prepended copier header is stripped).  The
 * JTRM says nothing on the subject; jag_sim has no size-based decode to
 * compare against.
 *
 * Done once at load: the read path stays a plain jagMemSpace index.  The
 * final $100 bytes ($DFFF00-$DFFFFF) are the CDROM overlay and never receive
 * ROM bytes, hence the JGD_AUTO_THRESHOLD ceiling.  MemTrack still owns its
 * claimed $900000 window because MTClaimsRead() is tested ahead of the ROM
 * read.  A GameDrive-banked image (JGD_BANKING) is 16 MB of SDRAM with no
 * mirror and reads through jgdROM, so it is left alone.
 *
 * The window beyond the image is also cleared first: jagMemSpace is static,
 * so without this a previous title's mirror (or the CD BIOS) would survive a
 * reload in the same process, and unpopulated cart space reads 0. */
void JaguarMirrorCart(void)
{
   uint8_t *cart = jagMemSpace + 0x800000;
   uint32_t size = jaguarROMSize;
   uint32_t flat = (size > JGD_AUTO_THRESHOLD) ? JGD_AUTO_THRESHOLD : size;
   uint32_t off, n;

   memset(cart + flat, 0, JGD_AUTO_THRESHOLD - flat);

   if (JGD_BANKING())
      return;
   if (size != 0x100000 && size != 0x200000 && size != 0x400000)
      return;

   for (off = size; off < JGD_AUTO_THRESHOLD; off += size)
   {
      n = JGD_AUTO_THRESHOLD - off;
      if (n > size)
         n = size;
      memcpy(cart + off, cart, n);
   }
}

static bool JaguarLoadFileInternal(uint8_t *buffer, size_t bufsize)
{
   int fileType;
   uint32_t headerSize;

   jaguarLoadedRAMStart = 0;
   jaguarLoadedRAMEnd = 0;

   /* Taken off before anything else looks at the image: the CRC below, the
    * EEPROM init, the type detection and every load path must all see the
    * payload rather than the header. */
   headerSize = DetectPrependedHeaderSize(buffer, (uint32_t)bufsize);

   if (headerSize != 0)
   {
      LOG_INF("[CART] skipping a %u-byte header prepended to a %u-byte cartridge image\n",
            (unsigned)headerSize, (unsigned)(bufsize - headerSize));
      buffer  += headerSize;
      bufsize -= headerSize;
   }

   jaguarROMSize = bufsize;

   if (jaguarROMSize == 0)
      return false;

   jaguarMainROMCRC32 = crc32_calcCheckSum(buffer, jaguarROMSize);
   EepromInit();
   jaguarRunAddress = 0x802000;					// For non-BIOS runs, this is true
   fileType           = ParseFileType(buffer, jaguarROMSize);
   jaguarCartInserted = false;

   if (fileType == JST_ROM)
   {
      /* The flat cart window holds 6 MB ($800000-$DFFFFF).  Larger
       * images are Jaguar GameDrive content: the first 6 MB fill the
       * flat window as the GD's identity page mapping would, and the
       * full image (up to 16 MB) goes to the banked path. */
      uint32_t flatSize = jaguarROMSize;

      if (jaguarROMSize > JGD_ROM_SIZE)
      {
         LOG_ERR("[CART] image is %u bytes; the largest supported cartridge is the 16 MB Jaguar GameDrive\n",
               (unsigned)jaguarROMSize);
         return false;
      }
      /* Cap the flat copy at the dispatchable cart window ($800000-
       * $DFFEFF): the final $100 bytes ($DFFF00-$DFFFFF) are the CDROM
       * overlay and must not receive ROM bytes.  Same constant the
       * auto-enable threshold uses, so loader and banking agree on
       * where the flat window ends. */
      if (flatSize > JGD_AUTO_THRESHOLD)
         flatSize = JGD_AUTO_THRESHOLD;

      jaguarCartInserted = true;
      memcpy(jagMemSpace + 0x800000, buffer, flatSize);
      JGDLoadROM(buffer, jaguarROMSize);
      JaguarMirrorCart();

      /* The common cart layout places a 68K vector table right after a
       * $400-byte header: SSP at cart+$400, PC (the real entry point) at
       * cart+$404.  Most JST_ROM images follow this, but some (raw demo
       * builds, homebrew) do not and start executing at cart+0 instead --
       * for those, cart+$404 lands mid-instruction-stream and decodes to
       * whatever bytes happen to be there, not a vector.
       *
       * "Rayman Demo (1995) (UBI Soft).jag" is the measured case: bytes at
       * cart+$400 are real 68K code (a MOVE.L immediate), and cart+$404
       * happens to read as $3BE800F0, which masks to $E800F0 -- just past
       * the mapped boot-ROM window ($E00000-$E1FFFF).  In HLE (no real
       * BIOS to validate/redirect the cart), that garbage becomes the
       * initial PC and the 68K never reaches the game's own code.  Real
       * BIOS mode is unaffected: it runs its own boot code first and
       * ignores jaguarRunAddress entirely (JaguarReset() only consults it
       * for the non-BIOS path).
       *
       * A masked value outside every executable band (main RAM $000000-
       * $1FFFFF, cart ROM $800000-$DFFEFF, boot ROM $E00000-$E1FFFF) can
       * never be a genuine vector, so treat it as evidence the
       * header/vector-table convention isn't followed and fall back to the
       * cart base -- the other common convention, and where this demo's
       * real startup code (VMODE/VI register writes) actually lives.
       * Note: $DFFF00-$DFFFFF is the CDROM overlay, not cart ROM; the
       * cart window ends at $DFFEFF.
       *
       * An odd candidate is rejected for the same reason: the 68000 cannot
       * fetch an instruction from an odd PC, and JaguarExecute() bails out
       * immediately whenever (m68kPC & 1), so an in-range but misaligned
       * vector (say $800001 out of a raw byte stream) would leave the CPU
       * parked instead of running the game.  Those take the fallback too. */
      {
         uint32_t candidate = GET32(jagMemSpace, 0x800404);
         bool validVector = cart_entry_vector_valid(candidate);

         if (validVector)
            jaguarRunAddress = candidate;
         /* An erased universal header ($FFFFFFFF at $404) is not a raw
          * code stream at $800000 either: Phase Zero (2000) (PD) (issue
          * #974) is the signed [a1] dump with the boot block and $400-$40B
          * wiped to $FF, so $800000 is $FFFF (line-F) while the program
          * still starts at $802000, the address [a1]'s vector names.
          * Patching only $404 renders frames byte-identical to [a1]. */
         else if (candidate == 0xFFFFFFFF
               && cart_entry_looks_like_68k(GET16(jagMemSpace, 0x802000)))
         {
            LOG_INF("[CART] cart+$404 is erased ($FFFFFFFF); entering at $802000\n");
            jaguarRunAddress = 0x802000;
         }
         else
         {
            LOG_INF("[CART] cart+$404 ($%08X) is not a valid execute address; "
                  "falling back to cart base $800000 as the entry point\n",
                  candidate);
            jaguarRunAddress = 0x800000;
         }
      }
      return true;
   }
   else if (fileType == JST_ALPINE)
   {
      // File extension ".ROM": Alpine image that loads/runs at $802000
      memset(jagMemSpace + 0x800000, 0xFF, 0x2000);
      memcpy(jagMemSpace + 0x802000, buffer, jaguarROMSize);

      /* Alpine images do not provide a BIOS vector table. Point the illegal
       * instruction vector at a local infinite loop to keep accidental traps
       * inside mapped RAM. */
      SET32(jaguarMainRAM, 0x10, 0x00001000);
      SET16(jaguarMainRAM, 0x1000, 0x60FE);		// Here: bra Here
      return true;
   }
   else if (fileType == JST_ABS_TYPE1)
   {
      // For ABS type 1, run address == load address
      uint32_t loadAddress = GET32(buffer, 0x16),
               codeSize = GET32(buffer, 0x02) + GET32(buffer, 0x06);
      memcpy(jagMemSpace + loadAddress, buffer + 0x24, codeSize);
      jaguarRunAddress = loadAddress;
      jaguarLoadedRAMStart = loadAddress;
      jaguarLoadedRAMEnd = loadAddress + codeSize;
      return true;
   }
   else if (fileType == JST_ABS_TYPE2)
   {
      uint32_t loadAddress = GET32(buffer, 0x28), runAddress = GET32(buffer, 0x24),
               codeSize = GET32(buffer, 0x18) + GET32(buffer, 0x1C);
      memcpy(jagMemSpace + loadAddress, buffer + 0xA8, codeSize);
      jaguarRunAddress = runAddress;
      jaguarLoadedRAMStart = loadAddress;
      jaguarLoadedRAMEnd = loadAddress + codeSize;
      return true;
   }
   else if (fileType == JST_JAGSERVER)
   {
      /* Detection already verified the JAG header.  Type 3 ($0003 at $20):
       * load $22, length $26, run $2A, code at $2E.  Type 2 (issue #971:
       * Jaguar Server INTRO / INTROMOD) has no run field: load $22, length
       * $26, code at $2A, entered at the load address.  Reading a type-2
       * file as type 3 took the first code long ($23FC03D0) as the run
       * address and dropped four code bytes.  Other variants (KEYB's $000A)
       * keep the type-3 reading. */
      uint32_t loadAddress = GET32(buffer, 0x22), runAddress = GET32(buffer, 0x2A);
      uint32_t codeSize = jaguarROMSize - 0x2E;
      uint32_t codeOffset = 0x2E;

      if (GET16(buffer, 0x20) == 0x0002)
      {
         uint32_t length = GET32(buffer, 0x26);

         codeOffset = 0x2A;
         codeSize = jaguarROMSize - 0x2A;
         if (length != 0 && length < codeSize)
            codeSize = length;
         runAddress = loadAddress;
         if (loadAddress >= 0x200000 || codeSize > 0x200000 - loadAddress)
            return false;
      }
      memcpy(jagMemSpace + loadAddress, buffer + codeOffset, codeSize);
      jaguarRunAddress = runAddress;
      jaguarLoadedRAMStart = loadAddress;
      jaguarLoadedRAMEnd = loadAddress + codeSize;

      /* Match the Alpine trap guard used above for RAM-loaded server images. */
      SET32(jaguarMainRAM, 0x10, 0x00001000);		// Set Exception #4 (Illegal Instruction)
      SET16(jaguarMainRAM, 0x1000, 0x60FE);		// Here: bra Here

      return true;
   }
   else if (fileType == JST_WTFOMGBBQ)
   {
      uint32_t loadAddress = (buffer[0x1F] << 24) | (buffer[0x1E] << 16) | (buffer[0x1D] << 8) | buffer[0x1C];
      uint32_t codeSize = jaguarROMSize - 0x20;
      memcpy(jagMemSpace + loadAddress, buffer + 0x20, codeSize);
      jaguarRunAddress = loadAddress;
      jaguarLoadedRAMStart = loadAddress;
      jaguarLoadedRAMEnd = loadAddress + codeSize;
      return true;
   }
   else if (fileType == JST_DRI)
   {
      /* The header carries no load address: GEMDOS chose one at run time
       * and relocated.  Place the text+data where its own absolute
       * references say it belongs, else at the BJL upload address $4000
       * (Mandelbrot runs at $4000, $5000, $20000 and $40000 alike), then
       * apply the relocation table, if any, against that base. */
      uint32_t imageSize = GET32(buffer, 0x02) + GET32(buffer, 0x06);
      uint32_t bssSize = GET32(buffer, 0x0A);
      uint32_t loadAddress;

      if (!InferRawBinaryLoadAddress(buffer + DRI_HEADER_SIZE, imageSize, &loadAddress)
            || loadAddress >= 0x200000)
         loadAddress = 0x4000;
      if (imageSize + bssSize > 0x200000 - loadAddress)
         return false;

      memcpy(jagMemSpace + loadAddress, buffer + DRI_HEADER_SIZE, imageSize);
      if (!DriRelocate(buffer, jaguarROMSize, loadAddress, imageSize))
         return false;
      jaguarRunAddress = loadAddress;
      jaguarLoadedRAMStart = loadAddress;
      jaguarLoadedRAMEnd = loadAddress + imageSize;
      return true;
   }
   else if (fileType == JST_RAW_BINARY)
   {
      uint32_t loadAddress;

      if (!InferRawBinaryLoadAddress(buffer, jaguarROMSize, &loadAddress))
      {
         if (!LooksLikeBjlRamImage(buffer, jaguarROMSize))
            return false;
         loadAddress = 0x4000;
      }

      memcpy(jagMemSpace + loadAddress, buffer, jaguarROMSize);
      jaguarRunAddress = loadAddress;

      if (loadAddress < 0x800000)
      {
         jaguarLoadedRAMStart = loadAddress;
         jaguarLoadedRAMEnd = loadAddress + jaguarROMSize;
      }

      return true;
   }

   // We can assume we have JST_NONE at this point. :-P
   ReportUnrecognizedContent(jaguarMainROMCRC32, jaguarROMSize);
   return false;
}

/* Cart entry at $802000 that is real 68K (HLE can jump there). */
static int cart_entry_looks_like_68k(uint16_t op)
{
   if (op == 0x46FC)
      return 1;
   if (op == 0x4E71)
      return 1;
   if (op == 0x23FC || op == 0x33FC)
      return 1;
   if (op == 0x2E7C)
      return 1;
   if ((op & 0xFF00) == 0x7000)
      return 1;
   if ((op & 0xF000) == 0x6000)
      return 1;
   if ((op & 0xF1FF) == 0x41F8 || (op & 0xF1FF) == 0x41F9)
      return 1;
   if (op == 0x4EF8 || op == 0x4EF9 || op == 0x4EB8 || op == 0x4EB9)
      return 1;
   return 0;
}

bool JaguarCartNeedsBIOS(const uint8_t *buffer, uint32_t size)
{
   uint32_t headerSize;
   uint32_t payload;
   const uint8_t *body;
   unsigned i;
   uint16_t op;

   if (!buffer || size < 2)
      return false;

   /* RAM-loaded formats have their own entry; do not force the boot ROM. */
   if (buffer[0] == 0x60 && buffer[1] == 0x1B)
      return false;
   if (buffer[0] == 0x01 && buffer[1] == 0x50)
      return false;
   if (buffer[0] == 0x60 && buffer[1] == 0x1A)
      return false;

   headerSize = DetectPrependedHeaderSize((uint8_t *)buffer, size);
   if (headerSize >= size)
      return false;
   body = buffer + headerSize;
   payload = size - headerSize;

   /* Too small to hold 68K at $802000: BootIntro / header-only. */
   if (payload < 0x2002u)
      return true;

   /* Blank cart entry at $802000 — typical BootIntro pad. Require a full
    * 256-byte window (no over-read) and skip megabyte-or-larger dumps:
    * Rayman Demo is a 2 MiB commercial cart with FF there but real 68K
    * elsewhere; HLE must keep jumping to $802000 for those. */
   if (payload >= 0x2100u && payload < 0x100000u)
   {
      for (i = 0; i < 256; i++)
      {
         if (body[0x2000 + i] != 0xFFu)
            break;
      }
      if (i == 256)
         return true;
   }

   op = (uint16_t)(((uint16_t)body[0x2000] << 8) | body[0x2001]);
   /* All-zero dummy carts used by HLE tests. */
   if (op == 0x0000)
      return false;
   if (cart_entry_looks_like_68k(op))
      return false;
   /* Byte 0 of an encrypted boot block is the negated count of 65-byte
    * RSA blocks.  Atari's standard 10-block boot block (0xF6) is on every
    * commercial cart, several of which have entry opcodes the 68K check
    * above misses (Hover Strike $203C, Rayman $2039), so only 2-9 blocks
    * (0xF7-0xFE) mark a jagcrypt / GPU-only cart: Tursi intros (FC/FE),
    * 42Bastian's PolyEngine (FD).  0xFF is excluded as indistinguishable
    * from blank padding; synthetic test ROMs start with ADDQ and similar. */
   if (body[0] >= 0xF7 && body[0] <= 0xFE)
      return true;
   return false;
}

bool JaguarCartHasEntryVector(const uint8_t *buffer, uint32_t size)
{
   uint32_t headerSize;
   uint32_t payload;
   uint32_t type;
   uint8_t *body;

   if (!buffer || size == 0)
      return true;

   headerSize = DetectPrependedHeaderSize((uint8_t *)buffer, size);
   if (headerSize >= size)
      return true;
   body    = (uint8_t *)buffer + headerSize;
   payload = size - headerSize;
   /* ParseFileType reads up to offset $1E of a RAM-executable header. */
   if (payload < 0x20)
      return true;
   type    = ParseFileType(body, payload);

   /* An Alpine image is mapped at $802000 with $FF below it, so the long
    * at $800404 reads $FFFFFFFF whatever the file holds. */
   if (type == JST_ALPINE)
      return false;
   /* RAM-loaded formats carry their own entry and never go through the
    * cartridge header. */
   if (type != JST_ROM)
      return true;
   if (payload < 0x408)
      return false;
   return cart_entry_vector_valid(GET32(body, 0x404));
}

bool JaguarLoadFile(uint8_t *buffer, size_t bufsize)
{
   bool loaded = JaguarLoadFileInternal(buffer, bufsize);

   /* Reported from here rather than from each of the load paths above, all of
    * which return directly. */
   if (loaded)
      ReportKnownBadDumpLoaded(jaguarMainROMCRC32);

   return loaded;
}
