#include "record/backend_stream.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "record/ffmpeg_args.h"
#include "record/proc.h"
#include "record/stream_args.h"
#include "record/stream_pacer.h"
#include "record/stream_queue.h"
#include "record/stream_redact.h"

namespace vj::rec {
namespace {

int64_t steadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- the real ffmpeg ---------------------------------------------------------------------------------------------------------------
// A Child is spawned once, so each connection gets a new one.  The sender thread alone creates and destroys them; abort() takes the same
// mutex, so it never reaches a Child that is being destroyed (proc.h: abort() must not race ~Child).
class ChildLink : public StreamLink {
public:
    explicit ChildLink(std::vector<std::string> argv) : argv_(std::move(argv)) {}
    bool start(std::string& err) override
    {
        std::lock_guard<std::mutex> lk(mu_);
        child_.reset(new Child());
        if (!child_->spawn(argv_, err)) {
            child_.reset();
            return false;
        }
        return true;
    }
    bool write(const void* d, size_t n) override
    {
        Child* c = child_.get();   // only the sender thread replaces it
        return c && c->write(d, n);
    }
    bool exited(int& code) override
    {
        Child* c = child_.get();
        return !c || c->wait(0, code);
    }
    void closeInput() override
    {
        if (child_) child_->closeInput();
    }
    bool finish(int timeoutMs, int& code) override
    {
        Child* c = child_.get();
        return !c || c->wait(timeoutMs, code);
    }
    void abort() override
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (child_) child_->abort();
    }
    void release() override
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (child_) {
            child_->kill();
            last_ = child_->stderrTail(12);
            child_.reset();
        }
    }
    std::string stderrTail() override
    {
        if (child_) return child_->stderrTail(12);
        return last_;
    }

private:
    std::vector<std::string> argv_;
    std::mutex mu_;
    std::unique_ptr<Child> child_;
    std::string last_;
};

class StreamBackend : public RecordBackend {
public:
    StreamBackend(const StreamBackendConfig& c, StreamLinkFactory f, const ReconnectConfig& rc, bool resolve)
        : cfg_(c), factory_(std::move(f)), rc_(rc), resolve_(resolve), st_(c.status)
    {
    }
    ~StreamBackend() override
    {
        stopClock();
        if (sender_) sender_->stop(false);
    }

    const char* id() const override { return "stream"; }

    bool open(const Format& f, const Preset&, const std::string&, std::string& err) override
    {
        const StreamSettings& s = cfg_.settings;
        StreamTarget target;
        if (!composeStreamTarget(s.server, cfg_.key, target, err)) return fail(err, err);
        secrets_ = streamSecrets(cfg_.key, target);
        std::string encoder = s.encoder, audio = "aac";
        if (resolve_) {
            const std::string problem = streamProtoUnavailable(target.proto, cfg_.info.outputProtocols, cfg_.info.muxers);
            if (!problem.empty()) return fail(err, problem);
            encoder = resolveEncoder(s.encoder, cfg_.info);
            if (encoder.empty()) return fail(err, "No usable encoder for " + s.encoder);
            const std::string p = streamEncoderProblem(target.proto, encoder);
            if (!p.empty()) return fail(err, p);
            audio = streamAudioEncoder(target.proto, cfg_.info.encoders);
            if (audio.empty()) return fail(err, "This ffmpeg has no " + std::string(target.proto == StreamProto::Whip ? "Opus" : "AAC") + " audio encoder.");
        }
        Format sf = f;
        sf.fps = s.fps;
        std::vector<std::string> argv;
        argv.push_back(cfg_.info.path);
        for (std::string& a : buildStreamArgs(s, sf, encoder, audio, target, cfg_.info.vaapiNodeFor(encoder), cfg_.info.constantBitRate.count(encoder) != 0)) argv.push_back(std::move(a));
        if (cfg_.printArgs) {
            std::fprintf(stderr, "stream: %s\n", redactArgv(argv, secrets_).c_str());
            std::fflush(stderr);
        }

        PacerConfig pc;
        pc.fps = s.fps;
        pc.sampleRate = f.sampleRate ? f.sampleRate : 48000;
        pixels_ = size_t(f.width) * f.height;

        SenderConfig sc;
        sc.fmt = sf;
        sc.reconnect = rc_;
        sc.stallNs = int64_t(s.stallSeconds) * 1000000000LL;
        sc.secrets = secrets_;
        if (cfg_.connectStallNs > 0) sc.connectStallNs = cfg_.connectStallNs;

        std::lock_guard<std::mutex> lk(partsMu_);
        if (aborted_.load()) return fail(err, "The stream was stopped before it started");
        pacer_.reset(new StreamPacer(pc));
        queue_.reset(new SendQueue(size_t(4) * size_t(s.fps), size_t(2) * size_t(s.fps), size_t(2) * size_t(pc.sampleRate), size_t(96) << 20));   // two seconds of pictures and two of audio, and 96 MiB of pictures (the pacer holds 64 MiB more: 160 MiB in all, see PacerConfig)
        link_ = factory_(argv);
        sender_.reset(new StreamSender(sc, *link_, *queue_, *st_, steadyNs));
        sender_->start();
        clock_ = std::thread([this] { clockMain(); });
        opened_ = true;
        return true;
    }

    bool writeVideo(const VideoPacket& v) override
    {
        if (!opened_ || aborted_.load() || st_->failed()) return false;
        std::lock_guard<std::mutex> lk(pacerMu_);
        pacer_->pushVideo(steadyNs(), v.pixels, pixels_);
        return true;
    }

    bool writeAudio(const AudioPacket& a) override
    {
        if (!opened_ || aborted_.load() || st_->failed()) return false;
        std::lock_guard<std::mutex> lk(pacerMu_);
        pacer_->pushAudio(steadyNs(), a.stereo, a.frames);
        return true;
    }

    CloseResult close() override
    {
        CloseResult r;
        stopClock();
        if (sender_) sender_->stop(!aborted_.load() && !st_->failed());
        publish();
        if (!opened_ && !st_->failed()) {
            r.ok = false;
            r.error = openError_.empty() ? "The stream was never started" : openError_;
            return r;
        }
        char buf[200];
        const long long secs = (long long)(st_->streamNs.load() / 1000000000LL);
        std::snprintf(buf, sizeof buf, "streamed %lld s  reconnects=%llu dropped=%llu held=%llu", secs,
                      (unsigned long long)st_->reconnects.load(), (unsigned long long)st_->dropped(), (unsigned long long)st_->heldSlots.load());
        r.detail = buf;
        const std::string notes = st_->notes();
        if (!notes.empty() && !st_->failed()) r.detail += "  (" + notes + ")";
        if (st_->failed()) {
            r.ok = false;
            r.error = st_->failure();
        } else if (aborted_.load()) {
            r.ok = false;
            r.error = "The stream was stopped because the encoder stopped responding";
        }
        return r;
    }

    void abort() override
    {
        aborted_.store(true);
        std::lock_guard<std::mutex> lk(partsMu_);
        if (sender_) sender_->abort();
        stopCv_.notify_all();
    }

private:
    bool fail(std::string& err, const std::string& text)
    {
        err = redactSecrets(text, secrets_);
        openError_ = err;
        st_->fail(err);
        return false;
    }

    // Copies the pacer's and the queue's counters out for the UI.
    void publish()
    {
        if (!queue_) return;
        st_->droppedPictures.store(queue_->droppedVideo());
        st_->droppedAudioChunks.store(queue_->droppedAudioChunks());
        st_->droppedAudioFrames.store(queue_->droppedAudioFrames());
        std::lock_guard<std::mutex> lk(pacerMu_);
        const PacerStats& ps = pacer_->stats();
        st_->heldSlots.store(ps.heldSlots);
        st_->silentSlots.store(ps.silentSlots);
        st_->decimatedPictures.store(ps.pictureDrops);
        st_->streamNs.store(pacer_->streamNs());
    }

    struct Sink : PacerSink {
        SendQueue* q;
        void video(int64_t ns, const Picture& p, bool) override { q->pushVideo(ns, p); }
        void audio(int64_t pts, std::vector<int16_t>&& pcm, bool) override { q->pushAudio(pts, std::move(pcm)); }
    };

    void clockMain()
    {
        Sink sink;
        sink.q = queue_.get();
        const int64_t pauseNs = int64_t(cfg_.settings.pauseEndSeconds) * 1000000000LL;
        int64_t lastPublish = 0;
        while (!stopClock_.load()) {
            const int64_t now = steadyNs();
            bool idleLong = false, restart = false;
            {
                std::lock_guard<std::mutex> lk(pacerMu_);
                pacer_->tick(now, sink);
                restart = pacer_->takeDiscontinuity();
                idleLong = pauseNs > 0 && pacer_->started() && pacer_->idleNs(now) > pauseNs;
            }
            sender_->checkStall(now);
            if (restart) sender_->requestReconnect("The computer was paused for a while (asleep, or the program was stopped), so the stream was restarted.");
            if (now - lastPublish > 200000000) {
                lastPublish = now;
                publish();
            }
            if (idleLong && !st_->failed()) {
                st_->pauseTimeout.store(true);
                st_->fail("The stream ended: nothing was sent for " + std::to_string(cfg_.settings.pauseEndSeconds) + " seconds (the game or the recording was paused).");
            }
            std::unique_lock<std::mutex> lk(stopMu_);
            stopCv_.wait_for(lk, std::chrono::milliseconds(2), [&] { return stopClock_.load(); });
        }
    }

    void stopClock()
    {
        stopClock_.store(true);
        stopCv_.notify_all();
        if (clock_.joinable()) clock_.join();
    }

    StreamBackendConfig cfg_;
    StreamLinkFactory factory_;
    ReconnectConfig rc_;
    bool resolve_;
    std::shared_ptr<StreamStatus> st_;
    std::vector<std::string> secrets_;
    std::string openError_;
    size_t pixels_ = 0;

    std::mutex partsMu_;   // creation of the parts against abort()
    std::mutex pacerMu_;
    std::unique_ptr<StreamPacer> pacer_;
    std::unique_ptr<SendQueue> queue_;
    std::unique_ptr<StreamLink> link_;
    std::unique_ptr<StreamSender> sender_;
    std::thread clock_;
    std::mutex stopMu_;
    std::condition_variable stopCv_;
    std::atomic<bool> stopClock_{false}, aborted_{false};
    bool opened_ = false;
};

}  // namespace

std::unique_ptr<RecordBackend> makeStreamBackendWith(const StreamBackendConfig& c, StreamLinkFactory f, const ReconnectConfig& rc, bool resolve)
{
    return std::unique_ptr<RecordBackend>(new StreamBackend(c, std::move(f), rc, resolve));
}

std::unique_ptr<RecordBackend> makeStreamBackend(const StreamBackendConfig& c)
{
    ReconnectConfig rc;
    rc.maxAttempts = c.settings.maxReconnects;
    // A connection counts as a good one (the failure count starts again) only after it outlasted the stall time several times over; with the
    // default 30 s that is always so, and a longer stall setting moves it with it, so a host that swallows packets cannot reset the count at every try.
    rc.healthyNs = std::max<int64_t>(rc.healthyNs, int64_t(c.settings.stallSeconds) * 4 * 1000000000LL);
    return makeStreamBackendWith(
        c, [](const std::vector<std::string>& argv) { return std::unique_ptr<StreamLink>(new ChildLink(argv)); }, rc, true);
}

}  // namespace vj::rec
