// What the Recorder hands finished packets to (#1261).  One backend per session; every call comes from the Recorder's
// single writer thread, in order: open, then writeVideo / writeAudio, then close.
#pragma once

#include <memory>
#include <string>

#include "record/record_types.h"

namespace vj::rec {

// How long a backend's close() may take to finish the file before it gives up, and how long the App's Recorder lets the writer drain and
// close before it aborts the backend (the second stays above the first, or a healthy backend still flushing gets aborted).
constexpr int kBackendFinishTimeoutMs = 30000;
constexpr int kRecorderStopTimeoutMs = kBackendFinishTimeoutMs + 10000;

struct Preset;       // the encoder preset (record_presets.h)
struct FfmpegInfo;   // the user's ffmpeg (ffmpeg_probe.h)

class RecordBackend {
public:
    virtual ~RecordBackend() {}
    virtual const char* id() const = 0;
    // Runs when the first frame arrives, so f.width/f.height are known.  false + err = no recording.
    virtual bool open(const Format& f, const Preset& p, const std::string& path, std::string& err) = 0;
    // The packet's pixels / samples are only valid for the duration of the call.
    virtual bool writeVideo(const VideoPacket& v) = 0;   // false = failed; close() says why
    virtual bool writeAudio(const AudioPacket& a) = 0;
    virtual CloseResult close() = 0;
    // Callable from any thread, at any time once open() has started (and until close() returns).  Must make an in-flight
    // or later writeVideo/writeAudio (and open) return false promptly; close() is still called afterwards on the writer
    // thread.  The Recorder calls it once per session, when the encoder stopped responding.  A backend whose abort()
    // does not unblock it is broken: the Recorder never detaches or kills the writer.
    virtual void abort() {}
};

// Writes nothing; close().detail is "video=<n> audio=<n> vhash=<8 hex> ahash=<8 hex>": FNV-1a (offset 2166136261,
// prime 16777619) over every written frame's (pixel & 0x00FFFFFF) as 4 little-endian bytes, and over the PCM bytes.
// audio counts stereo frames.  For tests and for headless runs that only need the hashes.
std::unique_ptr<RecordBackend> makeNullBackend();

// Feeds the stream (Matroska on ffmpeg's stdin) to a user-installed ffmpeg that encodes it to the preset's file.  `info`
// is copied.  open() fails with "No usable encoder for <encoder>" when the preset's encoder does not resolve; close()
// waits up to 30 s for ffmpeg to finish writing.  A failed session leaves the partial output where it is and names it.
std::unique_ptr<RecordBackend> makeFfmpegBackend(const FfmpegInfo& info);

}  // namespace vj::rec
