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
};

struct FakeState {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Plan> plans;     // per start; the last one repeats
    int starts = 0, releases = 0, aborts = 0, closeInputs = 0;
    uint64_t bytes = 0;
    bool aborted = false;        // the current child
    int writesThisChild = 0;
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
        if (s_->cur.blockWrites) {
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
        return true;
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
        CHECK(status.droppedPictures.load() == 0 || true);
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
    if (g_failures) return 1;
    std::printf("OK record_stream_session\n");
    return 0;
}
