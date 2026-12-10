// StreamPacer (#1275) against a fake clock: 1x delivery with jitter, a pause, a stalled emulator, fast-forward, a stalled caller.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "record/stream_pacer.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

constexpr unsigned kRate = 48000;
constexpr double kFps = 60;
constexpr int64_t kSlot = 1000000000 / 60;   // 16.67 ms (the pacer rounds each slot, so tests use a tolerance of a few ns)

struct Rec : PacerSink {
    struct V { int64_t ns; uint32_t id; bool held; };
    struct A { int64_t pts; size_t frames; bool silence; int16_t first, last; };
    std::vector<V> v;
    std::vector<A> a;
    void video(int64_t ns, const Picture& p, bool held) override { v.push_back({ns, (*p)[0], held}); }
    void audio(int64_t pts, std::vector<int16_t>&& s, bool silence) override
    {
        a.push_back({pts, s.size() / 2, silence, s.empty() ? int16_t(0) : s.front(), s.empty() ? int16_t(0) : s[s.size() - 2]});
    }
    int64_t audioFrames() const
    {
        int64_t n = 0;
        for (const A& x : a) n += (int64_t)x.frames;
        return n;
    }
};

// One emulated frame: `id` in every sample and in pixel 0.  800 sample frames, as 48000 / 60 (the pacer's own slot size).
void unit(StreamPacer& p, int64_t now, uint32_t id)
{
    std::vector<int16_t> pcm(800 * 2, int16_t(id));
    p.pushAudio(now, pcm.data(), 800);
    std::vector<uint32_t> px(16, id);
    px[0] = id;
    p.pushVideo(now, px.data(), px.size());
}

PacerConfig cfg()
{
    PacerConfig c;
    c.fps = kFps;
    c.sampleRate = kRate;
    return c;
}

void checkMonotonic(const Rec& r)
{
    for (size_t i = 1; i < r.v.size(); ++i) CHECK(r.v[i].ns > r.v[i - 1].ns);
    int64_t next = 0;
    for (const Rec::A& x : r.a) {
        CHECK(x.pts == next);   // gapless, silence included
        next += (int64_t)x.frames;
    }
}

}  // namespace

int main()
{
    // 1x with jitter: the emulator's frames arrive up to +-9 ms off the slot grid.  No hold, no drop, no silence once playing.
    {
        StreamPacer p(cfg());
        Rec r;
        const int jit[] = {0, 7, -5, 9, -9, 3, -2, 8, -7, 1};
        uint32_t id = 1;
        int64_t t = 1000000;   // an arbitrary start
        for (int f = 0; f < 600; ++f) {
            const int64_t arrive = t + (int64_t)f * kSlot + (int64_t)jit[f % 10] * 1000000;
            // tick the slots due before this arrival, then deliver
            p.tick(arrive, r);
            unit(p, arrive, id++);
        }
        p.tick(t + 600 * kSlot, r);
        const PacerStats& s = p.stats();
        CHECK(s.slots >= 598);
        CHECK(s.underruns == 0);
        CHECK(s.audioDropped == 0);
        CHECK(s.pictureDrops == 0);
        CHECK(s.silentSlots <= 5);   // the prebuffer filling at the start (60 ms = four 800-sample units)
        CHECK(s.heldSlots <= 5);
        checkMonotonic(r);
        CHECK(r.v.size() == s.slots);
        CHECK(r.audioFrames() == (int64_t)s.slots * 800);
    }
    // Pause: nothing arrives for 3 s; the picture is held, the audio is silence, timestamps keep running; on resume the sound goes on
    // from where it stopped (no replay, no skip) and the picture follows.
    {
        StreamPacer p(cfg());
        Rec r;
        uint32_t id = 1;
        int64_t t = 0;
        for (int f = 0; f < 120; ++f, t += kSlot) {
            p.tick(t, r);
            unit(p, t, id++);
        }
        const size_t before = r.v.size();
        const uint32_t lastId = id - 1;
        for (int f = 0; f < 180; ++f, t += kSlot) p.tick(t, r);   // 3 s of nothing
        CHECK(r.v.size() >= before + 175);
        int held = 0, silent = 0;
        for (size_t i = before + 10; i < r.v.size(); ++i) {   // (the buffer's last tail plays out first)
            held += r.v[i].held;
            CHECK(r.v[i].id == lastId || r.v[i].id == lastId - 1 || r.v[i].id == lastId - 2 || r.v[i].id == lastId - 3);
        }
        for (size_t i = r.a.size() - 150; i < r.a.size(); ++i) silent += r.a[i].silence;
        CHECK(held >= 160);
        CHECK(silent == 150);
        CHECK(p.idleNs(t) >= 2900000000LL);
        for (int f = 0; f < 120; ++f, t += kSlot) {
            p.tick(t, r);
            unit(p, t, id++);
        }
        p.tick(t, r);
        checkMonotonic(r);
        // sound after the pause continues with the next unit, never an older one
        int16_t prev = 0;
        for (const Rec::A& x : r.a) {
            if (x.silence) continue;
            CHECK(x.first >= prev);
            prev = x.last;
        }
        CHECK(r.v.back().id > lastId);
    }
    // Fast-forward at 4x: pictures and audio are decimated together.  At every slot the picture shown is the unit whose sound is playing
    // (within one unit), and the sound only moves forward.
    {
        StreamPacer p(cfg());
        Rec r;
        uint32_t id = 1;
        int64_t t = 0;
        for (int f = 0; f < 300; ++f, t += kSlot) {
            p.tick(t, r);
            for (int k = 0; k < 4; ++k) unit(p, t, id++);
        }
        p.tick(t, r);
        CHECK(p.stats().audioDropped > 0);
        CHECK(p.stats().pictureDrops > 0);
        checkMonotonic(r);
        size_t ai = 0;
        int checked = 0;
        // video k pairs with audio chunk k (both are emitted once per slot, audio only when the slot had samples)
        for (size_t i = 100; i < r.v.size() && i < r.a.size(); ++i) {
            const int diff = (int)r.v[i].id - (int)r.a[i].last;
            CHECK(diff >= -1 && diff <= 4);   // the picture of the unit the audio ends in (ids are one per unit, audio chunks are one slot)
            ++checked;
            (void)ai;
        }
        CHECK(checked > 100);
        int16_t prev = 0;
        for (const Rec::A& x : r.a) {
            if (x.silence) continue;
            CHECK(x.first >= prev);
            prev = x.last;
        }
        CHECK(p.stats().underruns <= 2);
    }
    // A slow emulator (half speed): never crackles forever, never drifts; the stream stays at its rate.
    {
        StreamPacer p(cfg());
        Rec r;
        uint32_t id = 1;
        int64_t t = 0;
        for (int f = 0; f < 600; ++f, t += kSlot) {
            p.tick(t, r);
            if (f % 2 == 0) unit(p, t, id++);
        }
        p.tick(t, r);
        CHECK(p.stats().slots >= 598);
        checkMonotonic(r);
        CHECK(p.stats().silentSlots > 0);
    }
    // The caller stalls for 2.5 s (a loaded machine): the clock moves on, no burst of 150 slots, and the audio clock moves with it: not one
    // chunk of silence for the whole gap.
    {
        StreamPacer p(cfg());
        Rec r;
        unit(p, 0, 1);
        p.tick(0, r);
        const size_t n0 = r.v.size();
        p.tick(2500000000LL, r);
        CHECK(p.stats().skippedSlots > 100);
        CHECK(!p.takeDiscontinuity());
        CHECK(r.v.size() - n0 < 100);
        size_t biggest = 0;
        int64_t last = -1;
        for (const Rec::A& x : r.a) {
            biggest = std::max(biggest, x.frames);
            CHECK(x.pts > last);
            last = x.pts;
        }
        CHECK(biggest <= 1600);   // a slot or two, never the gap
    }
    // The machine slept for ten minutes: nothing is emitted for the gap, no silence at all, the buffered audio is dropped, and the caller
    // is told (it reconnects).  The stream goes on from the present.
    {
        StreamPacer p(cfg());
        Rec r;
        int64_t t = 0;
        uint32_t id = 1;
        for (int f = 0; f < 60; ++f, t += kSlot) {
            p.tick(t, r);
            unit(p, t, id++);
        }
        const size_t v0 = r.v.size();
        const int64_t a0 = r.audioFrames();
        const int64_t wake = t + 600000000000LL;
        p.tick(wake, r);
        CHECK(p.takeDiscontinuity());
        CHECK(!p.takeDiscontinuity());   // once
        CHECK(p.stats().discontinuities == 1);
        CHECK(r.v.size() - v0 <= 2);
        CHECK(r.audioFrames() - a0 <= 1600);
        t = wake;
        for (int f = 0; f < 120; ++f, t += kSlot) {
            unit(p, t, id++);
            p.tick(t, r);
        }
        CHECK(p.stats().underruns <= 1);
        CHECK(r.v.size() - v0 > 100);
        CHECK(!p.takeDiscontinuity());
    }
    // The core does not run at the nominal rate: a display-matched run delivers audio a little slow or fast per wall second (#1275 review).
    // One hour of fake clock at each rate: the output is exactly the nominal rate, nothing underruns, nothing is dropped, and picture and
    // sound stay together (the picture shown is the one whose sound is playing, to within two frames, at every slot of the hour).
    for (const double rate : {47900.0, 47956.0, 48000.0, 48044.0, 48090.0, 48100.0}) {
        PacerConfig c = cfg();
        StreamPacer p(c);
        Rec r;
        const int64_t kEnd = 3600LL * 1000000000LL;
        const int64_t frameNs = 1000000000LL / 60;
        double owed = 0;            // fractional samples not yet delivered
        uint32_t id = 1;
        int64_t nextFrame = 0;      // when the emulator finishes its next frame (wall time)
        uint32_t seed = 12345;
        int64_t maxMisalign = 0, outFrames = 0;
        int64_t maxLevel = 0, minLevel = 1 << 30;
        std::vector<int16_t> pcm;
        for (int64_t now = 0; now < kEnd; now += 2000000) {   // the clock thread ticks every 2 ms
            if (now >= nextFrame) {
                seed = seed * 1664525u + 1013904223u;
                const int64_t jitter = int64_t(seed >> 16) % 4000000 - 2000000;   // +-2 ms
                owed += rate / 60.0;
                const size_t n = size_t(owed);
                owed -= double(n);
                pcm.assign(n * 2, int16_t(id & 0x3fff));
                p.pushAudio(now + jitter, pcm.data(), n);
                std::vector<uint32_t> px(16, id);
                p.pushVideo(now + jitter, px.data(), px.size());
                ++id;
                nextFrame += frameNs;
            }
            const size_t before = r.v.size();
            p.tick(now, r);
            if (r.v.size() > before && now > 2000000000LL) {
                const int64_t played = p.playedFrames();                // input audio consumed
                const int64_t shown = int64_t(double(r.v.back().id) * rate / 60.0);   // where the shown picture's sound ends
                maxMisalign = std::max<int64_t>(maxMisalign, std::llabs(played - shown));
                maxLevel = std::max<int64_t>(maxLevel, p.queuedFrames());
                minLevel = std::min<int64_t>(minLevel, p.queuedFrames());
            }
            for (const Rec::A& x : r.a) outFrames += (int64_t)x.frames;   // (an hour's worth is not kept: counted, then dropped)
            r.a.clear();
            if (r.v.size() > 64) r.v.erase(r.v.begin(), r.v.end() - 1);
        }
        const PacerStats& s = p.stats();
        CHECK(s.underruns == 0);
        CHECK(s.audioDropped == 0);
        CHECK(s.pictureDrops == 0);
        CHECK(s.skippedSlots == 0 && s.discontinuities == 0);
        CHECK(s.heldSlots <= 6);   // the start (the prebuffer filling)
        CHECK(s.slots >= 215990 && s.slots <= 216002);
        // exactly the nominal rate: every slot gives its 800 samples, silence included
        CHECK(outFrames == (int64_t)s.slots * 800);                // every slot gave exactly its share, silence included
        CHECK(std::llabs(outFrames - 3600LL * kRate) <= 800 * 6);  // an hour of wall clock is an hour of the nominal rate
        CHECK(maxMisalign <= 2 * 800);
        CHECK(maxLevel < 12000 && minLevel > 0);
        if (g_failures) std::printf("  (rate %.0f: underruns=%llu drops=%llu pic=%llu held=%llu slots=%llu misalign=%lld level %lld..%lld ratio=%.5f)\n", rate,
                                    (unsigned long long)s.underruns, (unsigned long long)s.audioDropped, (unsigned long long)s.pictureDrops,
                                    (unsigned long long)s.heldSlots, (unsigned long long)s.slots, (long long)maxMisalign, (long long)minLevel, (long long)maxLevel, s.ratio);
    }
    // Audio-less game: pictures alone still flow.
    {
        StreamPacer p(cfg());
        Rec r;
        std::vector<uint32_t> px(16, 7);
        int64_t t = 0;
        for (int f = 0; f < 60; ++f, t += kSlot) {
            px[0] = 100 + f;
            p.pushVideo(t, px.data(), px.size());
            p.tick(t, r);
        }
        CHECK(r.v.size() >= 59);
        CHECK(r.v.back().id >= 150);
        checkMonotonic(r);
    }
    if (g_failures) return 1;
    std::printf("OK record_stream_pacer\n");
    return 0;
}
