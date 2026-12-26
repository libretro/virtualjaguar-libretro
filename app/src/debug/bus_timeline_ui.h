// The Bus timeline window (Tools > Bus timeline...): who owned the main bus when, over a frame or a scanline range
// of it -- one row per master (68000, GPU, DSP, blitter, OP, refresh, idle), a colored bar per span, the span's
// details on hover and each master's share of the range.  Logic in bus_timeline_feed.*; docs/bus-timeline.md.
//
//   busTimelineToolInit(session)   once: registers the Tools entry "bustimeline"
//   busTimelineToolDraw(host)      the window; the provider added by addDebugTools() calls it every UI frame
//
// The core records only while the window is open (and the tools are enabled).  The frame comes from a published view
// buffer; the window never calls the core's interface.
#pragma once

namespace vj {

class CoreHost;
class DebugSession;

void busTimelineToolInit(DebugSession& session);
void busTimelineToolDraw(CoreHost& host);

}  // namespace vj
