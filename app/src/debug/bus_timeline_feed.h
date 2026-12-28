// Everything the Bus timeline window reads (docs/bus-timeline.md): the core's newest recorded frame, as a published
// view buffer (DebugViews), never the core's interface.  Recording is switched on and off, and its scanline range
// changed, through the session's marshalled call (one wait each).  No ImGui, so it is tested against the mock core
// (app/tests/debug_bus_timeline_test.cpp); bus_timeline_ui.cpp is the thin ImGui layer on top.
#pragma once

#include <cstdint>
#include <vector>

#include "debug_session.h"
#include "debug_views.h"
#include "vj_debug_iface.h"

namespace vj {
namespace bustl {

constexpr unsigned kMaxLine = 1023;   // VC is an 11-bit halfline counter: scanlines 0..1023

const char* masterName(unsigned master);    // "68000", "GPU", ... "idle"; "?" out of range
const char* masterKey(unsigned master);     // the CSV / JSON names: "m68k", "gpu", ... "idle"

// One recorded frame, indexed for drawing: each master's spans in start order, so the window can find the span
// under the mouse by binary search and skip the ones scrolled out of view.
struct Frame {
    vj_debug_bus_tl_frame info{};
    std::vector<vj_debug_bus_span> spans;               // as the core gave them: by start clock
    std::vector<uint32_t> rows[VJ_DBG_BUS_MASTERS];     // indices into spans, one row per master
    // First clock of each scanline seen in the frame (from the spans' own lines), for the ruler: (line, clock).
    std::vector<std::pair<unsigned, unsigned>> lineStarts;

    void build();                                       // fills rows and lineStarts from info and spans
    // Percent of the range's clocks billed to `master` (busy / window_clks).  Rows overlap, so they can add up past 100.
    double sharePct(unsigned master) const;
    unsigned spanCount(unsigned master) const { return master < VJ_DBG_BUS_MASTERS ? (unsigned)rows[master].size() : 0; }
    // The span of `master` covering `clock` (frame clocks), or nullptr.
    const vj_debug_bus_span* spanAt(unsigned master, unsigned clock) const;
    unsigned windowEnd() const { return info.window_start + info.window_clks; }
};

class Feed {
public:
    // Matches the core's recording to `want` over [first, last] (clamped, first <= last): one callCore on a change,
    // none otherwise.  A new core (the views' epoch moved) forgets "on" without calling: unload turned it off.
    void setRecording(DebugSession& s, bool want, unsigned first, unsigned last);
    // Once per draw while the window is shown: states the BusTimeline request, wakes the copier, and takes the
    // published answer.  `frozen` keeps the request but adopts nothing, so the picture holds still.
    void update(DebugSession& s, bool frozen);
    // The window is closed, collapsed or unusable: retires the request (posted behind any queued fill).  The last
    // frame stays for drawing.
    void release(DebugSession& s);

    bool recording() const { return on_; }
    bool failed() const { return failed_; }             // the core refused: no timeline in it, or out of memory
    bool haveFrame() const { return have_; }
    const Frame& frame() const { return frame_; }
    unsigned firstLine() const { return first_; }
    unsigned lastLine() const { return last_; }

private:
    void syncEpoch(DebugSession& s);

    DebugViews::Id id_ = DebugViews::kNoId;
    bool on_ = false;
    bool failed_ = false;
    unsigned first_ = 0, last_ = kMaxLine;
    // The request's generation (ViewRequest::since): a new range or a restart changes the request, so a buffer
    // filled for the old one is never adopted.
    unsigned gen_ = 0;
    bool epochSet_ = false;
    uint64_t epochSeen_ = 0;
    bool have_ = false;
    uint64_t lastChanged_ = 0;   // ViewBuffer::changed of the contents adopted (0: none)
    Frame frame_;
};

}  // namespace bustl
}  // namespace vj
