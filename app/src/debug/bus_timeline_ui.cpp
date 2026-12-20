// The Bus timeline window.  See bus_timeline_ui.h and docs/bus-timeline.md.
#include "bus_timeline_ui.h"

#include "bus_timeline_feed.h"
#include "debug_session.h"
#include "core_host.h"
#include "ui_util.h"
#include "window_chrome.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace vj {

namespace {

// System clocks per microsecond (RISC_CYCLE_IN_USEC in src/core/event.h): for the tooltip only.
constexpr double kClocksPerUs = 1.0 / 0.03760684198;

struct State {
    DebugSession* session = nullptr;
    bool open = false;
    bustl::Feed feed;
    bool frozen = false;
    int firstLine = 0, lastLine = (int)bustl::kMaxLine;
    float zoom = 1.0f;
    bool showIdle = true;
};
State g;

// One color per master, readable on both the light and the dark scheme.
ImU32 masterColor(unsigned m, float alpha = 1.0f) {
    static const unsigned char rgb[VJ_DBG_BUS_MASTERS][3] = {
        {230, 120, 40},    // 68000: orange
        {60, 150, 230},    // GPU: blue
        {160, 90, 220},    // DSP: violet
        {220, 60, 90},     // blitter: red
        {40, 170, 110},    // OP: green
        {150, 150, 60},    // refresh: olive
        {128, 128, 128},   // idle: grey
    };
    const unsigned i = m < VJ_DBG_BUS_MASTERS ? m : VJ_DBG_BUS_IDLE;
    return IM_COL32(rgb[i][0], rgb[i][1], rgb[i][2], (int)(255.0f * alpha));
}

void drawSpanTooltip(const bustl::Frame& fr, const vj_debug_bus_span& s) {
    ui::beginWrappedTooltip();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(masterColor(s.master)), "%s", bustl::masterName(s.master));
    ImGui::Text("Scanline %u", s.line);
    ImGui::Text("Start  %u clocks (%.2f us into the frame)", s.start, s.start / kClocksPerUs);
    ImGui::Text("Length %u clocks (%.2f us)", s.len, s.len / kClocksPerUs);
    if (s.master != VJ_DBG_BUS_IDLE) {
        ImGui::Text("Billed %u clocks (%.0f%% of the span)", s.busy, s.len ? 100.0 * s.busy / s.len : 0.0);
        if (s.start + s.len > fr.windowEnd())
            ImGui::TextDisabled("Runs past the end of the range: the master was billed more than the time there was.");
    } else {
        ImGui::TextDisabled("No master's span covers this stretch.");
    }
    ui::endWrappedTooltip();
}

// The rows: a fixed label column, then the plot in a child that scrolls sideways when zoomed.
void drawTimeline(const bustl::Frame& fr) {
    const float rowH = ui::em(1.4f), gap = ui::em(0.25f), rulerH = ui::em(1.3f);
    const unsigned nrows = g.showIdle ? VJ_DBG_BUS_MASTERS : VJ_DBG_BUS_MASTERS - 1;
    const float plotH = rulerH + nrows * (rowH + gap) + ImGui::GetStyle().ScrollbarSize + gap;
    const float labelW = ui::em(5.5f);

    // Labels.  A child without a border gets no window padding and the bordered plot child does: start the labels
    // as far down as the plot's rows, so each sits level with its row.
    const float padY = ImGui::GetStyle().WindowPadding.y;
    ImGui::BeginChild("##labels", ImVec2(labelW, plotH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::SetCursorPosY(padY);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        for (unsigned m = 0; m < nrows; m++) {
            const float y = p.y + rulerH + m * (rowH + gap);
            dl->AddRectFilled(ImVec2(p.x, y + rowH * 0.3f), ImVec2(p.x + ui::em(0.5f), y + rowH * 0.7f), masterColor(m));
            dl->AddText(ImVec2(p.x + ui::em(0.8f), y + (rowH - ImGui::GetFontSize()) * 0.5f),
                        ImGui::GetColorU32(ImGuiCol_Text), bustl::masterName(m));
        }
        ImGui::Dummy(ImVec2(labelW, std::max(0.0f, plotH - padY)));
    }
    ImGui::EndChild();
    ImGui::SameLine(0, 0);

    ImGui::BeginChild("##plot", ImVec2(0, plotH), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    const float viewW = ImGui::GetContentRegionAvail().x;
    const float width = std::max(viewW, viewW * g.zoom);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##canvas", ImVec2(width, plotH - ImGui::GetStyle().ScrollbarSize - gap));
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const double ws = fr.info.window_start;
    const double wc = std::max(1u, fr.info.window_clks);
    const float scrollX = ImGui::GetScrollX();
    const float visLo = origin.x + scrollX - 2.0f, visHi = origin.x + scrollX + viewW + 2.0f;
    auto xOf = [&](double clock) { return origin.x + (float)((clock - ws) / wc * width); };

    // Ruler: a tick at each scanline's first clock, labelled where there is room.
    const ImU32 tickCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 gridCol = ImGui::GetColorU32(ImGuiCol_Separator, 0.35f);
    float lastLabel = -1e9f;
    for (const auto& ls : fr.lineStarts) {
        const float x = xOf(ls.second);
        if (x < visLo || x > visHi) continue;
        dl->AddLine(ImVec2(x, origin.y + rulerH * 0.6f), ImVec2(x, origin.y + plotH - ImGui::GetStyle().ScrollbarSize - gap),
                    gridCol);
        char lbl[16];
        std::snprintf(lbl, sizeof lbl, "%u", ls.first);
        const float w = ImGui::CalcTextSize(lbl).x;
        if (x - lastLabel > w + ui::em(0.8f)) {
            dl->AddText(ImVec2(x + 2.0f, origin.y), tickCol, lbl);
            lastLabel = x;
        }
    }

    // Spans: one row per master; only the visible ones are drawn (the rows are in start order).
    for (unsigned m = 0; m < nrows; m++) {
        const float y0 = origin.y + rulerH + m * (rowH + gap), y1 = y0 + rowH;
        dl->AddRectFilled(ImVec2(std::max(origin.x, visLo), y0), ImVec2(std::min(origin.x + width, visHi), y1),
                          ImGui::GetColorU32(ImGuiCol_FrameBg));
        const ImU32 col = masterColor(m, m == VJ_DBG_BUS_IDLE ? 0.45f : 1.0f);
        float lastX1 = -1e9f;
        for (uint32_t i : fr.rows[m]) {
            const vj_debug_bus_span& s = fr.spans[i];
            float x0 = xOf(s.start), x1 = xOf((double)s.start + s.len);
            if (x1 < visLo) continue;
            if (x0 > visHi) break;
            x0 = std::max(x0, visLo);
            x1 = std::min(std::max(x1, x0 + 1.0f), visHi);   // at least a pixel: a 1-clock span stays visible
            if (x1 <= lastX1) continue;                       // already covered at this zoom
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col);
            lastX1 = x1;
        }
    }

    // Hover: the span under the mouse, in the row under the mouse.
    if (hovered) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        const float ry = mp.y - (origin.y + rulerH);
        if (ry >= 0.0f) {
            const unsigned m = (unsigned)(ry / (rowH + gap));
            const float inRow = ry - m * (rowH + gap);
            if (m < nrows && inRow <= rowH) {
                const double clock = ws + (double)(mp.x - origin.x) / width * wc;
                // Within a pixel: at low zoom a short span is narrower than the mouse.
                const double slop = wc / width;
                const double c = std::max(0.0, clock);
                const vj_debug_bus_span* s = fr.spanAt(m, (unsigned)c);
                if (!s) s = fr.spanAt(m, (unsigned)std::max(0.0, c - slop));
                if (!s) s = fr.spanAt(m, (unsigned)(c + slop));
                if (s) drawSpanTooltip(fr, *s);
            }
        }
    }
    ImGui::EndChild();
}

void drawShares(const bustl::Frame& fr) {
    if (!ImGui::BeginTable("##shares", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV))
        return;
    ImGui::TableSetupColumn("Master", ImGuiTableColumnFlags_WidthFixed, ui::em(6.0f));
    ImGui::TableSetupColumn("Clocks", ImGuiTableColumnFlags_WidthFixed, ui::em(6.5f));
    ImGui::TableSetupColumn("Spans", ImGuiTableColumnFlags_WidthFixed, ui::em(4.5f));
    ImGui::TableSetupColumn("Share of the range");
    ImGui::TableHeadersRow();
    for (unsigned m = 0; m < VJ_DBG_BUS_MASTERS; m++) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(masterColor(m)), "%s", bustl::masterName(m));
        ImGui::TableNextColumn();
        ImGui::Text("%u", fr.info.busy[m]);
        ImGui::TableNextColumn();
        ImGui::Text("%u", fr.spanCount(m));
        ImGui::TableNextColumn();
        const double pct = fr.sharePct(m);
        char txt[24];
        std::snprintf(txt, sizeof txt, "%.2f%%", pct);
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, masterColor(m, 0.85f));
        ImGui::ProgressBar((float)std::min(pct, 100.0) / 100.0f, ImVec2(-1.0f, 0.0f), txt);
        ImGui::PopStyleColor();
    }
    ImGui::EndTable();
}

}  // namespace

void busTimelineToolInit(DebugSession& session) {
    g.session = &session;
    DebugTool t;
    t.id = "bustimeline";
    t.label = "Bus timeline...";
    t.isOpen = [] { return g.open; };
    t.toggle = [] { g.open = !g.open; };
    session.registerTool(t);
    session.onForcedClose.push_back([](const char*) {
        g.open = false;
        if (!g.session) return;
        g.feed.setRecording(*g.session, false, 0, 0);
        g.feed.release(*g.session);
    });
}

void busTimelineToolDraw(CoreHost& host) {
    if (!g.session) return;
    DebugSession& session = *g.session;
    if (!g.open) {
        g.feed.setRecording(session, false, 0, 0);
        g.feed.release(session);
        return;
    }

    ui::nextWindow(90.0f, 36.0f, 44.0f, 20.0f);
    const bool shown = ui::beginWindow("Bus timeline", &g.open);
    ui::keepOnScreen();
    // The core records only while the window is open, shown (not collapsed) and usable.
    g.feed.setRecording(session, shown && session.enabled(), (unsigned)g.firstLine, (unsigned)g.lastLine);
    if (shown) {
        ui::hint("Who owned the main bus when, in the newest frame: one row per master. Every span is a charge the "
                 "DRAM Timing model records. The core bills masters independently, so their rows can overlap.");
        if (!session.enabled()) {
            g.feed.release(session);
            ui::coloredWrapped(ui::vec4(ui::pal().warning), session.disabledReason().c_str());
        } else {
            constexpr char dramTiming[] = "virtualjaguar_dram_timing";
            const auto timing = host.optionValueFor(dramTiming, "disabled");
            if (timing != "enabled" && timing != "measured") {
                ui::coloredWrapped(ui::vec4(ui::pal().warning),
                                   "DRAM Timing is off. Most bus activity will read as idle.");
                const bool pinned = host.optionOverridden(dramTiming) || host.optionLocked(dramTiming);
                const bool halted = session.halted() || (!host.threaded() && host.inFrame());
                ImGui::BeginDisabled(pinned || halted);
                if (ImGui::Button("Enable measured DRAM timing"))
                    host.setOptionValue(dramTiming, "measured");
                ImGui::EndDisabled();
                if (pinned) ui::hint("DRAM timing is locked or overridden for this session.");
                else if (halted) ui::hint("Resume emulation before changing DRAM timing.");
                else ui::hint("This saves measured timing for this and future games. Change it under Core > Accuracy.");
            }
            // The range: whole scanlines, 0..1023 (VC / 2).
            ImGui::SetNextItemWidth(ui::em(9.0f));
            int range[2] = {g.firstLine, g.lastLine};
            if (ImGui::InputInt2("Scanlines", range)) {
                g.firstLine = std::clamp(range[0], 0, (int)bustl::kMaxLine);
                g.lastLine = std::clamp(range[1], g.firstLine, (int)bustl::kMaxLine);
            }
            ImGui::SameLine();
            if (ImGui::Button("All")) {
                g.firstLine = 0;
                g.lastLine = (int)bustl::kMaxLine;
            }
            ImGui::SameLine();
            ImGui::Checkbox("Freeze", &g.frozen);
            ImGui::SameLine();
            ImGui::Checkbox("Idle row", &g.showIdle);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ui::fitWidth(0.25f, 6.0f, 12.0f));
            ImGui::SliderFloat("Zoom", &g.zoom, 1.0f, 64.0f, "%.0fx", ImGuiSliderFlags_Logarithmic);

            g.feed.update(session, g.frozen);
            if (g.feed.failed()) {
                ui::coloredWrapped(ui::vec4(ui::pal().warning),
                                   "This core cannot record a bus timeline (too old, or out of memory).");
            } else if (!g.feed.haveFrame()) {
                ImGui::TextDisabled("Waiting for a frame... (the game must be running)");
            } else {
                const bustl::Frame& fr = g.feed.frame();
                ImGui::TextDisabled("Frame %u  |  %u clocks (%.0f us)  |  scanlines %u-%u: %u clocks from clock %u  |  %u spans%s",
                                    fr.info.frame, fr.info.frame_clks, fr.info.frame_clks / kClocksPerUs,
                                    fr.info.first_line, fr.info.last_line, fr.info.window_clks, fr.info.window_start,
                                    fr.info.nspans, g.frozen ? "  |  frozen" : "");
                if (fr.info.merged)
                    ui::coloredWrapped(ui::vec4(ui::pal().warning),
                                       "Over the core's span limit: nearby spans of a row were joined, so short gaps "
                                       "between them read as busy, not idle, and a joined span's clocks may sit a little "
                                       "off their exact place (every billed clock still counts). Narrow the scanline "
                                       "range for full detail.");
                if (fr.info.window_clks == 0)
                    ImGui::TextDisabled("The range has no scanlines in this frame.");
                else
                    drawTimeline(fr);
                ImGui::Spacing();
                drawShares(fr);
                ui::hint("Shares are billed clocks over the range's length. Rows overlap, so they can add up past 100%%.");
            }
        }
    } else {
        g.feed.release(session);   // collapsed: no draw, no requests
    }
    ImGui::End();
}

}  // namespace vj
