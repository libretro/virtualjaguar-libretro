// What the Recorder hands finished packets to (#1261).  One backend per session; every call comes from the Recorder's
// single writer thread, in order: open, then writeVideo / writeAudio, then close.
#pragma once

#include <memory>
#include <string>

#include "record/record_types.h"

namespace vj::rec {

struct Preset;   // the encoder preset; defined with the ffmpeg backend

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
};

// Writes nothing; close().detail is "video=<n> audio=<n> vhash=<8 hex> ahash=<8 hex>": FNV-1a (offset 2166136261,
// prime 16777619) over every written frame's (pixel & 0x00FFFFFF) as 4 little-endian bytes, and over the PCM bytes.
// audio counts stereo frames.  For tests and for headless runs that only need the hashes.
std::unique_ptr<RecordBackend> makeNullBackend();

}  // namespace vj::rec
