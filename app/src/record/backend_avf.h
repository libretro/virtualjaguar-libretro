// The macOS recording backend (#1271): AVFoundation's AVAssetWriter, with VideoToolbox doing the encoding in this process.  No
// ffmpeg and no child process.  makeOsBackend() (backend_select.h) returns this on macOS.
//
// What it writes (preset_neutral.h's avfCaps(), judged by osPresetErrors before open()):
//   MP4: H.264 or HEVC video, AAC audio.   MOV: H.264, HEVC, or ProRes (4:2:2 HQ, or 4:4:4 when the preset's pixel format keeps full
//   chroma), AAC, ALAC or 16-bit PCM audio.   The files are fragmented (a fragment a second), as the ffmpeg backend's are, so a
//   crash or an abort leaves a file that plays up to the last fragment.
// How the stream is made, and where it differs from the ffmpeg backend, is in docs/app-recording.md ("Backends").
#pragma once

#include <memory>
#include <string>

#include "record/record_backend.h"

namespace vj::rec {

struct AvfOptions {
    // How long one write waits for the encoder to take a sample before the encoder counts as stopped responding.
    int stallTimeoutMs = 10000;
    // close(): how long finishWriting may take.  Like the ffmpeg backend's, below the Recorder's stop timeout.
    int finishTimeoutMs = kBackendFinishTimeoutMs;
    // Tests: after this many video frames the video input never reports itself ready again (0: from the start, -1: never), which
    // is what a stalled encoder looks like from outside.
    int testStallAfterFrames = -1;
    // open(): how long building and starting the writer may take before the encoder counts as not responding (abort() ends it sooner).
    int openTimeoutMs = 15000;
    // Tests only.
    bool testInvalidVideoSettings = false;   // an impossible video size: canApplyOutputSettings refuses it
    bool testSkipValidation = false;         // ... and with this the check is skipped, so AVFoundation itself raises NSInvalidArgumentException
    int testOpenHangMs = 0;                  // startWriting "takes" this long (a hung encoder start)
    int testCancelWriterAfterFrames = -1;    // the writer is cancelled behind the backend's back after this many pictures
};

std::unique_ptr<RecordBackend> makeAvfBackend(const AvfOptions& options);

}  // namespace vj::rec
