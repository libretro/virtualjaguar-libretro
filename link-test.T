/* Wide symbol export script for white-box test builds.
 *
 * The release / production ABI is link.T, which exports only retro_*.
 * This script is used when the Makefile is invoked with
 * TEST_EXPORTS=1 (set automatically by the `test` target).  It
 * exposes the internal symbols our headless test harnesses dlsym
 * into for white-box testing of the emulator state.
 *
 * If you add a new symbol here, that's an extension to the test ABI
 * only — it does NOT change the production-shipped .so / .dll.
 */
{
   global:
      retro_*;
      DSP*;
      dsp_*;
      m68k_*;
      Jaguar*;
      jaguar*;
      Halfline*;
      jaguarMainRAM;
      m68kClockScalePct;
      riscClockScalePct;
      jaguarMainROM;
      jagMemSpace;
      FindRomIdentifier;
      FindVerifiedRomVariant;
      busArbiter;
      bus_arbiter_set_measured;
      hotspot*;
      busTrace*;
      bus_trace_*;
      bus_timeline_debug;
      bus_timeline_begin_frame;
      bus_timeline_last;
      riscClockScalePct;
      gpuPCSample;
      m68kPCSample;
      m68kPCSampleIdx;
      pcQueue;
      pcQPtr;
      startM68KTracing;
      M68KInstructionHook;
      a6Queue;
      d0Queue;
      GPU*;
      gpu_*;
      JERRY*;
      UART*;
      JLink*;
      VM*;
      InitializeEventList;
      SubtractEventTimes;
      GetTimeToNextEvent;
      HandleNextEvent;
      SetCallbackTime;
      EventStateSave;
      EventStateLoad;
      TOM*;
      OP*;
      tomRam8;
      regs;
      ltxd;
      rtxd;
      lrxd;
      rrxd;
      sclk;
      smode;
      SetSSIWordsXmittedFromButch;
      lowerField;
      vjs;
      hwHazards;
      videoBuffer;
      game_width;
      game_height;
      perf_counters_dump;
      perf_counters_reset;
      perf_counters_register;
      perf_counters_find;
      CDROM*;
      CDIntf*;
      CDTrace*;
      CrashDetect*;
      crashDetectPollWatch;
      BusHazard*;
      vj_log_cb;
      joystickReadCount;
      BUTCH*;
      GetRamPtr;
      bootConfig;
      cd_boot_strategy_*;
      jaguar_cd_*;
      ResolveBootConfig;
      BlitterCompare*;
      BlitterIsHung;
      BlitterNeverEndsApprox;
      BlitterReadLong;
      BlitterWriteLong;
      DAC*;
      Joystick*;
      joypad0Buttons;
      joypad1Buttons;
      InputDev*;
      Quad*;
      MTState*;
      mtMem;
      NVMBios*;
      NVM_*;
      JGD*;
      jgd*;
      shadowHiresResolveHits;
      shadowHiresResolveMissValue;
      shadowHiresResolveMissEpoch;
      shadowHiresResolveMissNoPage;
      shadowHiresN;
      shadowHiresActive;
      shadowFBActive;
      blitMemo*;
      TitleDB*;
      /* Texture dump/replacement (#369) probes + the shadow-framebuffer
       * presentation functions the replacement tests drive directly. */
      TexDump*;
      TexReplace*;
      texDumpEnabled;
      texReplaceEnabled;
      ShadowFB*;
      shadowLineRGB;
      shadowLineTag;
      /* RGB16-direct pack presentation (#528): the gate drives the seam
       * both RGB16 renderers use.  TomLinePackRGB is NOT covered by
       * TOM* -- the prefix differs in case. */
      shadowFBReplActive;
      TomLinePackRGB;
      /* Nx surface probes: the tier-3 (>1x pack art) gates drive the OP's
       * own resolve function and read the Nx line planes directly. */
      ShadowHires*;
      shadowHiresLineSub;
      shadowHiresLineTag;
      shadowHiresLineRepl;
      shadowHiresReplActive;
      /* TitleHook* is NOT covered by TitleDB* -- the applier lives in its
       * own translation unit and its own name prefix. */
      TitleHook*;
      vjtrace_*;
      /* Instruction trace (#1323): test/test_instr_trace_core.c. */
      instr_trace_*;
      instrTrace*;
    VJPerf*;
    vjPerfActive;
    VJDebug*;
    vjDebugFrame;
    /* test_debug_iface part K: the RSP client's Z0/z0 backend and the
     * 68K armed count, to check breakpoint ownership between clients. */
    GDBJaguarOps;
    gdbArmed68K;
    GDBTargetClientGone;
    /* test_debug_iface part Q: the GPU/DSP register-file ops ('G'). */
    GDBGpuOps;
    GDBDspOps;
   local: *;
};
