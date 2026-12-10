// The ffmpeg backend's internal factory (#1261): the same backend as makeFfmpegBackend, with the time close() waits for
// ffmpeg to finish writing made a parameter so a test can shorten it.  Not part of the app's API.
#pragma once

#include <memory>

#include "record/record_backend.h"

namespace vj::rec {

constexpr int kFfmpegFinishTimeoutMs = kBackendFinishTimeoutMs;   // (kRecorderStopTimeoutMs, in record_backend.h, stays above it)

std::unique_ptr<RecordBackend> makeFfmpegBackendWithTimeout(const FfmpegInfo& info, int finishTimeoutMs);

}  // namespace vj::rec
