// The live-stream backend (#1275): a RecordBackend whose output is a connection, not a file.  The Recorder's writer hands it the emulator's
// pictures and audio; it never blocks them.  Inside, a clock thread cuts them into real-time slots (StreamPacer), the slots go through a
// bounded send queue to a sender thread that feeds a user-installed ffmpeg (StreamSender), and ffmpeg is started again, with a growing pause,
// when the connection is lost.  The App reads what happens through the shared StreamStatus.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "record/ffmpeg_probe.h"
#include "record/record_backend.h"
#include "record/stream_config.h"
#include "record/stream_session.h"
#include "record/stream_status.h"

namespace vj::rec {

struct StreamBackendConfig {
    FfmpegInfo info;                     // the probed ffmpeg (probeStreamCaps done)
    StreamSettings settings;
    std::string key;                     // the secret: never logged, never in a message
    int64_t connectStallNs = 0;          // the stall limit until the connection has been LIVE (0 = the sender's 15 s; tests shorten it)
    std::shared_ptr<StreamStatus> status;   // required
    bool printArgs = false;              // headless: print the redacted ffmpeg command line to stderr once
};

// Makes the link to ffmpeg for a session; the default starts the program named by argv[0].
using StreamLinkFactory = std::function<std::unique_ptr<StreamLink>(const std::vector<std::string>& argv)>;

std::unique_ptr<RecordBackend> makeStreamBackend(const StreamBackendConfig& c);
// The same with the link made by `f` (the tests use a fake ffmpeg), and the sender's timings overridable.  `resolve` false skips the
// encoder / protocol checks (a fake ffmpeg has no real encoder list).
std::unique_ptr<RecordBackend> makeStreamBackendWith(const StreamBackendConfig& c, StreamLinkFactory f, const ReconnectConfig& rc, bool resolve);

}  // namespace vj::rec
