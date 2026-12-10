// What this edition of the app has of video recording (#1271).
//
//   Every edition records through the RecordBackend contract.  The macOS encoder (backend_avf.mm) needs no child process, so it is the one
//   the Mac App Store edition has: its sandbox cannot run ffmpeg.
//   VJ_RECORD_FFMPEG: 1 where ffmpeg may be run (everything but the Mac App Store edition): the ffmpeg backend, finding and probing it,
//   its install help, batch export and shader re-export (both run ffmpeg).  0: none of that is compiled in, and no symbol of it is linked.
#pragma once

#ifdef VJ_MAC_APP_STORE
#define VJ_RECORD_FFMPEG 0
#else
#define VJ_RECORD_FFMPEG 1
#endif
