// The sending side of a live stream (#1275): one thread that feeds ffmpeg's stdin from the send queue, notices when ffmpeg or the network
// is gone, and starts ffmpeg again (a new child each time: a Child is spawned once) with a growing pause, up to a limit, before the
// stream ends with a plain message.
//
// Threads: the sender thread (run by start()) does everything except checkStall() and abort(), which the backend's clock thread and the
// Recorder's stop path call from outside.  The ffmpeg child sits behind StreamLink so the whole state machine runs in a unit test against a
// fake one.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "record/record_types.h"
#include "record/stream_queue.h"
#include "record/stream_status.h"

namespace vj::rec {

// ---- the reconnect rule (pure) -------------------------------------------------------------------------------------------------------
struct ReconnectConfig {
    int maxAttempts = 5;                  // reconnects in a row; 0 = the first failure ends the stream
    int64_t backoffBaseNs = 1000000000;   // the pause before the first retry; doubles each time
    int64_t backoffMaxNs = 15000000000;
    int64_t healthyNs = 30000000000;      // a connection that lasted this long was a good one: the count starts again (keep it above the stall time)
    int64_t liveAfterNs = 2000000000;     // ffmpeg that has taken data this long without exiting is taken to be connected (LIVE); before that a refused connection looks the same as a slow one
};

struct ReconnectDecision {
    bool retry = false;
    int64_t delayNs = 0;
    int attempt = 0;   // which retry this is (1 = the first)
};

class ReconnectPolicy {
public:
    explicit ReconnectPolicy(const ReconnectConfig& c) : c_(c) {}
    void onConnected(int64_t nowNs)
    {
        connected_ = true;
        connectedAt_ = nowNs;
    }
    // A connection (or an attempt at one) failed.
    ReconnectDecision onFailure(int64_t nowNs);
    int failures() const { return failures_; }
private:
    ReconnectConfig c_;
    int failures_ = 0;
    bool connected_ = false;
    int64_t connectedAt_ = 0;
};

// ---- the ffmpeg child ----------------------------------------------------------------------------------------------------------------
class StreamLink {
public:
    virtual ~StreamLink() {}
    virtual bool start(std::string& err) = 0;             // a new ffmpeg, stdin piped (sender thread)
    virtual bool write(const void* d, size_t n) = 0;      // sender thread; false = the child is gone or was aborted
    virtual bool exited(int& code) = 0;                   // non-blocking: has the current child exited
    virtual void closeInput() = 0;
    virtual bool finish(int timeoutMs, int& code) = 0;    // waits for the child to exit; false = it did not in time
    virtual void abort() = 0;                             // ANY thread: kills the child so a blocked write() returns false; safe against release()
    virtual void release() = 0;                           // sender thread: kills, reaps and drops the current child
    virtual std::string stderrTail() = 0;                 // of the current (or just released) child
};

struct SenderConfig {
    Format fmt;                           // width, height, fps (the stream's), sampleRate
    ReconnectConfig reconnect;
    int64_t stallNs = 5000000000;         // a write blocked this long on an established connection is a lost one
    int64_t connectStallNs = 15000000000; // ... while the connection may still be being made (until the child has run this long): the handshake of RTMPS / WHIP is slow, not lost.  ffmpeg takes the header and a probe's worth of data before it connects, so uptime and accepted writes prove nothing about the handshake: only time does
    int64_t stopWriteNs = 1000000000;     // a normal stop aborts a write that is still blocked after this long (the network is not coming back for it)
    int finishTimeoutMs = 5000;           // how long a normal stop waits for ffmpeg to flush
    int64_t drainNs = 2000000000;         // how long a normal stop keeps sending what is still queued before it closes ffmpeg's input
    std::vector<std::string> secrets;     // everything shown goes through redactSecrets with these
};

// ffmpeg's stderr made safe to show in one line: the secrets are taken out of the WHOLE text first, then the lines that say what went wrong
// are picked and the result is capped (never cutting into a "***").  Exposed for the tests.
std::string tidyStreamTail(const std::string& rawStderr, const std::vector<std::string>& secrets);

class StreamSender {
public:
    using Clock = std::function<int64_t()>;   // monotonic nanoseconds
    StreamSender(const SenderConfig& c, StreamLink& link, SendQueue& q, StreamStatus& st, Clock clock);
    ~StreamSender();
    void start();
    // Ends the thread.  graceful: close ffmpeg's input and let it finish; otherwise it is killed.  Idempotent.
    void stop(bool graceful);
    void checkStall(int64_t nowNs);   // any thread: a write blocked past the stall limit aborts the child (the write it measured, not a later one)
    void abort();                     // any thread: the session is over now
    // any thread: the connection is to be dropped and made again (the machine slept: what is queued is old, and the server has long given up).
    void requestReconnect(const std::string& why);

private:
    void run();
    bool retryAfter(const std::string& reason);   // false = out of attempts (status failed)
    std::string exitReason(bool stalled);
    bool writeGuarded(const void* d, size_t n);
    bool done() const { return stopping_.load() || st_.failed(); }
    bool draining();   // a normal stop with pictures or audio still queued, inside the drain time and with the network taking data
    void abortStalledWrite(int64_t nowNs, int64_t limitNs, bool forStop);
    std::string stopNote();

    SenderConfig cfg_;
    StreamLink& link_;
    SendQueue& q_;
    StreamStatus& st_;
    Clock clock_;
    ReconnectPolicy policy_;
    std::thread th_;
    std::atomic<bool> stopping_{false}, graceful_{false}, stalled_{false}, finished_{false}, forced_{false}, stopAborted_{false};
    std::atomic<int64_t> upAtNs_{0};   // when the current ffmpeg was started (0 = none): the connect grace counts from here
    std::atomic<int64_t> drainUntilNs_{0};   // a normal stop: the queue is sent until then
    std::string lastReason_;   // the sender thread's: why the last connection ended ("" = none has)
    bool everLive_ = false;    // some connection of this stream was LIVE (sender thread)
    int64_t downSinceNs_ = 0;  // when the connection last went away (sender thread)
    std::mutex wmu_;           // the write in progress: when it began and which it is, so an abort is tied to the write it measured
    int64_t writeStart_ = 0;   // clock value when the write in progress began; 0 = none
    uint64_t writeSeq_ = 0;
    std::mutex forceMu_;
    std::string forceReason_;
};

}  // namespace vj::rec
