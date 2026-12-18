// The Bus timeline window's data (bus_timeline_feed.h).
#include "bus_timeline_feed.h"

#include <algorithm>

namespace vj {
namespace bustl {

const char* masterName(unsigned master) {
    static const char* const names[VJ_DBG_BUS_MASTERS] = {"68000", "GPU", "DSP", "Blitter", "OP", "Refresh", "Idle"};
    return master < VJ_DBG_BUS_MASTERS ? names[master] : "?";
}

const char* masterKey(unsigned master) {
    static const char* const keys[VJ_DBG_BUS_MASTERS] = {"m68k", "gpu", "dsp", "blitter", "op", "refresh", "idle"};
    return master < VJ_DBG_BUS_MASTERS ? keys[master] : "?";
}

void Frame::build() {
    for (auto& r : rows) r.clear();
    lineStarts.clear();
    for (uint32_t i = 0; i < (uint32_t)spans.size(); i++) {
        const vj_debug_bus_span& s = spans[i];
        if (s.master < VJ_DBG_BUS_MASTERS) rows[s.master].push_back(i);
    }
    // The core lists spans by start, so a master's row is in start order too; keep it so whatever the input.
    for (auto& r : rows)
        std::stable_sort(r.begin(), r.end(), [this](uint32_t a, uint32_t b) { return spans[a].start < spans[b].start; });
    // Each line's first clock: in start order, a span on another line than the one before starts a line (idle spans
    // cover the gaps, so every line in the range has one).  The line carried in at the frame's start comes round
    // again at its end, so a line can start twice.
    std::vector<std::pair<unsigned, unsigned>> byStart;
    for (const vj_debug_bus_span& s : spans) byStart.emplace_back(s.start, s.line);
    std::stable_sort(byStart.begin(), byStart.end(),
                     [](const std::pair<unsigned, unsigned>& a, const std::pair<unsigned, unsigned>& b) { return a.first < b.first; });
    for (const auto& b : byStart)
        if (lineStarts.empty() || lineStarts.back().first != b.second) lineStarts.emplace_back(b.second, b.first);
}

double Frame::sharePct(unsigned master) const {
    if (master >= VJ_DBG_BUS_MASTERS || info.window_clks == 0) return 0.0;
    return (double)info.busy[master] * 100.0 / (double)info.window_clks;
}

const vj_debug_bus_span* Frame::spanAt(unsigned master, unsigned clock) const {
    if (master >= VJ_DBG_BUS_MASTERS) return nullptr;
    const std::vector<uint32_t>& r = rows[master];
    // The last span starting at or before `clock`: a master's own spans never overlap, so it is the only candidate.
    auto it = std::upper_bound(r.begin(), r.end(), clock, [this](unsigned c, uint32_t i) { return c < spans[i].start; });
    if (it == r.begin()) return nullptr;
    const vj_debug_bus_span& s = spans[*(it - 1)];
    return clock < s.start + s.len ? &s : nullptr;
}

// A new core: nothing adopted before belongs to it, and its timeline starts off.
void Feed::syncEpoch(DebugSession& s) {
    const uint64_t ep = s.views().epoch();
    if (!epochSet_) {
        epochSet_ = true;
        epochSeen_ = ep;
        return;
    }
    if (ep == epochSeen_) return;
    epochSeen_ = ep;
    on_ = false;
    failed_ = false;
    have_ = false;
    lastChanged_ = 0;
    frame_ = Frame();
    gen_++;
}

void Feed::setRecording(DebugSession& s, bool want, unsigned first, unsigned last) {
    syncEpoch(s);
    first = std::min(first, kMaxLine);
    last = std::min(std::max(last, first), kMaxLine);
    if (want && (!on_ || first != first_ || last != last_)) {
        if (failed_ && !on_ && first == first_ && last == last_) return;   // refused once for this range: do not retry every draw
        first_ = first;
        last_ = last;
        on_ = s.busTimelineEnable(true, first, last);
        failed_ = !on_;
        have_ = false;   // the old picture was another range (or a stopped recording)
        lastChanged_ = 0;
        frame_ = Frame();
        gen_++;
    } else if (!want && on_) {
        s.busTimelineEnable(false, 0, 0);
        on_ = false;
        failed_ = false;
    } else if (!want) {
        failed_ = false;
    }
}

void Feed::update(DebugSession& s, bool frozen) {
    syncEpoch(s);
    ViewRequest r;
    r.kind = ViewRequest::Kind::BusTimeline;
    r.since = gen_;
    id_ = s.views().set(id_, r);
    s.wakeViews();

    ViewBuffer b;
    // Only an answer to the request we are on, contents not adopted yet (checked before anything is copied: an
    // unchanged frame costs no copy however often the window draws), and a frame of the range we asked for.
    if (!frozen && on_ && s.views().readChanged(id_, lastChanged_, b) && b.req.kind == ViewRequest::Kind::BusTimeline &&
        b.req.since == gen_) {
        lastChanged_ = b.changed;
        if (b.ok && b.busFrame.first_line == first_ && b.busFrame.last_line == last_) {
            frame_.info = b.busFrame;
            frame_.spans.swap(b.busSpans);
            frame_.build();
            have_ = true;
        }
    }
}

void Feed::release(DebugSession& s) {
    if (id_ != DebugViews::kNoId) {
        // Posted, not cleared here: the lane is FIFO, so this lands behind a fill still queued (inline it runs at once).
        DebugViews* v = &s.views();
        const DebugViews::Id a = id_;
        s.postCore([v, a] { v->clear(a); });
    }
    id_ = DebugViews::kNoId;
    lastChanged_ = 0;
}

}  // namespace bustl
}  // namespace vj
