// Streaming in an edition that has none (#1275, #1271): a stream is ffmpeg's, and the Mac App Store edition runs no ffmpeg
// (record/record_edition.h: VJ_RECORD_FFMPEG 0).  Its menus, keys and Settings show no streaming control, so nothing here is ever
// asked to start one; these are the App's stream entry points with nothing behind them (stream_app.cpp is not built).
#include "app.h"

#if !VJ_RECORD_FFMPEG
namespace vj {

void App::loadStreamSettings() {}   // the stream key stays unset: no key press reaches toggleStreaming()
void App::toggleStreaming() {}
bool App::streamingLive() const { return false; }
std::string App::streamIndicatorText() const { return {}; }
rec::StreamSettings App::effectiveStreamSettings() const { return {}; }
bool App::beginStreamingNow() { return false; }
void App::streamFrame() {}
void App::reportStreaming(const rec::CloseResult&) {}

bool App::startStreamImpl(std::string& err)
{
    err = "Streaming is not available in the Mac App Store build";
    return false;
}

}  // namespace vj
#endif
