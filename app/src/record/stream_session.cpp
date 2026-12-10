#include "record/stream_session.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>

#include "record/mkv_stream.h"
#include "record/stream_redact.h"

namespace vj::rec {

ReconnectDecision ReconnectPolicy::onFailure(int64_t nowNs)
{
    if (connected_ && nowNs - connectedAt_ >= c_.healthyNs) failures_ = 0;
    connected_ = false;
    ++failures_;
    ReconnectDecision d;
    if (failures_ > c_.maxAttempts) return d;
    d.retry = true;
    d.attempt = failures_;
    int64_t delay = c_.backoffBaseNs;
    for (int i = 1; i < failures_ && delay < c_.backoffMaxNs; ++i) delay *= 2;
    d.delayNs = std::min(delay, c_.backoffMaxNs);
    return d;
}

namespace {

// The last words of ffmpeg, made safe to show: control characters become '?', and only the last few lines of the tail, capped.
std::string tidyTail(const std::string& tailIn)
{
    std::string t = tailIn;
    for (char& ch : t) {
        const unsigned char u = (unsigned char)ch;
        if ((u < 0x20 && ch != '\n') || u == 0x7f) ch = '?';
    }
    if (t.size() > 600) {
        t.erase(0, t.size() - 600);
        t.insert(0, "...");
    }
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    return t;
}

}  // namespace

StreamSender::StreamSender(const SenderConfig& c, StreamLink& link, SendQueue& q, StreamStatus& st, Clock clock)
    : cfg_(c), link_(link), q_(q), st_(st), clock_(std::move(clock)), policy_(c.reconnect)
{
}

StreamSender::~StreamSender() { stop(false); }

void StreamSender::start() { th_ = std::thread([this] { run(); }); }

void StreamSender::stop(bool graceful)
{
    if (!th_.joinable()) return;
    graceful_.store(graceful);
    stopping_.store(true);
    q_.close();
    if (!graceful) link_.abort();
    th_.join();
}

void StreamSender::abort()
{
    stopping_.store(true);
    graceful_.store(false);
    q_.close();
    link_.abort();
}

void StreamSender::checkStall(int64_t nowNs)
{
    const int64_t s = writeStart_.load();
    if (s != 0 && nowNs - s > cfg_.stallNs && !stalled_.exchange(true)) link_.abort();
}

bool StreamSender::writeGuarded(const void* d, size_t n)
{
    writeStart_.store(clock_());
    const bool ok = link_.write(d, n);
    writeStart_.store(0);
    return ok && !stopping_.load();
}

std::string StreamSender::exitReason(bool stalled)
{
    int code = -1;
    if (!link_.exited(code) && !link_.finish(1500, code)) link_.release();   // (a child that will not exit is killed so its stderr is complete)
    const std::string tail = redactSecrets(tidyTail(link_.stderrTail()), cfg_.secrets);
    std::string r;
    if (stalled) r = "ffmpeg stopped accepting data for " + std::to_string(cfg_.stallNs / 1000000000) + " s";
    else r = "ffmpeg exited" + (code >= 0 ? " (status " + std::to_string(code) + ")" : std::string());
    if (!tail.empty()) r += ": " + tail;
    return r;
}

bool StreamSender::retryAfter(const std::string& reason)
{
    link_.release();
    const ReconnectDecision d = policy_.onFailure(clock_());
    if (!d.retry) {
        std::string msg = cfg_.reconnect.maxAttempts > 0
                              ? "The stream ended: the connection was lost and " + std::to_string(cfg_.reconnect.maxAttempts) +
                                    " reconnect attempts failed. " + reason
                              : "The stream ended: " + reason;
        st_.fail(redactSecrets(msg, cfg_.secrets));
        return false;
    }
    st_.reconnectAttempt.store(d.attempt);
    st_.set(StreamState::Reconnecting);
    const int64_t until = clock_() + d.delayNs;
    while (!stopping_.load() && clock_() < until) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    q_.clear();   // what piled up meanwhile is the old connection's picture: the new one starts from the present
    return !stopping_.load();
}

void StreamSender::run()
{
    const double sr = cfg_.fmt.sampleRate ? double(cfg_.fmt.sampleRate) : 48000.0;
    bool connected = false;
    while (!stopping_.load()) {
        stalled_.store(false);
        std::string err;
        if (!link_.start(err)) {
            if (!retryAfter("Could not start ffmpeg: " + redactSecrets(err, cfg_.secrets))) break;
            continue;
        }
        std::unique_ptr<MkvStream> mkv(new MkvStream([this](const void* d, size_t n) { return writeGuarded(d, n); }, cfg_.fmt));
        if (!mkv->writeHeader()) {
            if (stopping_.load()) break;
            if (!retryAfter(exitReason(stalled_.load()))) break;
            continue;
        }
        connected = true;
        policy_.onConnected(clock_());
        if (everConnected_) st_.reconnects.fetch_add(1);
        everConnected_ = true;
        st_.set(StreamState::Live);

        bool haveBase = false;
        int64_t baseNs = 0, baseSamples = 0;
        bool broke = false;
        while (!stopping_.load()) {
            int code;
            if (link_.exited(code)) {
                broke = true;
                break;
            }
            StreamItem it;
            if (!q_.pop(it, 50)) continue;
            if (!haveBase) {   // every connection starts its own timeline at 0
                haveBase = true;
                baseNs = it.isVideo ? it.streamNs : int64_t(double(it.audioPts) * 1e9 / sr);
                baseSamples = int64_t(double(baseNs) * sr / 1e9);
            }
            bool ok;
            if (it.isVideo) ok = mkv->writeVideo(std::max<int64_t>(it.streamNs - baseNs, 0), it.pic->data());
            else ok = mkv->writeAudio(std::max<int64_t>(it.audioPts - baseSamples, 0), it.pcm.data(), it.pcm.size() / 2);
            if (!ok) {
                broke = true;
                break;
            }
        }
        if (!broke) break;   // stopping
        if (stopping_.load() && graceful_.load()) break;
        if (stopping_.load()) break;   // aborted: not a failure to report here (the backend says why)
        if (!retryAfter(exitReason(stalled_.load()))) break;
    }
    // A normal stop: let ffmpeg flush what it holds and say goodbye to the server.
    if (connected && graceful_.load()) {
        link_.closeInput();
        int code = 0;
        if (!link_.finish(cfg_.finishTimeoutMs, code)) link_.release();
    } else {
        link_.release();
    }
    if (!st_.failed()) st_.set(StreamState::Ended);
}

}  // namespace vj::rec
