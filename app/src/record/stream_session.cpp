#include "record/stream_session.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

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

// The last words of ffmpeg, made safe to show.  Control characters become '?'.  Of its last lines the ones that say what went wrong
// (error, failed, refused, ...) are kept, the last two of them; with none, its last line.  One line, capped.
std::string tidyTail(const std::string& tailIn)
{
    std::vector<std::string> lines;
    {
        std::string cur;
        for (char ch : tailIn) {
            const unsigned char u = (unsigned char)ch;
            if (ch == '\n') {
                lines.push_back(cur);
                cur.clear();
            } else {
                cur.push_back((u < 0x20 || u == 0x7f) ? '?' : ch);
            }
        }
        lines.push_back(cur);
    }
    auto blank = [](const std::string& l) { return l.find_first_not_of(" \t?") == std::string::npos; };
    lines.erase(std::remove_if(lines.begin(), lines.end(), blank), lines.end());
    static const char* const kWords[] = {"error", "fail", "refused", "invalid", "unable", "cannot", "could not", "not supported", "denied",
                                         "timed out", "unauthor", "forbidden", "reset by", "closed", "no such", "unknown", "not found"};
    std::vector<std::string> bad;
    for (const std::string& l : lines) {
        std::string low = l;
        for (char& c : low) c = char(std::tolower((unsigned char)c));
        for (const char* w : kWords)
            if (low.find(w) != std::string::npos) {
                bad.push_back(l);
                break;
            }
    }
    std::vector<std::string>& pick = bad.empty() ? lines : bad;
    std::string t;
    const size_t from = pick.size() > 2 ? pick.size() - 2 : 0;
    if (bad.empty() && !pick.empty()) t = pick.back();
    else
        for (size_t i = from; i < pick.size(); ++i) t += (t.empty() ? "" : " / ") + pick[i];
    if (t.size() > 300) {
        t.erase(0, t.size() - 300);
        t.insert(0, "...");
    }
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
    lastReason_ = reason;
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
    st_.reconnects.fetch_add(1);
    st_.set(StreamState::Reconnecting);
    const int64_t until = clock_() + d.delayNs;
    while (!stopping_.load() && clock_() < until) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    q_.clear();   // what piled up meanwhile is the old connection's picture: the new one starts from the present
    return !stopping_.load();
}

void StreamSender::run()
{
    const double sr = cfg_.fmt.sampleRate ? double(cfg_.fmt.sampleRate) : 48000.0;
    bool childUp = false;   // an ffmpeg is running now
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
        childUp = true;
        // Not LIVE yet: ffmpeg takes the header at once whether or not the server ever answers.  It counts as connected once it has run
        // for liveAfterNs without exiting (a refused connection ends it long before that); until then the state stays Starting / Reconnecting.
        const int64_t upAt = clock_();
        bool live = false;

        bool haveBase = false;
        int64_t baseNs = 0, baseSamples = 0;
        bool broke = false;
        while (!stopping_.load()) {
            int code;
            if (link_.exited(code)) {
                broke = true;
                break;
            }
            if (!live && clock_() - upAt >= cfg_.reconnect.liveAfterNs) {
                live = true;
                policy_.onConnected(clock_());
                st_.set(StreamState::Live);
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
        if (stopping_.load()) break;   // aborted, or a normal stop that found ffmpeg gone: the stop below says what to say
        childUp = false;
        if (!retryAfter(exitReason(stalled_.load()))) break;
    }
    if (childUp && graceful_.load()) {
        // A normal stop: let ffmpeg flush what it holds and say goodbye to the server.  Its exit status is the proof that the stream got through:
        // a connection that was never made makes ffmpeg exit with an error even when it had taken every byte we wrote.
        link_.closeInput();
        int code = 0;
        if (!link_.finish(cfg_.finishTimeoutMs, code)) {
            link_.release();
        } else if (code != 0 && !st_.failed()) {
            const std::string tail = redactSecrets(tidyTail(link_.stderrTail()), cfg_.secrets);
            st_.fail("The stream did not get through: ffmpeg ended with status " + std::to_string(code) + (tail.empty() ? std::string() : ": " + tail));
        }
    } else {
        link_.release();
        // Stopped while no ffmpeg was running (waiting to reconnect): the stream was down at the end, which a normal stop should not hide.
        if (!childUp && graceful_.load() && !lastReason_.empty() && !st_.failed())
            st_.fail(redactSecrets("The stream was not connected when it ended. " + lastReason_, cfg_.secrets));
    }
    if (!st_.failed()) st_.set(StreamState::Ended);
}

}  // namespace vj::rec
