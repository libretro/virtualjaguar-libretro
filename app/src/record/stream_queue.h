// The send queue between the stream's clock and ffmpeg's stdin (#1275).  Bounded, never blocks the producer: when ffmpeg stops reading
// (a stalled network) the queue sheds the OLDEST picture first, and only when no picture is left the oldest audio, and counts what it
// shed.  The pacer feeds it from its own thread and the sender thread drains it, so the Recorder's writer never waits on the network.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include "record/stream_pacer.h"

namespace vj::rec {

struct StreamItem {
    bool isVideo = true;
    int64_t streamNs = 0;          // video: the slot's stream time
    Picture pic;
    int64_t audioPts = 0;          // audio: samples sent before this chunk
    std::vector<int16_t> pcm;      // audio: interleaved stereo
};

class SendQueue {
public:
    // maxItems: the most packets of both kinds together.  maxVideo / maxAudioFrames (0 = no limit of its own): each kind is also held to its own
    // length, so a backlog never holds more than that much of either (video is shed first when the total is over, which alone would leave room
    // for nearly twice the audio once the pictures are gone).
    // maxVideoBytes (0 = none): the queued pictures together are also held to this many bytes (oldest shed first, the newest always stays): with
    // overlays a picture is the full output size, and a count alone would allow a gigabyte.
    explicit SendQueue(size_t maxItems, size_t maxVideo = 0, size_t maxAudioFrames = 0, size_t maxVideoBytes = 0)
        : max_(maxItems < 2 ? 2 : maxItems), maxVideo_(maxVideo), maxAudioFrames_(maxAudioFrames), maxVideoBytes_(maxVideoBytes) {}
    size_t videoBytes() const;   // bytes of the pictures queued now
    void pushVideo(int64_t streamNs, const Picture& pic);
    void pushAudio(int64_t audioPts, std::vector<int16_t>&& pcm);
    // Waits up to timeoutMs for an item; false when none came (or the queue is closed and empty).
    bool pop(StreamItem& out, int timeoutMs);
    void clear();                 // everything queued is shed (counted as dropped): the connection it was for is gone
    void close();                 // wakes pop(); pushes after it are ignored
    size_t size() const;
    uint64_t droppedVideo() const { return droppedVideo_.load(std::memory_order_relaxed); }
    uint64_t droppedAudioChunks() const { return droppedAudio_.load(std::memory_order_relaxed); }
    uint64_t droppedAudioFrames() const { return droppedAudioFrames_.load(std::memory_order_relaxed); }

private:
    void shedLocked();
    void shedKindLocked(bool video);
    const size_t max_, maxVideo_, maxAudioFrames_, maxVideoBytes_;
    size_t videoBytes_ = 0;
    static size_t bytesOf(const StreamItem& i) { return i.pic ? i.pic->size() * sizeof(uint32_t) : 0; }
    size_t audioFrames_ = 0;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<StreamItem> q_;
    size_t videos_ = 0;
    bool closed_ = false;
    std::atomic<uint64_t> droppedVideo_{0}, droppedAudio_{0}, droppedAudioFrames_{0};
};

}  // namespace vj::rec
