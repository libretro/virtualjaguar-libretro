// The Windows recording backend (#1271): Media Foundation's sink writer, with the encoding done in this process.  No ffmpeg and no
// child process.  makeOsBackend() (backend_select.h) returns this on Windows.
//
// What it writes (preset_neutral.h's mfCaps(), judged by osPresetErrors before open()):
//   MP4: H.264 or HEVC video, AAC audio (48000 Hz; 96, 128, 160 or 192 kbps, the nearest to the preset's).
//   The file is a plain MP4, not a fragmented one: its index is written when the recording finishes, so a recording that does not
//   finish (a crash, a stopped encoder) leaves a file that most players cannot open.  The ffmpeg backend's files are fragmented.
// Media Foundation is loaded when it is first needed (mfplat.dll, mfreadwrite.dll): a Windows without it (the N editions without the
// Media Feature Pack, a Server without the feature) starts as usual and osBackendAvailable() is false there.
// How the stream is made, and where it differs from the ffmpeg backend, is in docs/app-recording.md ("Recording without ffmpeg").
#pragma once

#include <memory>
#include <string>

#include "record/record_backend.h"

namespace vj::rec {

struct MfOptions {
    // How long one write waits for the encoder to take a sample before the encoder counts as stopped responding.
    int stallTimeoutMs = 10000;
    // close(): how long finishing the file may take.  Like the ffmpeg backend's, below the Recorder's stop timeout.
    int finishTimeoutMs = kBackendFinishTimeoutMs;
    // open(): how long building and starting the writer may take before the encoder counts as not responding (abort() ends it sooner).
    int openTimeoutMs = 15000;
    // Tests: after this many video frames a video write never returns (-1: never), which is what a stalled encoder looks like from
    // outside.
    int testStallAfterFrames = -1;
    int testOpenHangMs = 0;   // tests: starting the writer "takes" this long
};

// True when Media Foundation loads and starts on this machine.  Looked up once (a few milliseconds), then remembered.
bool mfAvailable();

std::unique_ptr<RecordBackend> makeMfBackend(const MfOptions& options);

}  // namespace vj::rec
