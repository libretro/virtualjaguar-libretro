// StreamPacer (#1275) against a fake clock: 1x delivery with jitter, a pause, a stalled emulator, fast-forward, a stalled caller.
#include <cstdio>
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
    // The caller stalls for 5 s (the machine slept): the clock moves on, no burst of 300 slots.
    {
        StreamPacer p(cfg());
        Rec r;
        unit(p, 0, 1);
        p.tick(0, r);
        const size_t n0 = r.v.size();
        p.tick(5000000000LL, r);
        CHECK(p.stats().skippedSlots > 200);
        CHECK(r.v.size() - n0 < 100);
        checkMonotonic(r);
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
