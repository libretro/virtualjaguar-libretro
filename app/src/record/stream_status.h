// What the App sees of a live stream (#1275): shared between the stream backend's threads and the UI / headless loop, which poll it.  It
// exists because a paused game never calls the Recorder, so the Recorder alone cannot report that the stream gave up.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vj::rec {

enum class StreamState { Starting, Live, Reconnecting, Failed, Ended };

class StreamStatus {
public:
    std::atomic<int> state{int(StreamState::Starting)};
    std::atomic<int> reconnectAttempt{0};         // the attempt in progress (Reconnecting) or the last one made
    std::atomic<uint64_t> reconnects{0};          // reconnect attempts made
    std::atomic<uint64_t> droppedPictures{0}, droppedAudioChunks{0}, droppedAudioFrames{0};   // shed by the send queue
    std::atomic<uint64_t> heldSlots{0}, silentSlots{0}, decimatedPictures{0};                 // the pacer's: held / silent / fast-forward drops
    std::atomic<int64_t> streamNs{0};             // how long the stream has been running (its clock)
    std::atomic<int64_t> liveSinceNs{0};          // stream time when the current connection came up
    std::atomic<bool> pauseTimeout{false};        // "while paused: end the stream" fired

    StreamState get() const { return StreamState(state.load(std::memory_order_acquire)); }
    // Failed is terminal: whoever else reports a state afterwards (the sender about to say Live or Reconnecting after the clock thread
    // latched a failure) changes nothing.  Only fail() writes Failed.
    void set(StreamState s)
    {
        int cur = state.load(std::memory_order_acquire);
        while (cur != int(StreamState::Failed) && !state.compare_exchange_weak(cur, int(s), std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
    }
    bool failed() const { return get() == StreamState::Failed; }
    // Latches the first failure (already redacted by the caller).
    void fail(const std::string& why)
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (failure_.empty()) failure_ = why;
        }
        state.store(int(StreamState::Failed), std::memory_order_release);
    }
    std::string failure() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return failure_;
    }
    std::string detail() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return detail_;
    }
    // Things worth telling the user about a stream that ended without a failure ("the end of the stream may not have arrived").
    void addNote(const std::string& n)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!n.empty()) notes_.push_back(n);
    }
    std::string notes() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::string r;
        for (const std::string& n : notes_) r += (r.empty() ? "" : "; ") + n;
        return r;
    }
    void setDetail(const std::string& d)
    {
        std::lock_guard<std::mutex> lk(mu_);
        detail_ = d;
    }
    uint64_t dropped() const { return droppedPictures.load() + droppedAudioChunks.load(); }

private:
    mutable std::mutex mu_;
    std::string failure_, detail_;
    std::vector<std::string> notes_;
};

}  // namespace vj::rec
