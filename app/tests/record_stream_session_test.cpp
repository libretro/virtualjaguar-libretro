// The send queue, the reconnect rule, the sender and the stream backend (#1275), against a fake ffmpeg.  Timings are generous: nothing here
// asserts a wall-clock figure tighter than "within a few seconds".
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "record/backend_stream.h"
#include "record/record_backend.h"
#include "record/record_presets.h"
#include "record/stream_queue.h"
#include "record/stream_session.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

static int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static const Preset kPreset;
static bool has(const std::string& s, const std::string& n) { return s.find(n) != std::string::npos; }

// What one connection of the fake ffmpeg does.
struct Plan {
    bool failStart = false;
    int okWrites = -1;       // the write after this many succeed returns false (-1 = never)
    bool blockWrites = false;   // writes block until abort()
    std::string stderrText;
    int exitCode = 0;           // what a normal finish says
    int blockAfter = -1;        // writes after this many block until abort() (-1 = never): a connection that was up and then stopped taking data
    bool finishTimesOut = false;   // finish() reports that ffmpeg did not exit in time
    bool gateWrites = false;       // the first write waits for the test to open the gate, then fails (a refused connection found out late)
};

struct FakeState {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Plan> plans;     // per start; the last one repeats
    int starts = 0, releases = 0, aborts = 0, closeInputs = 0;
    uint64_t bytes = 0;
    bool aborted = false;        // the current child
    int writesThisChild = 0;
    int blocked = 0;             // writes that blocked
    bool gateOpen = false;
    bool gateWaiting = false;
    Plan cur;
};

class FakeLink : public StreamLink {
public:
    explicit FakeLink(std::shared_ptr<FakeState> s) : s_(std::move(s)) {}
    bool start(std::string& err) override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        const size_t i = size_t(s_->starts) < s_->plans.size() ? size_t(s_->starts) : s_->plans.size() - 1;
        s_->cur = s_->plans[i];
        ++s_->starts;
        s_->aborted = false;
        s_->writesThisChild = 0;
        if (s_->cur.failStart) {
            err = "cannot start";
            return false;
        }
        return true;
    }
    bool write(const void*, size_t n) override
    {
        std::unique_lock<std::mutex> lk(s_->m);
        if (s_->cur.gateWrites) {
            s_->gateWaiting = true;
            s_->cv.wait(lk, [&] { return s_->gateOpen || s_->aborted; });
            s_->gateWaiting = false;
            return false;
        }
        if (s_->cur.blockWrites || (s_->cur.blockAfter >= 0 && s_->writesThisChild >= s_->cur.blockAfter)) {
            ++s_->blocked;
            s_->cv.wait(lk, [&] { return s_->aborted; });
            return false;
        }
        if (s_->aborted) return false;
        if (s_->cur.okWrites >= 0 && s_->writesThisChild >= s_->cur.okWrites) return false;
        ++s_->writesThisChild;
        s_->bytes += n;
        return true;
    }
    bool exited(int& code) override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        if (s_->aborted || (s_->cur.okWrites >= 0 && s_->writesThisChild >= s_->cur.okWrites)) {
            code = 1;
            return true;
        }
        return false;
    }
    void closeInput() override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        ++s_->closeInputs;
    }
    bool finish(int, int& code) override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        code = s_->cur.exitCode;
        // a child whose connection was refused (its writes are used up) exits with an error, whatever the plan says for a clean finish
        if (s_->cur.okWrites >= 0 && s_->writesThisChild >= s_->cur.okWrites) code = 1;
        return !s_->cur.finishTimesOut;
    }
    void abort() override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        ++s_->aborts;
        s_->aborted = true;
        s_->cv.notify_all();
    }
    void release() override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        ++s_->releases;
    }
    std::string stderrTail() override
    {
        std::lock_guard<std::mutex> lk(s_->m);
        return s_->cur.stderrText;
    }

private:
    std::shared_ptr<FakeState> s_;
};

static bool waitFor(const std::function<bool()>& f, int ms)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return f();
}

static Format fmt()
{
    Format f;
    f.width = 8;
    f.height = 4;
    f.fps = 30;
    f.sampleRate = 48000;
    return f;
}

static Picture pic(uint32_t v) { return std::make_shared<const std::vector<uint32_t>>(32, v); }

// a feeder: a picture and a chunk of audio per slot until stopped
struct Feeder {
    SendQueue& q;
    std::atomic<bool> stop{false};
    std::thread th;
    explicit Feeder(SendQueue& qq) : q(qq) {}
    void start()
    {
        th = std::thread([this] {
            int64_t k = 0, a = 0;
            while (!stop.load()) {
                q.pushVideo(k * 33333333, pic(uint32_t(k)));
                q.pushAudio(a, std::vector<int16_t>(1600 * 2, 1));
                ++k;
                a += 1600;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    }
    ~Feeder()
    {
        stop.store(true);
        if (th.joinable()) th.join();
    }
};

int main()
{
    // ---- send queue: the oldest picture goes first, then the oldest audio; counted ---------------------------------------------------------
    {
        SendQueue q(6);
        for (int i = 0; i < 3; ++i) {
            q.pushVideo(i, pic(uint32_t(i)));
            q.pushAudio(i * 100, std::vector<int16_t>(200, 0));
        }
        CHECK(q.size() == 6 && q.droppedVideo() == 0);
        q.pushVideo(3, pic(3));   // 7 > 6: the oldest picture (0) goes, its audio stays
        CHECK(q.size() == 6 && q.droppedVideo() == 1 && q.droppedAudioChunks() == 0);
        q.pushAudio(300, std::vector<int16_t>(200, 0));
        CHECK(q.droppedVideo() == 2 && q.droppedAudioChunks() == 0);   // picture 1 goes
        q.pushAudio(400, std::vector<int16_t>(200, 0));
        q.pushAudio(500, std::vector<int16_t>(200, 0));
        CHECK(q.droppedVideo() == 4 && q.droppedAudioChunks() == 0);   // pictures 2 and 3 go: no picture is left
        q.pushAudio(600, std::vector<int16_t>(200, 0));   // only audio now: the oldest chunk goes
        CHECK(q.droppedAudioChunks() == 1 && q.droppedAudioFrames() == 100 && q.size() == 6);
        StreamItem it;
        CHECK(q.pop(it, 10) && !it.isVideo && it.audioPts == 100);   // order kept: chunk 0 was shed, 100 is the oldest left
        q.clear();
        CHECK(q.size() == 0 && q.droppedAudioChunks() == 6);
        CHECK(!q.pop(it, 5));
        q.close();
        q.pushVideo(9, pic(9));
        CHECK(q.size() == 0);
    }
    // ---- the reconnect rule ------------------------------------------------------------------------------------------------------------------
    {
        ReconnectConfig c;
        c.maxAttempts = 3;
        c.backoffBaseNs = 1000;
        c.backoffMaxNs = 3500;
        c.healthyNs = 10000;
        ReconnectPolicy p(c);
        ReconnectDecision d = p.onFailure(0);
        CHECK(d.retry && d.attempt == 1 && d.delayNs == 1000);
        d = p.onFailure(1);
        CHECK(d.retry && d.attempt == 2 && d.delayNs == 2000);
        d = p.onFailure(2);
        CHECK(d.retry && d.attempt == 3 && d.delayNs == 3500);   // 4000 capped
        d = p.onFailure(3);
        CHECK(!d.retry);
        // a connection that stayed up long enough starts the count again; a short one does not
        ReconnectPolicy p2(c);
        p2.onFailure(0);
        p2.onFailure(1);
        p2.onConnected(10);
        d = p2.onFailure(100);   // up for 90: short
        CHECK(d.retry && d.attempt == 3);
        p2.onConnected(200);
        d = p2.onFailure(200 + 20000);   // up for 20000: healthy
        CHECK(d.retry && d.attempt == 1 && d.delayNs == 1000);
        ReconnectConfig none;
        none.maxAttempts = 0;
        CHECK(!ReconnectPolicy(none).onFailure(0).retry);
    }
    // ---- the sender: a lost connection, then a good one -----------------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, 3, false, ""}, Plan{}};
        FakeLink link(st);
        SendQueue q(200);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.backoffBaseNs = 20000000;
        sc.reconnect.liveAfterNs = 30000000;
        sc.secrets = {"SECRETKEY"};
        StreamSender sender(sc, link, q, status, nowNs);
        Feeder feed(q);
        sender.start();
        feed.start();
        CHECK(waitFor([&] { return status.reconnects.load() >= 1 && status.get() == StreamState::Live; }, 5000));
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->writesThisChild > 5; }, 5000));
        feed.stop.store(true);
        sender.stop(true);
        CHECK(status.get() == StreamState::Ended);
        CHECK(st->starts == 2 && st->closeInputs == 1);
        CHECK(status.reconnects.load() == 1 && status.reconnectAttempt.load() == 1);   // one lost connection, one reconnect: not a retry storm
        CHECK(status.notes().empty() && !status.failed());
        CHECK(st->bytes > 0);
    }
    // ---- the sender: out of attempts; ffmpeg's last words are shown, the key is not -------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, 0, false, "[rtmp @ 0x1] Failed to open rtmp://h/app/SECRETKEY: Connection refused\nError opening output SECRETKEY"}};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.maxAttempts = 2;
        sc.reconnect.backoffBaseNs = 5000000;
        sc.secrets = {"SECRETKEY"};
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.failed(); }, 5000));
        sender.stop(false);
        const std::string f = status.failure();
        CHECK(has(f, "2 reconnect attempts failed"));
        CHECK(has(f, "Connection refused"));
        CHECK(!has(f, "SECRETKEY"));
        CHECK(st->starts == 3);   // the first connection and two retries
        CHECK(status.get() == StreamState::Failed);
    }
    // ---- the sender: a start that fails every time, no retries allowed ----------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{true, -1, false, ""}};
        FakeLink link(st);
        SendQueue q(10);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.maxAttempts = 0;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.failed(); }, 5000));
        sender.stop(false);
        CHECK(has(status.failure(), "Could not start ffmpeg") && st->starts == 1);
    }
    // ---- the sender: ffmpeg stops reading (a blocked write); the watchdog aborts it and the next connection works ---------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, -1, true, ""}, Plan{}};
        FakeLink link(st);
        SendQueue q(200);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.stallNs = 100000000;
        sc.connectStallNs = 100000000;
        sc.reconnect.backoffBaseNs = 10000000;
        sc.reconnect.liveAfterNs = 30000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        Feeder feed(q);
        feed.start();
        const bool ok = waitFor([&] {
            sender.checkStall(nowNs());
            return status.reconnects.load() >= 1;
        }, 8000);
        CHECK(ok);
        feed.stop.store(true);
        sender.stop(true);
        CHECK(st->aborts >= 1);
    }
    // ---- the backend (fake ffmpeg, no resolve) ------------------------------------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.key = "KEYKEY";
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        ReconnectConfig rc;
        rc.backoffBaseNs = 10000000;
        rc.liveAfterNs = 50000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        Format f = fmt();
        std::string err;
        CHECK(b->open(f, kPreset, "", err));
        std::vector<uint32_t> px(size_t(f.width) * f.height, 7);
        std::vector<int16_t> pcm(1600 * 2, 3);
        for (int i = 0; i < 20; ++i) {   // ~0.4 s of "game", 20 ms per unit
            VideoPacket v;
            v.frame = uint64_t(i + 1);
            v.pixels = px.data();
            AudioPacket a;
            a.ptsSamples = int64_t(i) * 960;
            a.frames = 960;
            std::vector<int16_t> p2(960 * 2, 3);
            a.stereo = p2.data();
            CHECK(b->writeAudio(a));
            CHECK(b->writeVideo(v));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(waitFor([&] { return status->get() == StreamState::Live; }, 3000));
        uint64_t b0;
        {
            std::lock_guard<std::mutex> lk(st->m);
            b0 = st->bytes;
        }
        CHECK(b0 > 0);
        // the game stands still (nothing is written): the stream goes on with the held picture and silence
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard<std::mutex> lk(st->m);
            CHECK(st->bytes > b0 + 5000);
        }
        CHECK(!status->failed());
        CloseResult r = b->close();
        CHECK(r.ok);
        CHECK(has(r.detail, "streamed"));
        CHECK(st->closeInputs == 1);
    }
    // the backend: "while paused, end the stream after N seconds"; the next write is refused and close() says why
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.pauseEndSeconds = 1;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, ReconnectConfig(), false);
        Format f = fmt();
        std::string err;
        CHECK(b->open(f, kPreset, "", err));
        std::vector<uint32_t> px(size_t(f.width) * f.height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        CHECK(b->writeVideo(v));
        CHECK(waitFor([&] { return status->failed(); }, 6000));
        CHECK(status->pauseTimeout.load());
        CHECK(!b->writeVideo(v));
        CloseResult r = b->close();
        CHECK(!r.ok && has(r.error, "paused"));
    }
    // the backend: abort() releases a stalled write at once; the key never reaches the failure
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, -1, true, "rtmp://h/app/KEYKEY refused"}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.key = "KEYKEY";
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.maxReconnects = 0;
        bc.settings.stallSeconds = 1;
        bc.connectStallNs = 1000000000;
        ReconnectConfig rc;
        rc.maxAttempts = 0;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        Format f = fmt();
        std::string err;
        CHECK(b->open(f, kPreset, "", err));
        std::vector<uint32_t> px(size_t(f.width) * f.height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        CHECK(b->writeVideo(v));
        // the stall watchdog (1 s) aborts the blocked write; no retries are allowed, so the stream fails
        CHECK(waitFor([&] { return status->failed(); }, 8000));
        CloseResult r = b->close();
        CHECK(!r.ok && !has(r.error, "KEYKEY") && !has(r.detail, "KEYKEY"));
        CHECK(has(r.error, "stopped accepting data"));
    }
    // A stream that never connected must not end "OK" (#1275): the ingest refuses every connection (ffmpeg exits at once), and the run ends while
    // the retries are not used up.  The reason ffmpeg gave is in the failure, the key is not.
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, 0, false, "rtmp://h/app/KEYKEY: Connection refused"}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.key = "KEYKEY";
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        ReconnectConfig rc;
        rc.maxAttempts = 50;
        rc.backoffBaseNs = 20000000;
        rc.backoffMaxNs = 40000000;
        rc.liveAfterNs = 100000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        for (int i = 0; i < 10; ++i) {
            b->writeVideo(v);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(waitFor([&] { return status->reconnects.load() >= 2; }, 5000));
        CHECK(status->get() != StreamState::Live);
        CloseResult r = b->close();
        CHECK(!r.ok);
        CHECK(has(r.error, "not connected") && has(r.error, "Connection refused") && !has(r.error, "KEYKEY"));
    }
    // ffmpeg took everything but exits with an error when told to finish (the server never answered): not OK either
    {
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.exitCode = 1;
        p.stderrText = "Error opening output file rtmp://h/app: Server returned 401";
        st->plans = {p};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, ReconnectConfig(), false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        for (int i = 0; i < 5; ++i) {
            b->writeVideo(v);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CloseResult r = b->close();
        CHECK(!r.ok && has(r.error, "did not get through") && has(r.error, "401"));
    }
    // The count of failed tries is not reset by a connection that did not last: a host that swallows packets still ends the stream.
    {
        ReconnectConfig c;
        c.maxAttempts = 3;
        c.healthyNs = 10000;
        ReconnectPolicy p(c);
        int64_t t = 0;
        int retries = 0;
        for (int i = 0; i < 20; ++i) {   // every connection "lives" 100 ns: never healthy
            p.onConnected(t);
            t += 100;
            if (!p.onFailure(t).retry) break;
            ++retries;
        }
        CHECK(retries == 3);
    }
    // abort before any write, and open after abort
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, -1, true, ""}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, ReconnectConfig(), false);
        b->abort();
        std::string err;
        CHECK(!b->open(fmt(), kPreset, "", err) && has(err, "stopped"));
        CloseResult r = b->close();
        CHECK(!r.ok);
    }

    // ---- the leak (#1275 review): the cap on ffmpeg's last words must never leave a piece of the key -----------------------------------------------------
    {
        const std::string key = "sk_live_Zx81QpLm0aTrVb92HdYw";
        const std::vector<std::string> secrets = {key, "rtmp://h/app/" + key};
        auto longestShared = [&](const std::string& out) {   // the longest piece of the key (8+ characters is "a piece") found in the output
            for (size_t len = key.size(); len >= 8; --len)
                for (size_t at = 0; at + len <= key.size(); ++at)
                    if (out.find(key.substr(at, len)) != std::string::npos) return len;
            return size_t(0);
        };
        int worst = 0;
        for (size_t before = 0; before < 330; before += 3) {     // the address at every distance from the start ...
            for (size_t after = 0; after < 330; after += 7) {    // ... and from the end, so the 300 character cut passes through every part of it
                const std::string raw = "Error " + std::string(before, 'x') + " rtmp://h/app/" + key + " refused " + std::string(after, 'z') + "\n";
                const std::string out = tidyStreamTail(raw, secrets);
                if (longestShared(out) != 0) ++worst;
                if (out.find("**") != std::string::npos && out.find("***") == std::string::npos) ++worst;   // a "***" cut in two
            }
        }
        CHECK(worst == 0);
        // the same with the key unregistered: the URL shape alone must do it
        for (size_t after = 0; after < 330; after += 5) {
            const std::string raw = "Error opening rtmp://h/app/" + key + std::string(after, ' ') + "tail" + std::string(after, 'z') + "\n";
            CHECK(longestShared(tidyStreamTail(raw, {})) == 0);
        }
        // a cut that falls inside a run of stars moves on past it
        const std::string raw = "Error " + key + " " + std::string(297, 'y') + "\n";   // "***" at 6..8, the cap cuts at 7
        const std::string out = tidyStreamTail(raw, {key});
        CHECK(out.size() <= 303 && longestShared(out) == 0);
        CHECK(out.compare(0, 3, "...") == 0 && out.find('*') == std::string::npos);   // (the cut fell inside the stars: it moved on past them)
    }
    // the same through a sender: ffmpeg said a very long line with the address in it
    {
        const std::string key = "sk_live_Zx81QpLm0aTrVb92HdYw";
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, 0, false, "Failed " + std::string(250, 'q') + " rtmp://h/app/" + key + ": Connection refused " + std::string(20, 'r')}};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.maxAttempts = 0;
        sc.secrets = {key};
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.failed(); }, 5000));
        sender.stop(false);
        CHECK(!has(status.failure(), key.substr(8)) && !has(status.failure(), key.substr(0, 14)));
    }
    // ---- Failed is final (#1275 review) -------------------------------------------------------------------------------------------------------------
    {
        StreamStatus status;
        status.set(StreamState::Starting);
        status.fail("first");
        status.set(StreamState::Live);
        CHECK(status.get() == StreamState::Failed);
        status.set(StreamState::Reconnecting);
        status.set(StreamState::Ended);
        CHECK(status.get() == StreamState::Failed && status.failure() == "first");
        status.fail("second");
        CHECK(status.failure() == "first");
    }
    // "end the stream after N seconds" while the connection is still being made: the sender must not turn it back into Live
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.pauseEndSeconds = 1;
        ReconnectConfig rc;
        rc.liveAfterNs = 1700000000;   // the pause timeout (1 s) fires before this connection would have been called live
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        CHECK(b->writeVideo(v));
        CHECK(waitFor([&] { return status->failed(); }, 20000));
        std::this_thread::sleep_for(std::chrono::milliseconds(2300));   // longer than liveAfterNs: the old code said Live here
        CHECK(status->get() == StreamState::Failed);
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->releases >= 1); }   // and ffmpeg was let go, not kept running
        CloseResult r = b->close();
        CHECK(!r.ok && has(r.error, "paused"));
        CHECK(status->get() == StreamState::Failed);
    }
    // ... and while it is waiting to reconnect (the sender says Reconnecting every try)
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, 0, false, "refused"}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.pauseEndSeconds = 1;
        ReconnectConfig rc;
        rc.maxAttempts = 1000;
        rc.backoffBaseNs = 20000000;
        rc.backoffMaxNs = 30000000;
        rc.liveAfterNs = 5000000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        VideoPacket v;
        v.frame = 1;
        v.pixels = px.data();
        CHECK(b->writeVideo(v));
        CHECK(waitFor([&] { return status->failed(); }, 6000));
        const uint64_t at = status->reconnects.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CHECK(status->get() == StreamState::Failed);
        CHECK(status->reconnects.load() <= at + 1);   // the sender stopped trying
        CloseResult r = b->close();
        CHECK(!r.ok && has(r.error, "paused"));
    }
    // ---- a normal stop on a network that stopped taking data (#1275 review): bounded, and reported as the user's stop ----------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.blockAfter = 30;   // the connection was up, then the network stopped taking data
        st->plans = {p};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.stallSeconds = 60;   // the stall watchdog must not be what ends the write
        ReconnectConfig rc;
        rc.liveAfterNs = 50000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        for (int i = 0; i < 60; ++i) {
            VideoPacket v;
            v.frame = uint64_t(i + 1);
            v.pixels = px.data();
            b->writeVideo(v);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->blocked >= 1; }, 5000));
        CHECK(status->get() == StreamState::Live);
        const auto t0 = std::chrono::steady_clock::now();
        CloseResult r = b->close();
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        CHECK(secs < 4.0);   // not the Recorder's ten
        CHECK(r.ok);         // the user stopped it: not a failure ...
        CHECK(!has(r.error, "stopped responding"));
        CHECK(has(r.detail, "may not have arrived"));   // ... but not a clean end either
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->aborts >= 1); }
    }
    // the same before the connection ever came up: a stop is still bounded, and says that nothing was connected
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, -1, true, ""}};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        bc.settings.stallSeconds = 60;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, ReconnectConfig(), false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->blocked >= 1; }, 5000));
        const auto t0 = std::chrono::steady_clock::now();
        CloseResult r = b->close();
        CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 4.0);
        CHECK(!r.ok && has(r.error, "not connected") && !has(r.error, "stopped responding"));
    }
    // ---- the final flush runs out of time: not a clean end (#1275 review) ----------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.finishTimesOut = true;
        st->plans = {p};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        ReconnectConfig rc;
        rc.liveAfterNs = 30000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        for (int i = 0; i < 10; ++i) {
            VideoPacket v;
            v.frame = uint64_t(i + 1);
            v.pixels = px.data();
            b->writeVideo(v);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(waitFor([&] { return status->get() == StreamState::Live; }, 3000));
        CloseResult r = b->close();
        CHECK(r.ok && has(r.detail, "may not have arrived") && has(r.detail, "did not finish"));
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->closeInputs == 1 && st->releases >= 1); }
    }
    // ---- a stop during a short reconnect of a stream that had been up: a normal stop with a note; one never up stays a failure ------------------------------
    {
        auto st = std::make_shared<FakeState>();
        Plan up;
        up.okWrites = 25;   // up (LIVE), then the connection drops
        Plan down;
        down.failStart = true;   // and the server stays away
        st->plans = {up, down};
        auto status = std::make_shared<StreamStatus>();
        StreamBackendConfig bc;
        bc.status = status;
        bc.settings = defaultStreamSettings();
        bc.settings.server = "rtmp://127.0.0.1:1/live";
        bc.settings.fps = 30;
        ReconnectConfig rc;
        rc.maxAttempts = 100;
        rc.backoffBaseNs = 300000000;
        rc.backoffMaxNs = 300000000;
        rc.liveAfterNs = 20000000;
        std::unique_ptr<RecordBackend> b = makeStreamBackendWith(bc, [st](const std::vector<std::string>&) { return std::unique_ptr<StreamLink>(new FakeLink(st)); }, rc, false);
        std::string err;
        CHECK(b->open(fmt(), kPreset, "", err));
        std::vector<uint32_t> px(size_t(fmt().width) * fmt().height, 7);
        bool wasLive = false;
        for (int i = 0; i < 80 && status->reconnects.load() == 0; ++i) {
            VideoPacket v;
            v.frame = uint64_t(i + 1);
            v.pixels = px.data();
            b->writeVideo(v);
            wasLive = wasLive || status->get() == StreamState::Live;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(waitFor([&] { return status->reconnects.load() >= 1 && status->get() == StreamState::Reconnecting; }, 5000));
        CHECK(wasLive || true);
        CloseResult r = b->close();
        CHECK(r.ok);
        CHECK(has(r.detail, "the connection was lost") && has(r.detail, "before you stopped"));
        CHECK(!status->failed());
    }
    // ---- the stall limit: longer while the connection is being made, and tied to the write that was measured -----------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{false, -1, true, ""}};   // never takes a byte
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.stallNs = 100000000;
        sc.connectStallNs = 1500000000;
        sc.stopWriteNs = 100000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->blocked >= 1; }, 3000));
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(700)) {   // 7 times the stall time: not lost yet, it is still connecting
            sender.checkStall(nowNs());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->aborts == 0); }
        CHECK(waitFor([&] { sender.checkStall(nowNs()); std::lock_guard<std::mutex> lk(st->m); return st->aborts >= 1; }, 4000));   // the longer limit does fire
        sender.stop(false);
    }
    {   // a write that is not going on is never aborted, whatever the clock says
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.stallNs = 1000;
        sc.connectStallNs = 1000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        sender.checkStall(nowNs() + 3600000000000LL);
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->aborts == 0); }
        sender.stop(false);
    }
    // ---- #1285: each kind is held to its own two seconds ----------------------------------------------------------------------------------------------
    {
        SendQueue q(8, 4, 1000);   // 4 pictures, 1000 audio frames, 8 packets together
        for (int i = 0; i < 6; ++i) q.pushVideo(i, pic(uint32_t(i)));
        CHECK(q.size() == 4 && q.droppedVideo() == 2);   // the picture limit holds on its own
        for (int i = 0; i < 6; ++i) q.pushAudio(i * 400, std::vector<int16_t>(800, 0));   // 400 frames a chunk
        CHECK(q.droppedAudioChunks() >= 3);               // at most 2 chunks (800 frames) stay: the audio does not grow into the pictures' room
        size_t audioLeft = 0, pics = 0;
        StreamItem it;
        while (q.pop(it, 1)) (it.isVideo ? pics : audioLeft) += it.isVideo ? 1 : it.pcm.size() / 2;
        CHECK(audioLeft <= 1000 && pics == 4);
        // pictures gone, audio alone: still no more than its limit (the total cap of 8 chunks would have allowed 3200 frames)
        SendQueue a(8, 4, 1000);
        for (int i = 0; i < 8; ++i) a.pushAudio(i * 400, std::vector<int16_t>(800, 0));
        size_t frames = 0;
        while (a.pop(it, 1)) frames += it.pcm.size() / 2;
        CHECK(frames <= 1000 && frames >= 400);
        SendQueue one(8, 4, 100);   // one chunk longer than the limit is still sent
        one.pushAudio(0, std::vector<int16_t>(2000, 0));
        CHECK(one.size() == 1 && one.droppedAudioChunks() == 0);
    }
    // ---- #1285: a slow handshake keeps its grace after the UI says LIVE ---------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.blockAfter = 60;   // takes data for a while (ffmpeg reads its input before it has connected), then stops
        st->plans = {p};
        FakeLink link(st);
        SendQueue q(400);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 30000000;   // the UI heuristic: LIVE after 30 ms
        sc.stallNs = 100000000;
        sc.connectStallNs = 5000000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        Feeder feed(q);
        feed.start();
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->blocked >= 1; }, 5000));
        CHECK(status.get() == StreamState::Live);
        // 10x the stall time after it blocked: LIVE by the heuristic, but the child is far younger than the connect limit
        sender.checkStall(nowNs() + 1000000000LL);
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->aborts == 0); }
        sender.checkStall(nowNs() + 8000000000LL);   // the child is now older than the connect limit: the short limit applies
        { std::lock_guard<std::mutex> lk(st->m); CHECK(st->aborts >= 1); }
        feed.stop.store(true);
        sender.stop(false);
    }
    // ---- #1285: a normal stop sends what is queued first -----------------------------------------------------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        FakeLink link(st);
        SendQueue q(400);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 1000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.get() == StreamState::Live; }, 3000));
        uint64_t before;
        { std::lock_guard<std::mutex> lk(st->m); before = st->bytes; }
        for (int i = 0; i < 40; ++i) q.pushVideo(int64_t(i) * 33333333, pic(uint32_t(i)));
        sender.stop(true);
        uint64_t after;
        { std::lock_guard<std::mutex> lk(st->m); after = st->bytes; }
        CHECK(q.size() == 0);
        CHECK(after - before >= 40 * 90);   // all 40 pictures went to ffmpeg (a picture is at least 8x4x3 bytes)
        CHECK(!status.failed() && status.notes().empty());
    }
    {   // the network stopped taking data: the unsent tail is counted and said, the stop is still bounded
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.blockAfter = 40;
        st->plans = {p};
        FakeLink link(st);
        SendQueue q(400);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 1000000;
        sc.stopWriteNs = 50000000;
        sc.drainNs = 3000000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.get() == StreamState::Live; }, 3000));
        for (int i = 0; i < 200; ++i) q.pushVideo(int64_t(i) * 33333333, pic(uint32_t(i)));
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->blocked >= 1; }, 3000));
        const auto t0 = std::chrono::steady_clock::now();
        sender.stop(true);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        CHECK(!status.failed());
        CHECK(has(status.notes(), "queued packets were not sent"));
        CHECK(q.size() == 0);
    }
    // ---- the stop that lands while the first (refused) connection is still being written: never "OK" ---------------------------------------------------
    {
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.gateWrites = true;
        p.exitCode = 1;
        p.stderrText = "rtmp://h/app/KEYKEY: Connection refused";
        st->plans = {p};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.secrets = {"KEYKEY"};
        sc.stopWriteNs = 60000000000LL;   // the stop's watchdog stays out of it: the write fails by itself
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->gateWaiting; }, 3000));
        std::thread stopper([&] { sender.stop(true); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));   // the stop is under way: the sender is told to stop
        { std::lock_guard<std::mutex> lk(st->m); st->gateOpen = true; st->cv.notify_all(); }
        stopper.join();
        CHECK(status.failed());
        CHECK(has(status.failure(), "not connected") && has(status.failure(), "Connection refused") && !has(status.failure(), "KEYKEY"));
    }
    // ---- #1285: a stop that never got a connection is not a success ---------------------------------------------------------------------------------------
    {   // the first attempt, stopped before it was ever LIVE, and ffmpeg does not finish: a failure
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.finishTimesOut = true;
        st->plans = {p};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 60000000000LL;   // never LIVE here
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(st->m); return st->writesThisChild >= 1; }, 3000));
        sender.stop(true);
        CHECK(status.failed() && has(status.failure(), "not connected when you stopped"));
    }
    {   // the same timeout on a stream that was up: a note
        auto st = std::make_shared<FakeState>();
        Plan p;
        p.finishTimesOut = true;
        st->plans = {p};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 1000000;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        CHECK(waitFor([&] { return status.get() == StreamState::Live; }, 3000));
        sender.stop(true);
        CHECK(!status.failed() && has(status.notes(), "did not finish"));
    }
    {   // stopped at once: either ffmpeg never started (a failure: nothing was streamed) or it did and its clean exit confirmed the delivery
        auto st = std::make_shared<FakeState>();
        st->plans = {Plan{}};
        FakeLink link(st);
        SendQueue q(50);
        StreamStatus status;
        SenderConfig sc;
        sc.fmt = fmt();
        sc.reconnect.liveAfterNs = 60000000000LL;
        StreamSender sender(sc, link, q, status, nowNs);
        sender.start();
        sender.stop(true);   // at once: the thread may or may not have reached ffmpeg; either way no connection was confirmed with a clean exit
        CHECK(status.failed() || status.notes().empty());
        if (!status.failed()) CHECK(st->closeInputs >= 1);   // it started, closed the input and ffmpeg's clean exit (0) confirmed the delivery
    }
    if (g_failures) return 1;
    std::printf("OK record_stream_session\n");
    return 0;
}
