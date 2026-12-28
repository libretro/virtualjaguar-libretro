// Unit tests for the Bus timeline window's data feed (app/src/debug/bus_timeline_feed.*): recording switched through
// marshalled calls, the newest frame read from a published view buffer over the mock core behind a counting
// interface, the per-master rows and hover lookup, and the guards against a stale buffer (another range, a frozen
// picture, another core).  No window, no core.
#include "bus_timeline_feed.h"
#include "debug_mock.h"
#include "debug_ui_fixture.h"

#include <cmath>
#include <cstdio>

using namespace vj;

static int g_fail = 0, g_checks = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            g_fail++;                                                              \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                          \
    } while (0)

// One emulated frame: the core records it, then the emulation side fills the views.
static void frame(UiFixture& f, unsigned n) {
    if (f.mock.busOn) f.mock.recordBusFrame(n);
    f.s.requestRefresh();
    f.fill();
}

static void testNames() {
    CHECK(std::string(bustl::masterName(VJ_DBG_BUS_M68K)) == "68000");
    CHECK(std::string(bustl::masterKey(VJ_DBG_BUS_REFRESH)) == "refresh");
    CHECK(std::string(bustl::masterKey(VJ_DBG_BUS_IDLE)) == "idle");
    CHECK(std::string(bustl::masterName(VJ_DBG_BUS_MASTERS)) == "?");
}

static void testLifecycle() {
    CountingIface::reset();
    UiFixture f;
    bustl::Feed feed;

    feed.setRecording(f.s, true, 0, 5000);
    CHECK(feed.recording() && f.mock.busOn && f.coreCalls == 1);
    CHECK(f.mock.busFirst == 0 && f.mock.busLast == bustl::kMaxLine);   // clamped before the call
    feed.setRecording(f.s, true, 0, 5000);
    CHECK(f.coreCalls == 1);                                             // no change, no call
    feed.update(f.s, false);
    CHECK(!feed.haveFrame());                                            // nothing recorded yet

    frame(f, 1);
    feed.update(f.s, false);
    CHECK(feed.haveFrame() && feed.frame().info.frame == 1);
    const bustl::Frame& fr = feed.frame();
    CHECK(fr.spans.size() == 20 && fr.info.nspans == 20);
    CHECK(fr.spanCount(VJ_DBG_BUS_OP) == 4 && fr.spanCount(VJ_DBG_BUS_IDLE) == 8 && fr.spanCount(VJ_DBG_BUS_DSP) == 0);
    CHECK(fr.lineStarts.size() == 4 && fr.lineStarts[0].first == 0 && fr.lineStarts[1] == std::make_pair(1u, 250u));
    CHECK(std::fabs(fr.sharePct(VJ_DBG_BUS_OP) - 16.0) < 1e-9);         // 4 x 40 of 1000
    CHECK(std::fabs(fr.sharePct(VJ_DBG_BUS_M68K) - 32.0) < 1e-9);       // busy, not extent: 4 x 80
    CHECK(fr.sharePct(VJ_DBG_BUS_MASTERS) == 0.0);

    // Hover lookup: inside, at the edges, in a gap, another row.
    const vj_debug_bus_span* s = fr.spanAt(VJ_DBG_BUS_M68K, 300);
    CHECK(s && s->start == 300 && s->line == 1);
    CHECK(fr.spanAt(VJ_DBG_BUS_M68K, 399) && !fr.spanAt(VJ_DBG_BUS_M68K, 400));
    CHECK(!fr.spanAt(VJ_DBG_BUS_M68K, 10));                              // before its first span
    CHECK(fr.spanAt(VJ_DBG_BUS_GPU, 70) && !fr.spanAt(VJ_DBG_BUS_GPU, 95));
    CHECK(!fr.spanAt(VJ_DBG_BUS_MASTERS, 70));

    // Frozen: the picture holds while the core goes on.
    frame(f, 2);
    feed.update(f.s, true);
    CHECK(feed.frame().info.frame == 1);
    feed.update(f.s, false);
    CHECK(feed.frame().info.frame == 2);

    // Idle frames: no new call, wait, post or interface call off the emulation side once the frame is in.
    feed.update(f.s, false);
    const UiFixture::Mark m = f.mark();
    for (int i = 0; i < 30; i++) feed.update(f.s, false);
    CHECK(f.quietSince(m) && CountingIface::offCore() == 0);

    // A new range: one call, the old picture dropped, an answer for the old range never adopted.
    const unsigned calls = f.coreCalls;
    feed.setRecording(f.s, true, 20, 21);
    CHECK(f.coreCalls == calls + 1 && f.mock.busFirst == 20 && f.mock.busLast == 21 && !feed.haveFrame());
    feed.update(f.s, false);
    CHECK(!feed.haveFrame());
    frame(f, 1);
    feed.update(f.s, false);
    CHECK(feed.haveFrame() && feed.frame().info.first_line == 20 && feed.frame().spans.size() == 10);
    feed.setRecording(f.s, true, 30, 10);                                // last < first: one line
    CHECK(f.mock.busFirst == 30 && f.mock.busLast == 30);

    // Closed: off, the request retired (posted).
    feed.setRecording(f.s, false, 0, 0);
    CHECK(!feed.recording() && !f.mock.busOn);
    const unsigned posts = f.corePosts;
    feed.release(f.s);
    CHECK(f.corePosts == posts + 1);
    CHECK(CountingIface::offCore() == 0);
}

static void testRefusedAndNewCore() {
    CountingIface::reset();
    UiFixture f;
    bustl::Feed feed;
    f.mock.busEnableFails = true;
    feed.setRecording(f.s, true, 0, 100);
    CHECK(!feed.recording() && feed.failed() && f.coreCalls == 1);
    feed.setRecording(f.s, true, 0, 100);
    CHECK(f.coreCalls == 1);                                             // not retried every draw
    feed.setRecording(f.s, false, 0, 100);
    f.mock.busEnableFails = false;
    feed.setRecording(f.s, true, 0, 100);                                // reopened: tried again
    CHECK(feed.recording() && !feed.failed() && f.coreCalls == 2);

    frame(f, 1);
    feed.update(f.s, false);
    CHECK(feed.haveFrame());
    // A new core (content reload): its timeline starts off; the feed forgets "on" without calling and turns it on again.
    f.mock.busOn = false;
    f.s.setIface(f.counted.iface());
    feed.update(f.s, false);
    CHECK(!feed.haveFrame() && !feed.recording());
    feed.setRecording(f.s, true, 0, 100);
    CHECK(feed.recording() && f.mock.busOn);
    CHECK(CountingIface::offCore() == 0);
}

// The core holds the same frame while the refreshes go on (paused, or the window draws faster than frames come):
// the refills read only its header, the published contents do not change, and the window's draws copy nothing.
static void testUnchangedFrame() {
    CountingIface::reset();
    UiFixture f;
    bustl::Feed feed;
    feed.setRecording(f.s, true, 0, 1023);
    frame(f, 1);
    feed.update(f.s, false);
    CHECK(feed.haveFrame() && feed.frame().info.frame == 1 && feed.frame().spans.size() == 20);
    const unsigned reads = f.mock.busSpanReads;
    CHECK(reads == 1);

    // Its own request beside the feed's, to watch what a draw would copy.
    ViewRequest r;
    r.kind = ViewRequest::Kind::BusTimeline;
    r.since = 77;
    const DebugViews::Id id = f.s.views().set(DebugViews::kNoId, r);
    f.s.requestRefresh();
    f.fill();
    ViewBuffer b;
    CHECK(f.s.views().readChanged(id, 0, b) && b.ok && b.busSpans.size() == 20);
    const uint64_t changed = b.changed;
    CHECK(changed == b.serial);
    const unsigned reads2 = f.mock.busSpanReads;

    // Same frame, new spans behind its back: a refill that only compares headers keeps the published ones.
    f.mock.busSpans[0].len = 39;
    for (int i = 0; i < 5; i++) {
        f.s.requestRefresh();
        f.fill();
        feed.update(f.s, false);
    }
    CHECK(f.mock.busSpanReads == reads2);                          // no fill read the spans again
    ViewBuffer c;
    CHECK(!f.s.views().readChanged(id, changed, c) && c.busSpans.empty());   // a draw: nothing copied
    CHECK(f.s.views().serialOf(id) == f.s.refreshSerial());         // still refreshed (pending() settles)
    CHECK(!f.s.views().pending(f.s.refreshSerial()));
    CHECK(feed.frame().spans[0].len == 40);

    // A new frame: read once, adopted once.
    frame(f, 2);
    CHECK(f.mock.busSpanReads == reads2 + 2);                      // the feed's request and ours
    feed.update(f.s, false);
    CHECK(feed.frame().info.frame == 2);
    CHECK(f.s.views().readChanged(id, changed, c) && c.busFrame.frame == 2 && c.changed != changed);
    f.s.views().clear(id);
}

// A core built before the timeline: its struct ends before bus_timeline_get.
static void testOldCore() {
    CountingIface::reset();
    UiFixture f;
    vj_debug_iface old = *f.mock.iface();
    old.size = (unsigned)offsetof(vj_debug_iface, bus_timeline_enable);
    f.s.setIface(&old);
    bustl::Feed feed;
    feed.setRecording(f.s, true, 0, 1023);
    CHECK(!feed.recording() && feed.failed() && !f.mock.busOn);
    feed.update(f.s, false);
    f.fill();
    feed.update(f.s, false);
    CHECK(!feed.haveFrame());
}

// The line carried in at the frame's start comes round again at its end: the ruler ticks it both times.
static void testRepeatedLine() {
    bustl::Frame fr;
    fr.spans = {{0, 100, 100, 5, VJ_DBG_BUS_IDLE},
                {100, 800, 800, 6, VJ_DBG_BUS_IDLE},
                {900, 50, 20, 5, VJ_DBG_BUS_M68K},
                {900, 100, 100, 5, VJ_DBG_BUS_IDLE}};
    fr.build();
    CHECK(fr.lineStarts.size() == 3);
    CHECK(fr.lineStarts.size() == 3 && fr.lineStarts[0] == std::make_pair(5u, 0u)
          && fr.lineStarts[1] == std::make_pair(6u, 100u) && fr.lineStarts[2] == std::make_pair(5u, 900u));
}

int main() {
    testNames();
    testRepeatedLine();
    testLifecycle();
    testRefusedAndNewCore();
    testUnchangedFrame();
    testOldCore();
    std::printf("debug_bus_timeline: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
