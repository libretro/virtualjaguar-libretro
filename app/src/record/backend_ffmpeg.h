// The ffmpeg backend's internal factory (#1261): the same backend as makeFfmpegBackend, with the time close() waits for
// ffmpeg to finish writing made a parameter so a test can shorten it.  Not part of the app's API.
#pragma once

#include <memory>

#include "record/record_backend.h"

namespace vj::rec {

constexpr int kFfmpegFinishTimeoutMs = 30000;
// How long the App's Recorder lets the writer drain and close before it aborts the backend.  Must stay above
// kFfmpegFinishTimeoutMs, or a healthy ffmpeg that is still flushing gets killed.
constexpr int kRecorderStopTimeoutMs = kFfmpegFinishTimeoutMs + 10000;

std::unique_ptr<RecordBackend> makeFfmpegBackendWithTimeout(const FfmpegInfo& info, int finishTimeoutMs);

}  // namespace vj::rec
