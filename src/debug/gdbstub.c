#include "gdbstub.h"
#include <string.h>
#include <stdio.h>

static int GDBHexVal(char c)
{
   if (c >= '0' && c <= '9')
      return c - '0';
   if (c >= 'a' && c <= 'f')
      return (c - 'a') + 10;
   if (c >= 'A' && c <= 'F')
      return (c - 'A') + 10;
   return -1;
}

int GDBChecksum(const char *payload, int len)
{
   int i;
   unsigned int sum = 0;

   for (i = 0; i < len; i++)
      sum += (unsigned char)payload[i];

   return (int)(sum & 0xFF);
}

int GDBDecodePacket(const char *raw, int rawLen, char *out, int outMax)
{
   int i;
   int hashAt = -1;
   int payLen;
   int hi, lo;

   if (rawLen < 4 || raw[0] != '$')
      return -1;

   for (i = 1; i < rawLen; i++)
   {
      if (raw[i] == '#')
      {
         hashAt = i;
         break;
      }
   }

   if (hashAt < 0 || (hashAt + 2) >= rawLen)
      return -1;

   hi = GDBHexVal(raw[hashAt + 1]);
   lo = GDBHexVal(raw[hashAt + 2]);
   if (hi < 0 || lo < 0)
      return -1;

   payLen = hashAt - 1;
   if (payLen > outMax)
      return -3;

   if (GDBChecksum(raw + 1, payLen) != ((hi << 4) | lo))
      return -2;

   for (i = 0; i < payLen; i++)
      out[i] = raw[1 + i];

   return payLen;
}

int GDBEncodePacket(const char *payload, int len, char *out, int outMax)
{
   static const char hexDigits[] = "0123456789abcdef";
   int i;
   int cs;

   if ((len + 4) > outMax)
      return -1;

   out[0] = '$';
   for (i = 0; i < len; i++)
      out[1 + i] = payload[i];

   cs = GDBChecksum(payload, len);
   out[1 + len] = '#';
   out[2 + len] = hexDigits[(cs >> 4) & 0xF];
   out[3 + len] = hexDigits[cs & 0xF];

   return len + 4;
}

int GDBExpandRLE(const char *in, int inLen, char *out, int outMax)
{
   int i;
   int n = 0;

   for (i = 0; i < inLen; i++)
   {
      if (in[i] == '*')
      {
         int repeat;
         char prev;

         if (n == 0 || (i + 1) >= inLen)
            return -1;

         repeat = (int)(unsigned char)in[i + 1] - 29;
         if (repeat < 0)
            return -1;

         prev = out[n - 1];
         if ((n + repeat) > outMax)
            return -1;

         while (repeat-- > 0)
            out[n++] = prev;

         i++;
         continue;
      }

      if (n >= outMax)
         return -1;

      out[n++] = in[i];
   }

   return n;
}

int GDBParseHexU32(const char *s, int len, unsigned int *out)
{
   int i;
   unsigned int v = 0;

   if (len <= 0 || len > 8)
      return -1;

   for (i = 0; i < len; i++)
   {
      int d = GDBHexVal(s[i]);

      if (d < 0)
         return -1;

      v = (v << 4) | (unsigned int)d;
   }

   *out = v;
   return len;
}

void GDBSessionInit(struct GDBSession *s, const struct GDBTargetOps *ops68k,
                    void *user68k)
{
   int i;

   for (i = 0; i < GDB_NUM_TARGETS; i++)
   {
      s->ops[i]  = NULL;
      s->user[i] = NULL;
   }

   s->ops[GDB_TGT_68K]  = ops68k;
   s->user[GDB_TGT_68K] = user68k;
   s->noAckMode = 0;
   s->detachRequested = 0;
   s->sendPacket = NULL;
   s->sendCtx    = NULL;
   s->threadG   = 1;
   s->threadC   = 1;
   s->stepThread = 0;
   s->selTarget = GDB_TGT_68K;
}

/* ------------------------------------------------------------------ */
/* 68K target description                                              */
/* ------------------------------------------------------------------ */

/* Mirrors gdb's own m68k-core.xml, inlined (the qXfer handler ignores the
 * annex, so an xi:include could never resolve). Register order and width
 * match readRegisters in gdbtarget.c exactly: d0-d7, a0-a7 (a6/a7 are
 * gdb's fp/sp), sr (gdb's ps, widened to 32 bits on the wire), pc. No FP
 * feature: the 'g' reply carries no FPU registers, and declaring none
 * also stops gdb listing fpcontrol/fpstatus/fpiaddr as <unavailable>.
 *
 * <architecture>m68k</architecture> is what lets stock gdb connect with no
 * `set architecture` and no `set remote target-features-packet off`.
 * A description cannot declare byte order, so a gdb with no ELF loaded
 * still needs `set endian big` -- see docs/gdb-stub-guide.md.
 *
 * Built at runtime (not one literal) to stay under legacy-MSVC string
 * literal limits; no character here is one of $ # } * so the text is
 * safe as RSP binary data. */
static char gdbXml68K[2048];
static int  gdbXml68KLen = -1;

static void GDBXmlAppend(int *n, const char *text)
{
   int len = (int)strlen(text);

   if (*n + len >= (int)sizeof(gdbXml68K))
      return;
   memcpy(gdbXml68K + *n, text, (size_t)len);
   *n += len;
   gdbXml68K[*n] = '\0';
}

const char *GDBTarget68KXML(int *xmlLen)
{
   if (gdbXml68KLen < 0)
   {
      static const char *const dataPtrs[] = { "a0", "a1", "a2", "a3", "a4", "a5", "fp", "sp" };
      char line[96];
      int n = 0;
      int i;

      gdbXml68K[0] = '\0';
      GDBXmlAppend(&n,
         "<?xml version=\"1.0\"?>\n"
         "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n"
         "<target version=\"1.0\">\n"
         "  <architecture>m68k</architecture>\n"
         "  <feature name=\"org.gnu.gdb.m68k.core\">\n");

      for (i = 0; i < 8; i++)
      {
         sprintf(line, "    <reg name=\"d%d\" bitsize=\"32\" type=\"int\"/>\n", i);
         GDBXmlAppend(&n, line);
      }
      for (i = 0; i < 8; i++)
      {
         sprintf(line, "    <reg name=\"%s\" bitsize=\"32\" type=\"data_ptr\"/>\n",
                 dataPtrs[i]);
         GDBXmlAppend(&n, line);
      }

      GDBXmlAppend(&n,
         "    <reg name=\"ps\" bitsize=\"32\" type=\"int\"/>\n"
         "    <reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/>\n"
         "  </feature>\n"
         "</target>\n");

      gdbXml68KLen = n;
   }

   *xmlLen = gdbXml68KLen;
   return gdbXml68K;
}

void GDBSessionSetTargetOps(struct GDBSession *s, int target,
                            const struct GDBTargetOps *ops, void *user)
{
   if (target < 0 || target >= GDB_NUM_TARGETS)
      return;

   s->ops[target]  = ops;
   s->user[target] = user;
}

/* Resolves an RSP thread number to a target index. Thread 1 -- and 0 /
 * -1, "any" / "all", which is how gdb and lldb usually address the one
 * thread they know about -- is whichever processor `monitor target`
 * selected (the 68K by default). Threads 2 and 3 always name the GPU and
 * DSP, for raw RSP clients that address them directly. */
static int GDBThreadToTarget(const struct GDBSession *s, int threadId)
{
   if (threadId == 2 || threadId == 3)
      return threadId - 1;
   if (s->selTarget >= 0 && s->selTarget < GDB_NUM_TARGETS)
      return s->selTarget;
   return GDB_TGT_68K;
}

int GDBSessionStepTarget(const struct GDBSession *s)
{
   /* A vCont step action that named its thread wins over Hc. */
   return GDBThreadToTarget(s, s->stepThread > 0 ? s->stepThread : s->threadC);
}

int GDBFormatStopReply(int reason, char *out, int outMax)
{
   const char *text;
   int len;

   if (reason == GDB_STOP_INTERRUPT)
      text = "T02thread:1;";
   else if (reason == GDB_STOP_BREAKPOINT)
      text = "T05thread:1;swbreak:;";
   else if (reason == GDB_STOP_HW_BREAKPOINT)
      text = "T05thread:1;hwbreak:;";
   else
      text = "T05thread:1;";

   len = (int)strlen(text);
   if (len > outMax)
      return -1;
   memcpy(out, text, (size_t)len);
   return len;
}

static int GDBCopyReply(const char *text, char *reply, int replyMax)
{
   int len = (int)strlen(text);

   if (len > replyMax)
      return 0;

   memcpy(reply, text, (size_t)len);
   return len;
}

/* qRcmd's command text arrives hex-encoded (one byte per two hex
 * digits); decode it into a NUL-terminated C string. Returns the decoded
 * length (excluding the NUL), or -1 on malformed hex / overflow. */
static int GDBHexDecodeToText(const char *hex, int hexLen, char *out, int outMax)
{
   int i, n = 0;

   if (hexLen & 1)
      return -1;

   for (i = 0; i < hexLen; i += 2)
   {
      unsigned int byte;

      if (n >= outMax)
         return -1;
      if (GDBParseHexU32(hex + i, 2, &byte) < 0)
         return -1;

      out[n++] = (char)byte;
   }

   if (n < outMax)
      out[n] = '\0';

   return n;
}

/* The inverse: plain text -> hex, for qRcmd's reply (GDB decodes and
 * prints it). Returns hex chars written, or -1 if out is too small. */
static int GDBHexEncodeText(const char *text, int textLen, char *out, int outMax)
{
   static const char hexDigits[] = "0123456789abcdef";
   int i;

   if ((textLen * 2) > outMax)
      return -1;

   for (i = 0; i < textLen; i++)
   {
      unsigned char b = (unsigned char)text[i];

      out[i * 2]     = hexDigits[(b >> 4) & 0xF];
      out[i * 2 + 1] = hexDigits[b & 0xF];
   }

   return textLen * 2;
}

/* Scans a "vCont;action[:tid];action[:tid]..." payload for its first
 * step ('s') action. Returns -1 if there is none (the batch is a
 * continue), otherwise the thread that action names -- 0 when it names
 * none, or "all" (-1) / "any" (0), and so applies to whatever Hc chose.
 * Only one processor is ever actually halted, so one step action is all
 * this stub's halt-everyone-together model needs; but which processor it
 * names matters: `vCont;s:2` steps the GPU even while thread 1 is the
 * 68K (GDBSessionStepTarget()). */
static int GDBVContStepThread(const char *pay, int payLen)
{
   int i;

   for (i = 0; i < payLen; i++)
   {
      int end;
      unsigned int tid = 0;

      if (pay[i] != ';' || i + 1 >= payLen || pay[i + 1] != 's')
         continue;
      if (i + 2 >= payLen || pay[i + 2] != ':')
         return 0;   /* "s" with no thread: every thread */

      for (end = i + 3; end < payLen && pay[end] != ';'; end++)
         ;
      /* "-1" (all), a malformed or multiprocess "p<pid>.<tid>" id: no
       * particular thread. */
      if (end - (i + 3) <= 0 || pay[i + 3] == '-' ||
          GDBParseHexU32(pay + i + 3, end - (i + 3), &tid) < 0 ||
          tid > 0x7FFFFFFFu)
         return 0;
      return (int)tid;
   }

   return -1;
}

static const char *const gdbTargetNames[GDB_NUM_TARGETS] = { "68k", "gpu", "dsp" };

/* `monitor target [68k|gpu|dsp]`: which processor thread 1 stands for.
 * No argument reports the current choice. */
static int GDBMonitorTarget(struct GDBSession *s, const char *args,
                            char *out, int outMax)
{
   char which[8];
   int i, want = -1;

   /* Every reply below is a fixed text plus at most 7 + 7 characters of
    * target name: far below GDB_MONITOR_MAX, so plain sprintf is safe
    * (and needs no MSVC snprintf shim in this socket-free unit). */
   if (outMax < 512)
      return 0;
   which[0] = '\0';
   if (sscanf(args, "%7s", which) < 1)
   {
      /* Thread 1 is the selected target; this also keeps the index in
       * range if selTarget were ever out of bounds. */
      int cur = GDBThreadToTarget(s, 1);
      return sprintf(out,
         "target is %s (monitor target <68k|gpu|dsp> to change)\n",
         gdbTargetNames[cur]);
   }

   for (i = 0; i < GDB_NUM_TARGETS; i++)
   {
      if (strcmp(which, gdbTargetNames[i]) == 0)
         want = i;
   }
   if (want < 0)
      return sprintf(out,
         "unknown target '%s' (want 68k, gpu or dsp)\n", which);
   if (!s->ops[want])
      return sprintf(out, "target %s is not available\n", which);

   s->selTarget = want;
   return sprintf(out,
      "target is now %s: registers, stepping and breakpoints follow it.\n"
      "Your debugger read the register layout when it connected, so\n"
      "detach and reconnect to see the %s registers (the choice survives\n"
      "the reconnect).\n", which, which);
}

int GDBHandlePacket(struct GDBSession *s, const char *pay, int payLen,
                    char *reply, int replyMax,
                    int *resumeRequested, int *resumeIsStep)
{
   int targetG;
   static const char qxferPrefix[] = "qXfer:features:read:";
   const int qxferPrefixLen = (int)sizeof(qxferPrefix) - 1;

   *resumeRequested = 0;
   *resumeIsStep     = 0;

   if (payLen <= 0)
      return 0;

   targetG = GDBThreadToTarget(s, s->threadG);

   if (pay[0] == '?')
      return GDBCopyReply("S05", reply, replyMax);

   /* Matches both the bare "qSupported" and the "qSupported:xxx" form. */
   if (payLen >= 10 && memcmp(pay, "qSupported", 10) == 0)
      return GDBCopyReply(
         "PacketSize=1000;QStartNoAckMode+;swbreak+;hwbreak+"
         ";qXfer:features:read+;vContSupported+",
         reply, replyMax);

   if (payLen == 15 && memcmp(pay, "QStartNoAckMode", 15) == 0)
   {
      s->noAckMode = 1;
      return GDBCopyReply("OK", reply, replyMax);
   }

   /* qC -- report the current general thread. */
   if (payLen == 2 && pay[0] == 'q' && pay[1] == 'C')
   {
      char buf[16];
      sprintf(buf, "QC%x", (s->threadG > 0) ? s->threadG : 1);
      return GDBCopyReply(buf, reply, replyMax);
   }

   /* qfThreadInfo/qsThreadInfo -- ONLY the 68K is enumerated.
    *
    * gdb reads exactly one target description per connection (the 68K's)
    * and applies it to every thread it knows about, so advertising the
    * GPU/DSP as threads 2/3 made `info threads` / `thread 2` fail with
    * "Remote 'g' packet reply is too long (expected 72 bytes, got 136)".
    * The RISC cores are reached through `monitor regs|disasm|halt
    * gpu|dsp`. Hg2/Hg3 and their GPU/DSP tdesc still work for a raw RSP
    * client that wants them; they are just not offered to stock gdb. */
   if (payLen == 12 && memcmp(pay, "qfThreadInfo", 12) == 0)
      return GDBCopyReply("m1", reply, replyMax);
   if (payLen == 12 && memcmp(pay, "qsThreadInfo", 12) == 0)
      return GDBCopyReply("l", reply, replyMax);

   /* Hg<tid> / Hc<tid> -- select the thread subsequent g/G/m/M/Z/z (Hg) or
    * c/s/vCont (Hc) apply to. Thread IDs are hex, optionally "-1" for
    * "all threads"; an id of no thread is E01. */
   if (payLen >= 2 && pay[0] == 'H' && (pay[1] == 'g' || pay[1] == 'c'))
   {
      unsigned int tid = 0;
      int neg = 0;
      int off = 2;

      if (off < payLen && pay[off] == '-')
      {
         neg = 1;
         off++;
      }

      if (payLen - off > 0)
      {
         if (GDBParseHexU32(pay + off, payLen - off, &tid) < 0)
            return GDBCopyReply("E01", reply, replyMax);
      }

      /* Only "-1" (all), 0 (any) and threads 1-3 exist. Any other id
       * would fall through GDBThreadToTarget() to the selected
       * processor and act on it instead of being refused. */
      if (neg ? tid != 1 : tid > 3)
         return GDBCopyReply("E01", reply, replyMax);

      if (pay[1] == 'g')
         s->threadG = neg ? -1 : (int)tid;
      else
         s->threadC = neg ? -1 : (int)tid;

      return GDBCopyReply("OK", reply, replyMax);
   }

   /* T<tid> -- thread-alive query (a bare hex thread id, or "-1"; not to
    * be confused with any 'q'/'Q'-prefixed tracepoint packet, which this
    * stub does not implement at all -- see "Out of scope"). All three of
    * our threads always exist for the lifetime of the session. */
   if (payLen >= 2 && pay[0] == 'T' &&
       (pay[1] == '-' || (pay[1] >= '0' && pay[1] <= '9') ||
        (pay[1] >= 'a' && pay[1] <= 'f') || (pay[1] >= 'A' && pay[1] <= 'F')))
      return GDBCopyReply("OK", reply, replyMax);

   /* D / vKill / k -- end the session. The emulator keeps running: the
    * transport (gdbtarget.c) acts on detachRequested after the reply is
    * out, by disarming every breakpoint/watchpoint, dropping the client
    * and letting a halted target resume. "D" and "D;pid" both match. */
   if (pay[0] == 'D' && (payLen == 1 || pay[1] == ';'))
   {
      s->detachRequested = GDB_END_REPLY;
      return GDBCopyReply("OK", reply, replyMax);
   }
   if (payLen >= 5 && memcmp(pay, "vKill", 5) == 0 && (payLen == 5 || pay[5] == ';'))
   {
      s->detachRequested = GDB_END_REPLY;
      return GDBCopyReply("OK", reply, replyMax);
   }
   if (payLen == 1 && pay[0] == 'k')
   {
      s->detachRequested = GDB_END_NOREPLY;
      return 0;
   }

   if (pay[0] == 'm')
   {
      unsigned int addr = 0, len = 0;
      int comma = -1;
      int i, n;

      if (!s->ops[targetG] || !s->ops[targetG]->readMemory)
         return 0;

      for (i = 1; i < payLen; i++)
      {
         if (pay[i] == ',')
         {
            comma = i;
            break;
         }
      }

      if (comma < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (GDBParseHexU32(pay + 1, comma - 1, &addr) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (GDBParseHexU32(pay + comma + 1, payLen - comma - 1, &len) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      n = s->ops[targetG]->readMemory(s->user[targetG], addr, (int)len, reply, replyMax);
      if (n < 0)
         return GDBCopyReply("E01", reply, replyMax);

      return n;
   }

   if (pay[0] == 'M')
   {
      unsigned int addr = 0, len = 0;
      int comma = -1, colon = -1;
      int i, rc;

      if (!s->ops[targetG] || !s->ops[targetG]->writeMemory)
         return 0;

      for (i = 1; i < payLen; i++)
      {
         if (pay[i] == ',' && comma < 0)
            comma = i;
         else if (pay[i] == ':' && comma >= 0)
         {
            colon = i;
            break;
         }
      }

      if (comma < 0 || colon < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (GDBParseHexU32(pay + 1, comma - 1, &addr) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (GDBParseHexU32(pay + comma + 1, colon - comma - 1, &len) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if ((unsigned int)(payLen - colon - 1) != len * 2)
         return GDBCopyReply("E01", reply, replyMax);

      rc = s->ops[targetG]->writeMemory(s->user[targetG], addr, (int)len,
                                         pay + colon + 1, (int)len * 2);
      if (rc < 0)
         return GDBCopyReply("E01", reply, replyMax);

      return GDBCopyReply("OK", reply, replyMax);
   }

   if (payLen == 1 && pay[0] == 'g')
   {
      int n;

      if (!s->ops[targetG] || !s->ops[targetG]->readRegisters)
         return 0;

      n = s->ops[targetG]->readRegisters(s->user[targetG], reply, replyMax);
      if (n < 0)
         return GDBCopyReply("E01", reply, replyMax);

      return n;
   }

   if (payLen >= 1 && pay[0] == 'G')
   {
      int rc;

      if (!s->ops[targetG] || !s->ops[targetG]->writeRegisters)
         return 0;

      rc = s->ops[targetG]->writeRegisters(s->user[targetG], pay + 1, payLen - 1);
      if (rc < 0)
         return GDBCopyReply("E01", reply, replyMax);

      return GDBCopyReply("OK", reply, replyMax);
   }

   /* p<n> -- read one register: the n-th 8-hex-digit slice of this
    * target's 'g' layout (every register in both descriptions is 32
    * bits). lldb reads registers this way; gdb uses it for single
    * registers too. An unknown register number is E01, not an empty
    * reply -- an empty one would read as "p unsupported" for good. */
   if (pay[0] == 'p')
   {
      static char regs[GDB_PACKET_MAX];
      unsigned int regno = 0;
      int n;

      if (!s->ops[targetG] || !s->ops[targetG]->readRegisters)
         return 0;
      if (payLen < 2 || GDBParseHexU32(pay + 1, payLen - 1, &regno) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      n = s->ops[targetG]->readRegisters(s->user[targetG], regs, (int)sizeof(regs));
      if (n < 0 || regno >= (unsigned int)(n / 8) || replyMax < 8)
         return GDBCopyReply("E01", reply, replyMax);

      memcpy(reply, regs + regno * 8, 8);
      return 8;
   }

   /* P<n>=<value> -- write one register. The value is 8 hex digits in
    * target (big-endian) byte order, exactly as 'p'/'g' produce it. */
   if (pay[0] == 'P')
   {
      static char regs[GDB_PACKET_MAX];
      unsigned int regno = 0, value = 0;
      int eq = -1;
      int i, n;

      for (i = 1; i < payLen; i++)
      {
         if (pay[i] == '=')
         {
            eq = i;
            break;
         }
      }
      if (eq < 2 || payLen - eq - 1 != 8)
         return GDBCopyReply("E01", reply, replyMax);
      if (GDBParseHexU32(pay + 1, eq - 1, &regno) < 0 ||
          GDBParseHexU32(pay + eq + 1, 8, &value) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (!s->ops[targetG])
         return 0;

      if (s->ops[targetG]->writeRegister)
      {
         if (s->ops[targetG]->writeRegister(s->user[targetG], (int)regno, value) < 0)
            return GDBCopyReply("E01", reply, replyMax);
         return GDBCopyReply("OK", reply, replyMax);
      }

      /* Fallback: read the whole file, patch one slice, write it back. */
      if (!s->ops[targetG]->readRegisters || !s->ops[targetG]->writeRegisters)
         return 0;
      n = s->ops[targetG]->readRegisters(s->user[targetG], regs, (int)sizeof(regs));
      if (n < 0 || regno >= (unsigned int)(n / 8))
         return GDBCopyReply("E01", reply, replyMax);
      memcpy(regs + regno * 8, pay + eq + 1, 8);
      if (s->ops[targetG]->writeRegisters(s->user[targetG], regs, n) < 0)
         return GDBCopyReply("E01", reply, replyMax);
      return GDBCopyReply("OK", reply, replyMax);
   }

   if (pay[0] == 'Z' || pay[0] == 'z')
   {
      int insert = (pay[0] == 'Z');
      unsigned int type = 0, addr = 0, kind = 0;
      int c1 = -1, c2 = -1;
      int i, rc;
      const struct GDBTargetOps *ops = s->ops[targetG];

      if (payLen < 3 || pay[1] < '0' || pay[1] > '4')
         return 0;

      type = (unsigned int)(pay[1] - '0');

      /* Format is fixed: "Z<type-digit>,<addr-hex>,<kind-hex>[;...]" --
       * the first comma is always right after the single type digit. */
      if (pay[2] != ',')
         return GDBCopyReply("E01", reply, replyMax);
      c1 = 2;

      for (i = c1 + 1; i < payLen; i++)
      {
         if (pay[i] == ',')
         {
            c2 = i;
            break;
         }
      }

      if (c2 < 0)
         return GDBCopyReply("E01", reply, replyMax);

      if (GDBParseHexU32(pay + c1 + 1, c2 - c1 - 1, &addr) < 0)
         return GDBCopyReply("E01", reply, replyMax);

      /* The kind field may be followed by ";cond_list"/";cmds" (agent
       * expressions / conditional breakpoints) we don't implement --
       * stop at the first ';' rather than failing the whole packet. */
      {
         int kindEnd = payLen;

         for (i = c2 + 1; i < payLen; i++)
         {
            if (pay[i] == ';')
            {
               kindEnd = i;
               break;
            }
         }

         if (GDBParseHexU32(pay + c2 + 1, kindEnd - c2 - 1, &kind) < 0)
            return GDBCopyReply("E01", reply, replyMax);
      }

      if (!ops || (insert ? !ops->insertBreak : !ops->removeBreak))
         return 0;

      rc = insert ? ops->insertBreak(s->user[targetG], (int)type, addr, kind)
                  : ops->removeBreak(s->user[targetG], (int)type, addr, kind);

      if (rc == -1)
         return 0;
      if (rc == -2)
         return GDBCopyReply("E01", reply, replyMax);

      return GDBCopyReply("OK", reply, replyMax);
   }

   /* 'c'/'s' with an optional resume-address argument (unsupported --
    * we never relocate PC on resume) are both handled the same way: no
    * immediate reply. The eventual stop reply is sent later, out of
    * band, by GDBHalt() when the processor actually halts again. */
   if (pay[0] == 'c' || pay[0] == 's')
   {
      s->stepThread    = 0;   /* 's' steps the Hc thread */
      *resumeRequested = 1;
      *resumeIsStep     = (pay[0] == 's');
      return 0;
   }

   if (payLen >= 5 && memcmp(pay, "vCont", 5) == 0)
   {
      if (payLen == 6 && pay[5] == '?')
         return GDBCopyReply("vCont;c;s", reply, replyMax);

      if (payLen >= 6 && pay[5] == ';')
      {
         int stepThread = GDBVContStepThread(pay, payLen);

         if (stepThread > 3)
            return GDBCopyReply("E01", reply, replyMax);   /* no such thread */
         s->stepThread    = stepThread > 0 ? stepThread : 0;
         *resumeRequested = 1;
         *resumeIsStep     = stepThread >= 0;
         return 0;
      }

      return 0;
   }

   if (payLen > 6 && memcmp(pay, "qRcmd,", 6) == 0)
   {
      static char text[GDB_MONITOR_MAX];
      char cmd[256];
      int cmdLen, textLen, hexLen;

      cmdLen = GDBHexDecodeToText(pay + 6, payLen - 6, cmd, (int)sizeof(cmd) - 1);
      if (cmdLen < 0)
         return GDBCopyReply("E01", reply, replyMax);
      cmd[cmdLen] = '\0'; /* the decoder leaves no terminator at outMax */

      /* `monitor target [68k|gpu|dsp]` is session state, so the engine
       * answers it itself rather than the target's monitor op. */
      if (cmdLen >= 6 && strncmp(cmd, "target", 6) == 0 &&
          (cmd[6] == '\0' || cmd[6] == ' '))
         textLen = GDBMonitorTarget(s, cmd + 6, text, (int)sizeof(text));
      else
      {
         if (!s->ops[GDB_TGT_68K] || !s->ops[GDB_TGT_68K]->monitorCmd)
            return 0;

         textLen = s->ops[GDB_TGT_68K]->monitorCmd(s->user[GDB_TGT_68K], cmd,
                                                   text, (int)sizeof(text));
      }
      /* snprintf-style callbacks return the length they WANTED to write. */
      if (textLen > (int)sizeof(text) - 1)
         textLen = (int)sizeof(text) - 1;
      if (textLen <= 0)
         return GDBCopyReply("OK", reply, replyMax);

      if (s->sendPacket)
      {
         /* Standard qRcmd: 'O' + hex text, as many packets as it takes,
          * then the final OK. gdb acks and prints each one as it comes. */
         static char opkt[GDB_MONITOR_CHUNK * 2 + 2];
         int sent = 0;

         while (sent < textLen)
         {
            int chunk = textLen - sent;

            if (chunk > GDB_MONITOR_CHUNK)
               chunk = GDB_MONITOR_CHUNK;
            opkt[0] = 'O';
            hexLen = GDBHexEncodeText(text + sent, chunk, opkt + 1,
                                      (int)sizeof(opkt) - 1);
            if (hexLen < 0 || s->sendPacket(s->sendCtx, opkt, hexLen + 1) < 0)
               break;
            sent += chunk;
         }
         return GDBCopyReply("OK", reply, replyMax);
      }

      /* No out-of-band sender: one hex reply, truncated to what fits. */
      if (textLen > replyMax / 2)
         textLen = replyMax / 2;
      hexLen = GDBHexEncodeText(text, textLen, reply, replyMax);
      if (hexLen < 0)
         return 0;

      return hexLen;
   }

   if (payLen > qxferPrefixLen && memcmp(pay, qxferPrefix, (size_t)qxferPrefixLen) == 0)
   {
      const struct GDBTargetOps *ops = s->ops[targetG];
      const char *rest = pay + qxferPrefixLen;
      int restLen = payLen - qxferPrefixLen;
      int colonAt = -1, commaAt = -1;
      unsigned int off = 0, len = 0;
      const char *xml;
      int xmlLen = 0;
      int chunk;
      int i;

      /* rest is "<annex>:<offset>,<length>"; we serve one document per
       * target so the annex is accepted but not inspected. */
      for (i = 0; i < restLen; i++)
      {
         if (rest[i] == ':')
         {
            colonAt = i;
            break;
         }
      }
      if (colonAt < 0)
         return GDBCopyReply("E00", reply, replyMax);

      for (i = colonAt + 1; i < restLen; i++)
      {
         if (rest[i] == ',')
         {
            commaAt = i;
            break;
         }
      }
      if (commaAt < 0)
         return GDBCopyReply("E00", reply, replyMax);

      if (GDBParseHexU32(rest + colonAt + 1, commaAt - colonAt - 1, &off) < 0)
         return GDBCopyReply("E00", reply, replyMax);
      if (GDBParseHexU32(rest + commaAt + 1, restLen - commaAt - 1, &len) < 0)
         return GDBCopyReply("E00", reply, replyMax);

      if (!ops)
         return 0;

      xml = ops->targetXML ? ops->targetXML(s->user[targetG], &xmlLen) : NULL;
      if ((!xml || xmlLen <= 0) && targetG == GDB_TGT_68K)
         xml = GDBTarget68KXML(&xmlLen);
      if (!xml || xmlLen <= 0)
         return 0;

      if ((int)off >= xmlLen)
         return GDBCopyReply("l", reply, replyMax);

      chunk = xmlLen - (int)off;
      if (chunk > (int)len)
         chunk = (int)len;
      if (chunk > replyMax - 1)
         chunk = replyMax - 1;
      if (chunk < 0)
         chunk = 0;

      reply[0] = ((int)off + chunk >= xmlLen) ? 'l' : 'm';
      memcpy(reply + 1, xml + off, (size_t)chunk);

      return chunk + 1;
   }

   /* RSP: an empty reply means "I do not implement this packet". */
   return 0;
}
