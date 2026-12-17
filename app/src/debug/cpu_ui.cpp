#include "cpu_ui.h"

#include "cpu_view.h"
#include "debug_session.h"
#include "source_listing.h"
#include "ui_util.h"
#include "window_chrome.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace vj {

using namespace cpuview;

namespace {

const ImVec4 kOrange(1.0f, 0.55f, 0.35f, 1.0f);
const ImVec4 kYellow(1.0f, 0.85f, 0.25f, 1.0f);
const ImVec4 kGreen(0.45f, 0.9f, 0.5f, 1.0f);
const ImVec4 kRed(1.0f, 0.4f, 0.4f, 1.0f);

struct TabState {
    unsigned top = 0;                 // first instruction shown
    bool topValid = false;
    bool follow = true;               // keep the PC in view
    bool haveCursor = false;
    unsigned cursor = 0;              // the selected row: Run to cursor, the context menu
    unsigned lastPc = ~0u;
    float wheel = 0;
    unsigned wheelUp = 0;             // wheel steps up not yet sent to the emulation thread (prevAddr walks)
    unsigned rowsGenSeen = 0;         // CpuFeed::rowsGen() of the rows copied into t.rows
    unsigned nRows = 24;              // rows the listing showed last (the request asks for this many)
    unsigned gen = 0;                 // bumped by a jump (Go to, a breakpoint click): an older nav answer is dropped
    unsigned followPc = ~0u;          // follow-PC already walked back for this pc and it still was not on screen
    char gotoBuf[64] = "";            // an address or a symbol name
    std::vector<DisasmLine> rows;     // the published rows of the last answered request for this tab
    // Source lines (#1313): rows matched against the session's listing by their bytes, one hit per row of `rows`.
    std::vector<SourceHit> src;
    std::vector<CodeRow> srcRows;     // what `src` answers
    uint64_t srcGen = ~0ull;          // ListingStore::generation() it was matched against
    vj_debug_regs regs, prev;         // the current registers, and what they were at the previous halt
    bool haveRegs = false, havePrev = false;
    TabState() {
        std::memset(&regs, 0, sizeof regs);
        std::memset(&prev, 0, sizeof prev);
    }
};

struct CpuState {
    bool open = false;
    int tab = VJ_DBG_TARGET_M68K;     // the tab being looked at
    int wantTab = -1;                 // select this tab next frame (a halt on that processor)
    TabState t[VJ_DBG_NUM_TARGETS];
    std::unique_ptr<CpuControl> ctl;
    CpuFeed feed;                     // the Regs / Disasm requests of the tab being looked at, and their answers
    NavTracker nav;                   // the backwards walks, on the emulation thread (one outstanding, for one tab)
    uint64_t epochSeen = ~0ull;       // DebugViews::epoch() last adopted: a new core / content resets the window
    std::string status;
    bool statusErr = false;
    bool hooked = false;
    // The watchpoint row under the breakpoint list.
    char watchBuf[64] = "";           // an address or a symbol name
    int watchLen = 1;                 // index into kWatchLens
    int watchKind = 0;                // index into kWatchKinds
};
CpuState g;

const unsigned kWatchLens[] = {1, 2, 4, 8, 16, 64, 256};
const char* const kWatchLenNames[] = {"1 byte", "2 bytes", "4 bytes", "8 bytes", "16 bytes", "64 bytes", "256 bytes"};
const unsigned kWatchKinds[] = {VJ_DBG_WATCH_WRITE, VJ_DBG_WATCH_READ, VJ_DBG_WATCH_WRITE | VJ_DBG_WATCH_READ};
const char* const kWatchKindNames[] = {"writes", "reads", "reads and writes"};

void setStatus(const std::string& m, bool err) {
    g.status = m;
    g.statusErr = err;
}

unsigned pcOf(int target, const TabState& t) {
    return target == VJ_DBG_TARGET_M68K ? t.regs.pc : t.regs.risc_pc;
}

// The registers come from the published Regs buffer (refreshed at the session's 10 Hz cadence while running, and on
// every halt, register edit or poke: requestRefresh()).
void releaseFeed(DebugSession& s) { g.feed.release(s); }

// A new core (or none), or new content, invalidates everything the window remembers.  Its requests stay: they are
// refilled from the new core, and a buffer filled for the old one is unreadable (DebugViews' epoch).
void syncCore(DebugSession& s) {
    if (g.epochSeen == s.views().epoch()) return;
    g.epochSeen = s.views().epoch();
    for (TabState& t : g.t) {
        t.haveRegs = t.havePrev = false;
        t.rows.clear();
        t.topValid = false;
        t.wheelUp = 0;
        t.followPc = ~0u;
        t.rowsGenSeen = 0;
        t.src.clear();
        t.srcRows.clear();
        t.gen++;   // (a walk of the old core still queued is dropped by the tracker: its epoch no longer matches)
    }
}

// ---- registers ----------------------------------------------------------------------------------------------

// A hex field: editable while halted, a read-only box otherwise.  Returns true (and the value) on Enter.
bool hexField(const char* id, unsigned v, int digits, bool editable, bool changed, unsigned& out) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%0*X", digits, v);
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("0").x * (float)digits + ImGui::GetStyle().FramePadding.x * 2.0f + 2.0f);
    if (changed) ImGui::PushStyleColor(ImGuiCol_Text, kYellow);
    ImGuiInputTextFlags f = ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsUppercase |
                            ImGuiInputTextFlags_AutoSelectAll;
    if (editable) f |= ImGuiInputTextFlags_EnterReturnsTrue;
    else f |= ImGuiInputTextFlags_ReadOnly;
    bool done = ImGui::InputText(id, buf, sizeof buf, f);
    if (changed) ImGui::PopStyleColor();
    if (!done || !editable) return false;
    return parseHex(buf, out);
}

void setReg(DebugSession& s, int target, int reg, unsigned v, const char* name) {
    if (!s.halted()) return;
    if (s.setReg(target, reg, v)) {
        s.requestRefresh();
        setStatus(std::string(name) + " set", false);
    } else {
        setStatus(std::string("The core refused to write ") + name, true);
    }
}

// label + field on one line; commits through set_reg
void regLine(DebugSession& s, int target, int reg, const char* name, unsigned v, unsigned prev, bool havePrev, int digits,
             const char* idSuffix = "") {
    const bool editable = s.halted();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(name);
    ImGui::SameLine();
    char id[48];
    std::snprintf(id, sizeof id, "##%s%d%s", name, reg, idSuffix);
    unsigned nv = 0;
    if (hexField(id, v, digits, editable, havePrev && s.halted() && v != prev, nv)) setReg(s, target, reg, nv, name);
}

void flagChecks(DebugSession& s, int target, int reg, const char* regName, unsigned value, const std::vector<Flag>& flags) {
    const bool editable = s.halted();
    ui::Flow flow;
    bool first = true;
    for (const Flag& f : flags) {
        float w = ui::Flow::checkW(f.name);
        if (!first) flow.next(w);
        first = false;
        bool on = f.set;
        ImGui::BeginDisabled(!editable);
        char id[32];
        std::snprintf(id, sizeof id, "%s##f%s", f.name, regName);
        if (ImGui::Checkbox(id, &on)) setReg(s, target, reg, value ^ f.mask, regName);
        ImGui::EndDisabled();
    }
}

void draw68kRegs(DebugSession& s, TabState& t) {
    const vj_debug_regs& r = t.regs;
    const vj_debug_regs& p = t.prev;
    const bool hp = t.havePrev;
    if (ImGui::BeginTable("##r68", 4, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
        for (int i = 0; i < 8; i++) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushID(i);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("D%d", i);
            ImGui::TableSetColumnIndex(1);
            unsigned nv = 0;
            if (hexField("##d", r.d[i], 8, s.halted(), hp && s.halted() && r.d[i] != p.d[i], nv))
                setReg(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_D0 + i, nv, reg68kName(i));
            ImGui::TableSetColumnIndex(2);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("A%d", i);
            ImGui::TableSetColumnIndex(3);
            if (hexField("##a", r.a[i], 8, s.halted(), hp && s.halted() && r.a[i] != p.a[i], nv))
                setReg(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_A0 + i, nv, reg68kName(8 + i));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::Separator();
    regLine(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_PC, "PC ", r.pc, p.pc, hp, 8);
    ImGui::SameLine();
    regLine(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_SR, "SR ", r.sr, p.sr, hp, 4);
    flagChecks(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_SR, "SR", r.sr, decodeSr(r.sr));
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s mode, interrupt mask %u", srSupervisor(r.sr) ? "Supervisor" : "User", srIpl(r.sr));
    regLine(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_USP, "USP", r.usp, p.usp, hp, 8);
    ImGui::SameLine();
    regLine(s, VJ_DBG_TARGET_M68K, VJ_DBG_REG_68K_SSP, "SSP", r.ssp, p.ssp, hp, 8);
    ui::hint("A7 is %s.", srSupervisor(r.sr) ? "SSP" : "USP");
}

void drawRiscRegs(DebugSession& s, int target, TabState& t) {
    const bool dsp = target == VJ_DBG_TARGET_DSP;
    const vj_debug_regs& r = t.regs;
    const vj_debug_regs& p = t.prev;
    const bool hp = t.havePrev;
    const RiscFlags fl = decodeRiscFlags(r.flags, dsp);
    const RiscCtrl ct = decodeRiscCtrl(r.ctrl, dsp);

    regLine(s, target, VJ_DBG_REG_RISC_PC, "PC   ", r.risc_pc, p.risc_pc, hp, 8);
    regLine(s, target, VJ_DBG_REG_RISC_FLAGS, "FLAGS", r.flags, p.flags, hp, 8);
    std::vector<Flag> flags = {{"Z", fl.zero, 1u}, {"C", fl.carry, 2u}, {"N", fl.nega, 4u}, {"IMASK", fl.imask, 8u}, {"REGPAGE", fl.regpage, 0x4000u}};
    flagChecks(s, target, VJ_DBG_REG_RISC_FLAGS, "FLAGS", r.flags, flags);
    const unsigned cur = riscActiveBank(r.flags);
    ImGui::TextWrapped("Interrupt enables: %s.  Register bank in use: %u%s.", intList(fl.intEnable, dsp).c_str(), cur,
                       fl.imask ? " (IMASK forces bank 0)" : "");
    if (fl.dmaen) ui::coloredWrapped(kRed, "DMAEN is set: LOAD/STORE at DMA priority (JTRM warns against it).");
    ImGui::Separator();
    ImGui::TextUnformatted(dsp ? "D_CTRL" : "G_CTRL");
    ImGui::SameLine();
    ImGui::TextColored(ct.go ? kGreen : kRed, "%s", ct.go ? (dsp ? "DSPGO: running" : "GPUGO: running") : "stopped");
    ImGui::TextWrapped("$%08X  %s%s%sinterrupt latches: %s", r.ctrl, ct.singleStep ? "SINGLE_STEP " : "",
                       ct.singleGo ? "SINGLE_GO " : "", ct.busHog ? "BUS_HOG " : "", intList(ct.latch, dsp).c_str());
    ImGui::Separator();

    if (ImGui::BeginTable("##rrisc", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("bank 0", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("bank 1", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        ImGui::TableSetColumnIndex(0);
        ImGui::TableHeader("");
        for (unsigned b = 0; b < 2; b++) {
            ImGui::TableSetColumnIndex((int)b + 1);
            char h[24];
            std::snprintf(h, sizeof h, b == cur ? "bank %u *" : "bank %u", b);
            if (b == cur) ImGui::PushStyleColor(ImGuiCol_Text, kGreen);
            ImGui::TableHeader(h);
            if (b == cur) ImGui::PopStyleColor();
        }
        for (int i = 0; i < 32; i++) {
            ImGui::TableNextRow();
            ImGui::PushID(i);
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("r%d", i);
            for (unsigned b = 0; b < 2; b++) {
                ImGui::TableSetColumnIndex((int)b + 1);
                if (b == cur) ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, IM_COL32(40, 90, 50, 90));
                const unsigned v = b ? r.bank1[i] : r.bank0[i];
                const unsigned pv = b ? p.bank1[i] : p.bank0[i];
                ImGui::PushID((int)b);
                unsigned nv = 0;
                if (hexField("##v", v, 8, s.halted(), hp && s.halted() && v != pv, nv)) {
                    char nm[16];
                    std::snprintf(nm, sizeof nm, "r%d (bank %u)", i, b);
                    setReg(s, target, regRiscBank((int)b, i), nv, nm);
                }
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ---- disassembly ---------------------------------------------------------------------------------------------

struct BpInfo {
    bool set = false, enabled = false;
};

BpInfo bpAt(DebugSession& s, int target, unsigned addr) {
    BpInfo b;
    for (const DebugBreakpoint& x : s.breakpoints())
        if (x.target == target && x.addr == addr) {
            b.set = true;
            b.enabled = x.enabled;
        }
    return b;
}

void toggleBp(DebugSession& s, int target, unsigned addr) {
    bool had = s.hasBreakpoint(target, addr);
    bool now = s.toggleBreakpoint(target, addr);
    if (!had && !now) setStatus("Could not set the breakpoint (the core's table is full, or the debugger is not attached)", true);
    else setStatus(now ? "Breakpoint set" : "Breakpoint removed", false);
}

void gotoAddr(TabState& t, unsigned a) {
    a &= 0x00FFFFFEu;
    t.top = a;
    t.topValid = true;
    t.follow = false;
    t.cursor = a;
    t.haveCursor = true;
    t.gen++;   // a walk still in flight for this tab no longer applies
    t.wheelUp = 0;
}

// A finished walk moves its tab's top (unless the tab jumped elsewhere, or the core changed, meanwhile).
void pollNav(DebugSession& s) {
    unsigned gens[VJ_DBG_NUM_TARGETS];
    for (int i = 0; i < VJ_DBG_NUM_TARGETS; i++) gens[i] = g.t[i].gen;
    NavTracker::Applied a;
    if (!g.nav.apply(s, gens, a)) return;
    g.t[a.tab].top = a.addr;
    g.t[a.tab].topValid = true;
}

void postBack(DebugSession& s, int target, TabState& t, unsigned pc, int lines) {
    g.nav.back(s, target, t.gen, pc, lines);
    pollNav(s);   // inline the answer is already there; threaded it arrives on a later frame
}

void postPrev(DebugSession& s, int target, TabState& t, unsigned from, int steps) {
    g.nav.prev(s, target, t.gen, from, steps);
    pollNav(s);
}

// ---- source lines (#1313) -----------------------------------------------------------------------------------------

// Matches the rows against the listing when either changed.  Pure UI-thread work on bytes the rows already carry: the
// code is found by its bytes, so GPU / DSP code copied into local RAM resolves like code that runs where it was linked.
void syncSource(const DebugSession& s, TabState& t) {
    const ListingStore& ls = s.listing();
    if (ls.empty()) {
        t.src.clear();
        t.srcRows.clear();
        t.srcGen = ls.generation();
        return;
    }
    std::vector<CodeRow> rows;
    rows.reserve(t.rows.size());
    for (const DisasmLine& L : t.rows) rows.push_back({L.addr, L.len != 0 ? L.bytes : std::string()});
    const bool same = t.srcGen == ls.generation() && t.src.size() == rows.size() && rows.size() == t.srcRows.size() &&
                      std::equal(rows.begin(), rows.end(), t.srcRows.begin(),
                                 [](const CodeRow& a, const CodeRow& b) { return a.addr == b.addr && a.hex == b.hex; });
    if (same) return;
    t.src = ls.listing().matchRows(rows);
    t.srcRows.swap(rows);
    t.srcGen = ls.generation();
}

const SourceHit* hitAt(const TabState& t, unsigned addr) {
    for (size_t i = 0; i < t.rows.size() && i < t.src.size(); i++)
        if (t.rows[i].addr == addr) return &t.src[i];
    return nullptr;
}

// "game.s:42  move.l  (a0)+,(a1)+": the line's place and its text without the indent.
std::string sourceLabel(const SourceListing& l, const SourceHit& h) {
    const SourceLine* line = l.lineOf(h);
    if (!line) return std::string();
    const size_t first = line->text.find_first_not_of(' ');
    return l.where(*line) + "  " + (first == std::string::npos ? std::string() : line->text.substr(first));
}

// Where a row's source label goes: drawn when it fits whole or at least twelve characters of it do (the rest is cut at
// the edge), and `clipped` whenever any of it is cut or left out, so the row's tooltip shows the whole line.
struct SourceFit {
    bool drawn = false;
    bool clipped = false;
};
SourceFit fitSource(float x, float labelW, float charW, float width) {
    SourceFit f;
    if (labelW <= 0.0f) return f;
    f.drawn = x + std::min(labelW, charW * 12.0f) < width;
    f.clipped = x + labelW > width;
    return f;
}

float sourceContextHeight() { return ImGui::GetTextLineHeightWithSpacing() * 8.0f + ImGui::GetStyle().WindowPadding.y * 2.0f; }

// The source around the selected row (else the program counter): the line that emitted it and three either side, from
// the same file.
void drawSourceContext(const DebugSession& s, int target, const TabState& t, float height) {
    const SourceListing& l = s.listing().listing();
    ImGui::BeginChild("##src", ImVec2(0, height), ImGuiChildFlags_Borders);
    const bool havePc = t.haveRegs;
    const unsigned pc = havePc ? pcOf(target, t) : 0;
    unsigned focus = 0;
    const SourceHit* h = nullptr;
    const char* what = "";
    if (t.haveCursor && (h = hitAt(t, t.cursor)) != nullptr) {
        focus = t.cursor;
        what = "selected";
    } else if (havePc && (h = hitAt(t, pc)) != nullptr) {
        focus = pc;
        what = "PC";
    }
    const SourceLine* line = h ? l.lineOf(*h) : nullptr;
    if (!line) {
        if (h && h->more)
            ui::hint("$%06X: this code's first word is in more than %u places in the listing", focus,
                     SourceListing::kMaxPlaces);
        else if (h && h->candidates > 1)
            ui::hint("$%06X: the same code is in %u places in the listing", focus, h->candidates);
        else if (h)
            ui::hint("$%06X is not code from %s", focus, s.listing().sourcePath().c_str());
        else
            ui::hint("Select a row for its source line (%s)", s.listing().status().c_str());
        ImGui::EndChild();
        return;
    }
    ImGui::TextColored(kGreen, "%s", l.where(*line).c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("%s $%06X%s", what, focus, line->expanded ? "  (macro expansion)" : "");
    const size_t at = (size_t)(line - l.lines().data());
    // Up to three lines of the same file before and after, fewer in a short panel (an include in between is skipped).
    const int fit = (int)(ImGui::GetContentRegionAvail().y / ImGui::GetTextLineHeightWithSpacing()) - 1;
    const size_t span = (size_t)std::clamp(fit / 2, 0, 3);
    std::vector<size_t> show;
    for (size_t i = at, n = 0; i-- > 0 && n < span;)
        if (l.lines()[i].file == line->file) show.insert(show.begin(), i), n++;
    show.push_back(at);
    for (size_t i = at + 1, n = 0; i < l.lines().size() && n < span; i++)
        if (l.lines()[i].file == line->file) show.push_back(i), n++;
    for (size_t i : show) {
        const SourceLine& sl = l.lines()[i];
        char num[16];
        std::snprintf(num, sizeof num, "%5u%c ", (unsigned)sl.line, sl.expanded ? '+' : ' ');
        if (i == at) ImGui::TextColored(kYellow, "%s%s", num, sl.text.c_str());
        else ImGui::TextDisabled("%s%s", num, sl.text.c_str());
    }
    ImGui::EndChild();
}

void drawDisasm(DebugSession& s, int target, TabState& t, float height) {
    ImGui::BeginChild("##dis", ImVec2(0, height), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float pitch = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y;
    const float cw = ImGui::CalcTextSize("0").x;
    const float width = ImGui::GetContentRegionAvail().x;
    int n = (int)std::floor(ImGui::GetContentRegionAvail().y / pitch);
    n = std::max(n, 4);
    const bool havePc = t.haveRegs;
    const unsigned pc = havePc ? pcOf(target, t) : 0;
    pollNav(s);

    // Mouse wheel scrolls by instructions (variable-length code: walk, do not index).  Down reads the published rows;
    // up walks backwards on the emulation thread (one job at a time, the steps meanwhile add up).
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsWindowHovered() && io.MouseWheel != 0.0f) {
        t.wheel += io.MouseWheel * 3.0f;
        int whole = (int)t.wheel;
        t.wheel -= (float)whole;
        if (whole != 0 && t.topValid) {
            t.follow = false;
            if (whole > 0) {
                t.wheelUp += (unsigned)whole;
                if (!g.nav.prevOutstanding(target)) t.gen++;   // a follow-PC walk in flight must not jump the top back
            } else if (!t.rows.empty() && t.rows[0].addr == t.top) {   // only from rows that answer this top
                t.top = t.rows[std::min((size_t)-whole, t.rows.size() - 1)].addr;
                t.gen++;   // a walk still in flight no longer applies
                t.wheelUp = 0;
            }
        }
    }
    if (t.wheelUp && t.topValid && g.nav.free()) {
        const unsigned steps = t.wheelUp;
        t.wheelUp = 0;
        postPrev(s, target, t, t.top, (int)steps);
    }
    if (!t.topValid && g.nav.free()) postBack(s, target, t, pc, 4);   // draws no rows until it returns

    // Ask for the listing at the top and adopt the answer; true when t.rows answer exactly this top and size.
    t.nRows = (unsigned)n;
    auto syncRows = [&]() -> bool {
        g.feed.want(s, target, t.top, t.topValid ? t.nRows : 0);
        s.wakeViews();
        g.feed.update(s);
        const bool cur = t.topValid && g.feed.rowsFor(target, t.top, t.nRows);
        if (cur && t.rowsGenSeen != g.feed.rowsGen()) {
            t.rows = g.feed.rows();
            t.rowsGenSeen = g.feed.rowsGen();
        }
        return cur;
    };
    bool current = syncRows();

    if (!t.follow) t.followPc = ~0u;
    if (t.follow && havePc && pc != ~0u && current) {
        bool visible = false;
        for (int i = 0; i < n - 1 && i < (int)t.rows.size(); i++)
            if (t.rows[(size_t)i].addr == pc) visible = true;
        if (visible) t.followPc = ~0u;
        else if (t.followPc != pc && g.nav.free()) {
            t.followPc = pc;   // once per pc: a pc the listing cannot show would otherwise walk every frame
            postBack(s, target, t, pc, std::min(4, n / 4));
            syncRows();        // inline the new top is known now: the listing is current in this very frame
        }
    }
    t.lastPc = pc;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 colText = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 colDim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 colPcBg = IM_COL32(220, 170, 30, 70);
    const float gutter = pitch * 1.3f;
    const float xAddr = gutter;
    const float xBytes = xAddr + cw * 8.5f;
    const float xText = xBytes + cw * 17.0f;
    const bool temp = g.ctl && g.ctl->temp().active() && g.ctl->temp().target() == target;
    // Names from the program's symbols (the content, a .cof beside it, or one loaded in the Symbols window): a label
    // takes the place of the instruction's bytes on the line it names, and an operand that is a label gets its name.
    const SymbolStore& sym = s.symbols();
    const bool named = !sym.empty();
    const ImU32 colLabel = ImGui::GetColorU32(kGreen);
    // Source lines from the listing, right of the instruction.
    syncSource(s, t);
    const SourceListing& listing = s.listing().listing();
    const ImU32 colSource = ImGui::GetColorU32(ImVec4(0.45f, 0.8f, 0.85f, 1.0f));

    for (int i = 0; i < (int)t.rows.size(); i++) {
        const DisasmLine& L = t.rows[(size_t)i];
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool isPc = havePc && L.addr == pc;
        const bool sel = t.haveCursor && t.cursor == L.addr;
        const BpInfo bp = bpAt(s, target, L.addr);
        if (isPc) dl->AddRectFilled(p, ImVec2(p.x + width, p.y + pitch - 1.0f), colPcBg);
        ImGui::PushID(i);
        ImGui::Selectable("##row", sel, ImGuiSelectableFlags_None, ImVec2(width, pitch - ImGui::GetStyle().ItemSpacing.y));
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            if (io.MousePos.x < p.x + gutter) toggleBp(s, target, L.addr);
            else {
                t.cursor = L.addr;
                t.haveCursor = true;
            }
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            t.cursor = L.addr;
            t.haveCursor = true;
        }
        if (ImGui::BeginPopupContextItem("##ctx")) {
            ImGui::Text("$%06X", L.addr);
            ImGui::Separator();
            if (ImGui::MenuItem(bp.set ? "Remove breakpoint" : "Set breakpoint")) toggleBp(s, target, L.addr);
            if (ImGui::MenuItem("Run to here", nullptr, false, s.halted())) g.ctl->runTo(target, L.addr);
            if (ImGui::MenuItem("Set PC here", nullptr, false, s.halted() && !isPc))
                setReg(s, target, target == VJ_DBG_TARGET_M68K ? VJ_DBG_REG_68K_PC : VJ_DBG_REG_RISC_PC, L.addr, "PC");
            if (ImGui::MenuItem("Start the listing here")) gotoAddr(t, L.addr);
            if (ImGui::MenuItem("Copy address")) {
                char b[16];
                std::snprintf(b, sizeof b, "%06X", L.addr);
                ImGui::SetClipboardText(b);
            }
            ImGui::EndPopup();
        }
        const Symbol* label = named ? sym.at(L.addr) : nullptr;
        const std::string text = named && L.len != 0 ? sym.annotate(L.text) : L.text;
        const SourceHit* hit = (size_t)i < t.src.size() ? &t.src[(size_t)i] : nullptr;
        const std::string source = hit && hit->found() ? sourceLabel(listing, *hit) : std::string();
        const float textW = ImGui::CalcTextSize(text.c_str()).x;
        const float xSource = std::max(xText + cw * 32.0f, xText + textW + cw * 2.0f);
        const SourceFit fit = fitSource(xSource, source.empty() ? 0.0f : ImGui::CalcTextSize(source.c_str()).x, cw, width);
        if (ImGui::IsItemHovered() && (label || xText + textW > width || fit.clipped ||
                                       (hit && (hit->candidates > 1 || hit->more)))) {
            ui::beginWrappedTooltip();
            if (label) ImGui::TextColored(kGreen, "%s:", label->name.c_str());
            ImGui::Text("$%06X  %s", L.addr, L.bytes.c_str());
            ImGui::TextUnformatted(text.c_str());
            if (!source.empty()) ImGui::TextColored(ImVec4(0.45f, 0.8f, 0.85f, 1.0f), "%s", source.c_str());
            else if (hit && hit->more)
                ImGui::TextDisabled("This code's first word is in more than %u places in the listing", SourceListing::kMaxPlaces);
            else if (hit && hit->candidates > 1) ImGui::TextDisabled("The same code is in %u places in the listing", hit->candidates);
            ui::endWrappedTooltip();
        }
        ImGui::PopID();

        const float cy = p.y + (pitch - ImGui::GetStyle().ItemSpacing.y) * 0.5f;
        const float r = pitch * 0.32f;
        if (bp.set) {
            if (bp.enabled) dl->AddCircleFilled(ImVec2(p.x + gutter * 0.5f, cy), r, IM_COL32(230, 60, 60, 255));
            else dl->AddCircle(ImVec2(p.x + gutter * 0.5f, cy), r, IM_COL32(230, 60, 60, 255), 12, 1.5f);
        } else if (temp && g.ctl->temp().addr() == L.addr) {
            dl->AddRectFilled(ImVec2(p.x + gutter * 0.5f - r, cy - r), ImVec2(p.x + gutter * 0.5f + r, cy + r),
                              IM_COL32(255, 150, 60, 255));
        } else if (isPc) {
            const float x = p.x + gutter * 0.5f;
            dl->AddTriangleFilled(ImVec2(x - r, cy - r), ImVec2(x - r, cy + r), ImVec2(x + r, cy), IM_COL32(255, 215, 60, 255));
        }
        char a[16];
        std::snprintf(a, sizeof a, "$%06X", L.addr);
        dl->AddText(ImVec2(p.x + xAddr, p.y), isPc ? colText : colDim, a);
        if (label) {
            std::string name = label->name + ":";
            if (name.size() > 16) name = name.substr(0, 14) + "..";
            dl->AddText(ImVec2(p.x + xBytes, p.y), colLabel, name.c_str());
        } else {
            std::string bytes = L.bytes;
            if (bytes.size() > 14) bytes = bytes.substr(0, 14) + "..";
            dl->AddText(ImVec2(p.x + xBytes, p.y), colDim, bytes.c_str());
        }
        dl->AddText(ImVec2(p.x + xText, p.y), L.len != 0 ? colText : colDim, text.c_str());
        if (fit.drawn) dl->AddText(ImVec2(p.x + xSource, p.y), colSource, source.c_str());
    }
    ImGui::EndChild();
}

// ---- breakpoint list --------------------------------------------------------------------------------------------

void drawBreakpoints(DebugSession& s, float height) {
    const auto& bps = s.breakpoints();
    ImGui::Text("Breakpoints (%d)", (int)bps.size());
    ImGui::SameLine();
    const int tab = g.tab;
    TabState& t = g.t[tab];
    // (A breakpoint already at the cursor is removed with it.)
    const bool addOk = t.haveCursor;
    ImGui::BeginDisabled(!addOk);
    if (ImGui::SmallButton("Add at cursor") && addOk) toggleBp(s, tab, t.cursor);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(bps.empty());
    if (ImGui::SmallButton("Remove all")) s.clearBreakpoints();
    ImGui::EndDisabled();
    ImGui::BeginChild("##bps", ImVec2(0, height), ImGuiChildFlags_Borders);
    if (bps.empty()) ui::hint("Click the margin beside an instruction, or right-click it.");
    // The list can change under the loop (remove): walk a copy.
    std::vector<DebugBreakpoint> copy = bps;
    for (size_t i = 0; i < copy.size(); i++) {
        const DebugBreakpoint& b = copy[i];
        ImGui::PushID((int)i);
        bool en = b.enabled;
        if (ImGui::Checkbox("##en", &en)) s.setBreakpointEnabled(b.target, b.addr, en);
        ImGui::SameLine();
        char lbl[48];
        std::snprintf(lbl, sizeof lbl, "%s  $%06X", targetName(b.target), b.addr);
        if (ImGui::Selectable(lbl, false, ImGuiSelectableFlags_None, ImVec2(ui::em(12), 0))) {
            g.wantTab = b.target;
            gotoAddr(g.t[b.target], b.addr);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show in the listing");
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) s.removeBreakpoint(b.target, b.addr);
        if (!b.symbol.empty()) {   // the label it is tied to: where it goes after a rebuild
            ImGui::SameLine();
            ImGui::TextColored(kGreen, "%s", DebugSession::boundName(b.symbol, b.symbolOffset).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Follows this symbol when the program is rebuilt and reloaded");
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
}

// ---- the watchpoint ---------------------------------------------------------------------------------------------

float watchRowHeight() { return ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeightWithSpacing(); }

void setWatchFromRow(DebugSession& s) {
    uint32_t a = 0;
    unsigned h = 0;
    if (!s.symbols().resolve(g.watchBuf, a)) {
        if (!parseHex(g.watchBuf, h, true)) {
            setStatus("Not an address or a symbol", true);
            return;
        }
        a = h;
    }
    if (s.setWatch(a, kWatchLens[g.watchLen], kWatchKinds[g.watchKind])) setStatus("Watchpoint set", false);
    else setStatus("Could not set the watchpoint (the range leaves the bus, or a gdb client holds the one slot)", true);
}

void drawWatch(DebugSession& s) {
    const DebugWatch& w = s.watch();
    const bool ok = s.watchSupported();
    ImGui::BeginDisabled(!ok);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Watch");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ui::fitWidth(0.26f, 8.0f, 14.0f));
    const bool enter = ImGui::InputTextWithHint("##watchaddr", "$address or symbol", g.watchBuf, sizeof g.watchBuf,
                                                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ui::em(7));
    ImGui::Combo("##watchlen", &g.watchLen, kWatchLenNames, (int)(sizeof kWatchLens / sizeof kWatchLens[0]));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ui::em(10));
    ImGui::Combo("##watchkind", &g.watchKind, kWatchKindNames, 3);
    ImGui::SameLine();
    if (ImGui::Button("Set##watch") || enter) setWatchFromRow(s);
    ImGui::SameLine();
    ImGui::BeginDisabled(!w.set);
    if (ImGui::Button("Clear##watch")) {
        s.clearWatch();
        setStatus("Watchpoint cleared", false);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!ok) {
        ui::hint("This core has no memory watchpoint.");
    } else if (w.set) {
        const std::string name = DebugSession::boundName(w.symbol, w.symbolOffset);
        ImGui::TextColored(kYellow, "Halts when the 68000 %s $%06X%s%s  (%u byte%s)", w.kind == VJ_DBG_WATCH_READ ? "reads" : w.kind == VJ_DBG_WATCH_WRITE ? "writes" : "touches",
                           w.addr, name.empty() ? "" : "  ", name.c_str(), w.len, w.len == 1 ? "" : "s");
    } else {
        ui::hint("One watchpoint: halts when the 68000 touches the range. GPU, DSP and blitter accesses do not trigger it.");
    }
}

// ---- toolbar -------------------------------------------------------------------------------------------------------

bool button(const char* label, bool enabled, const char* tip) {
    ImGui::BeginDisabled(!enabled);
    bool c = ImGui::Button(label);
    ImGui::EndDisabled();
    if (tip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ui::beginWrappedTooltip(), ImGui::TextUnformatted(tip), ui::endWrappedTooltip();
    return c;
}

void drawBanner(DebugSession& s) {
    if (s.halted()) {
        const int ht = s.haltedTarget();
        ImGui::TextColored(kOrange, "HALTED");
        ImGui::SameLine();
        const bool watch = s.haltReason() == VJ_DBG_STOP_WATCHPOINT;   // that halt's address is the watched one
        ImGui::Text(watch ? "%s touched $%06X" : "%s at $%06X", targetName(ht), s.haltedPc());
        const std::string where = s.symbols().describe(s.haltedPc());
        if (!where.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(kGreen, "%s", where.c_str());
        }
        const char* why = stopReasonName(s.haltReason());
        if (*why) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", why);
        }
        if (g.tab != ht) {
            ImGui::SameLine();
            ImGui::TextDisabled("- looking at the %s", targetName(g.tab));
        }
        return;
    }
    ImGui::TextColored(kGreen, "Running");
    ImGui::SameLine();
    ui::hint("Registers refresh 10 times a second.  Break (F9) to inspect and edit.");
    for (int i = 0; i < VJ_DBG_NUM_TARGETS; i++)
        if (g.ctl->pending(i)) {
            const TabState& t = g.t[i];
            const bool stopped = i != VJ_DBG_TARGET_M68K && t.haveRegs && !(t.regs.ctrl & 1u);
            ui::coloredWrapped(kYellow, stopped ? (std::string("Break armed on the ") + targetName(i) +
                                                    ": it is stopped, the halt happens when the game starts it.").c_str()
                                                : (std::string("Break armed on the ") + targetName(i) + ".").c_str());
        }
}

void drawToolbar(DebugSession& s) {
    const int tab = g.tab;
    const bool halted = s.halted();
    const bool other = halted && s.haltedTarget() != tab;
    const bool risc = isRisc(tab);
    ui::Flow flow;
    if (button("Break  F9", s.enabled() && !halted, "Stop the machine at the next instruction of the processor on this tab.")) g.ctl->breakIn(tab);
    flow.next(ui::Flow::buttonW("Continue  F9"));
    if (button("Continue  F9", halted, "Resume everything.")) g.ctl->cont();
    // F10 steps the processor that is halted; on another tab the button does something different, so it says so.
    const std::string stepLabel = other ? std::string("Step ") + targetName(tab) : std::string("Step  F10");
    flow.next(ui::Flow::buttonW(stepLabel.c_str()));
    std::string stepTip = other ? std::string("The ") + targetName(s.haltedTarget()) + " is the one that is halted.  This resumes the machine and halts again at the " +
                                      targetName(tab) + "'s next instruction (F10 steps the " + targetName(s.haltedTarget()) + ")."
                                : std::string("Execute one instruction.");
    if (risc) stepTip += "  A taken JUMP/JR runs its delay slot as part of the same step: the slot is never a stop of its own.";
    if (button(stepLabel.c_str(), halted, stepTip.c_str())) g.ctl->stepIn(tab);
    flow.next(ui::Flow::buttonW("Step over"));
    const char* overTip = tab == VJ_DBG_TARGET_M68K
                              ? "Like Step, but a JSR, BSR or TRAP runs to the instruction after it (a temporary breakpoint; a breakpoint inside the call still stops)."
                              : "The GPU and DSP have no call instruction (a call is MOVE PC,Rn + JUMP), and a taken JUMP/JR runs its delay slot as part of the jump, so this is the same as Step.";
    if (button("Step over", halted, overTip)) g.ctl->stepOver(tab);
    flow.next(ui::Flow::buttonW("Run to cursor"));
    const TabState& t = g.t[tab];
    std::string runTip = "Resume until the selected line is reached (click a line first).";
    if (risc) runTip += "  The delay slot of a taken JUMP/JR is never reached as a stop, so a cursor there will not trigger.";
    if (button("Run to cursor", halted && t.haveCursor, runTip.c_str()) && t.haveCursor) g.ctl->runTo(tab, t.cursor);
}

void drawNav(DebugSession& s) {
    const int tab = g.tab;
    TabState& t = g.t[tab];
    ImGui::Checkbox("Follow PC", &t.follow);
    if (ImGui::IsItemHovered()) ui::beginWrappedTooltip(), ImGui::TextUnformatted("Keep the instruction about to run in view.  Scrolling or Go to turns it off."), ui::endWrappedTooltip();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Go to");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ui::fitWidth(0.3f, 8.0f, 16.0f));
    if (ImGui::InputTextWithHint("##goto", s.symbols().empty() ? "$address" : "$address or symbol", t.gotoBuf, sizeof t.gotoBuf,
                                 ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
        unsigned a = 0;
        uint32_t named = 0;
        if (s.symbols().resolve(t.gotoBuf, named)) {   // "main", "main+$12", or plain hex
            gotoAddr(t, named);
            setStatus("", false);
        } else if (parseHex(t.gotoBuf, a, true)) {
            gotoAddr(t, a);
            setStatus("", false);
        } else {
            setStatus(s.symbols().empty() ? "Not an address" : "Not an address or a symbol", true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("PC")) {
        t.follow = true;
        t.lastPc = ~0u;
        t.followPc = ~0u;
        t.topValid = false;
        t.gen++;
    }
    if (ImGui::IsItemHovered()) ui::beginWrappedTooltip(), ImGui::TextUnformatted("Back to the program counter, and follow it."), ui::endWrappedTooltip();
}

void drawWindow(DebugSession& s) {
    ui::nextWindow(74, 46, 54, 30);
    if (!ui::beginWindow("CPU debugger", &g.open)) {
        ui::keepOnScreen();
        releaseFeed(s);   // collapsed: no requests, no cost
        ImGui::End();
        return;
    }
    ui::keepOnScreen();
    if (!s.enabled()) {
        releaseFeed(s);
        ui::hint("%s", s.disabledReason().c_str());
        ImGui::End();
        return;
    }
    if (!g.ctl) g.ctl = std::make_unique<CpuControl>(s);
    if (!s.attached()) g.ctl->forget();   // a Detach (or hardcore) cleared the core: no temporary breakpoint, nothing pending
    s.symbols().ensure();   // the labels: read once per program (and again after a rebuild); nothing when there are none
    s.listing().ensure();   // the source lines (#1313): a listing picked by hand, or a .lst / .prn beside the program

    drawBanner(s);
    drawToolbar(s);
    drawNav(s);
    if (!g.ctl->note().empty()) ui::coloredWrapped(kYellow, g.ctl->note().c_str());

    if (ImGui::BeginTabBar("##cputabs")) {
        static const char* const labels[VJ_DBG_NUM_TARGETS] = {"68000###t0", "GPU###t1", "DSP###t2"};
        static const char* const haltedLabels[VJ_DBG_NUM_TARGETS] = {"68000 *###t0", "GPU *###t1", "DSP *###t2"};
        for (int i = 0; i < VJ_DBG_NUM_TARGETS; i++) {
            ImGuiTabItemFlags f = ImGuiTabItemFlags_None;
            if (g.wantTab == i) f |= ImGuiTabItemFlags_SetSelected;
            const bool here = s.halted() && s.haltedTarget() == i;
            if (ImGui::BeginTabItem(here ? haltedLabels[i] : labels[i], nullptr, f)) {
                g.tab = i;
                ImGui::EndTabItem();
            }
        }
        g.wantTab = -1;
        ImGui::EndTabBar();
    }

    const int tab = g.tab;
    TabState& t = g.t[tab];
    syncCore(s);
    g.feed.want(s, tab, t.top, t.topValid ? t.nRows : 0);
    s.wakeViews();   // the requests are set: inline they are filled now, threaded one fill is posted
    g.feed.update(s);
    const bool mine = g.feed.regsTarget() == tab;   // the adopted registers are this tab's
    if (mine) {
        t.haveRegs = g.feed.haveRegs();
        if (t.haveRegs) t.regs = g.feed.regs();
    }
    if (!g.feed.answered() || (!mine && !t.haveRegs)) {
        ui::hint("Reading registers...");   // the first answer (or this tab's) is on its way
        ImGui::End();
        return;
    }
    if (!t.haveRegs) {
        ui::hint("The core did not return the %s registers.", targetName(tab));
        ImGui::End();
        return;
    }

    const float bpH = ImGui::GetTextLineHeightWithSpacing() * 5.0f + ImGui::GetStyle().WindowPadding.y * 2.0f;
    const float footer = ImGui::GetTextLineHeightWithSpacing() * 1.4f;
    if (ImGui::BeginTable("##cpubody", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("regs", ImGuiTableColumnFlags_WidthFixed, ui::em(tab == VJ_DBG_TARGET_M68K ? 26.0f : 25.0f));
        ImGui::TableSetupColumn("code", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        const float bodyH = std::max(ui::em(10), ImGui::GetContentRegionAvail().y - footer);
        ImGui::BeginChild("##regs", ImVec2(0, bodyH));
        if (tab == VJ_DBG_TARGET_M68K) draw68kRegs(s, t);
        else drawRiscRegs(s, tab, t);
        ImGui::EndChild();
        ImGui::TableSetColumnIndex(1);
        ImGui::BeginChild("##code", ImVec2(0, bodyH));
        const float line = ImGui::GetTextLineHeightWithSpacing();
        const float codeH = bodyH - bpH - watchRowHeight() - line * 2.0f;
        // The source panel takes what the listing can spare above a dozen rows, and stays away when that is under four
        // lines: the disassembly (with its per-row source) comes first in a small window.
        float srcH = s.listing().empty() ? 0.0f : std::min(sourceContextHeight(), codeH - line * 12.0f);
        if (srcH < line * 4.0f) srcH = 0.0f;
        drawDisasm(s, tab, t, std::max(ui::em(8), codeH - srcH));
        if (srcH > 0.0f) drawSourceContext(s, tab, t, srcH);
        drawBreakpoints(s, bpH);
        drawWatch(s);
        ImGui::EndChild();
        ImGui::EndTable();
    }
    if (!g.status.empty()) {
        if (g.statusErr) ui::coloredWrapped(kRed, g.status.c_str());
        else ui::hint("%s", g.status.c_str());
    } else if (!s.halted()) {
        ui::hint("Edits and stepping are available while the machine is halted.");
    }
    ImGui::End();
}

}  // namespace

bool& cpuWindowOpen() { return g.open; }

namespace cpu_test {
bool haveRegs() { return g.t[g.tab].haveRegs; }
size_t rowCount() { return g.t[g.tab].rows.size(); }
// What a margin click / the context menu's item / "Add at cursor" run (the greyed controls cannot be clicked headless).
void toggleBreakpoint(DebugSession& s, int target, unsigned addr) { toggleBp(s, target, addr); }
// What the Go to box and the watchpoint row's Set button run.
bool gotoText(DebugSession& s, const std::string& text) {
    uint32_t a = 0;
    if (!s.symbols().resolve(text, a)) return false;
    gotoAddr(g.t[g.tab], a);
    return true;
}
unsigned listingTop() { return g.t[g.tab].top; }
void sourceFit(float x, float labelW, float charW, float width, bool& drawn, bool& tooltip) {
    const SourceFit f = fitSource(x, labelW, charW, width);
    drawn = f.drawn;
    tooltip = f.clipped;
}
std::string sourceAt(const DebugSession& s, unsigned addr) {
    const SourceHit* h = hitAt(g.t[g.tab], addr);
    return h && h->found() ? sourceLabel(s.listing().listing(), *h) : std::string();
}
void setWatch(DebugSession& s, const std::string& where, int lenIndex, int kindIndex) {
    std::snprintf(g.watchBuf, sizeof g.watchBuf, "%s", where.c_str());
    g.watchLen = lenIndex;
    g.watchKind = kindIndex;
    setWatchFromRow(s);
}
const std::string& status() { return g.status; }
bool statusIsError() { return g.statusErr; }
}  // namespace cpu_test

void showCpuAt(DebugSession& s, int target, unsigned addr) {
    if (target < 0 || target >= VJ_DBG_NUM_TARGETS) return;
    syncCore(s);   // (a new core's reset must not undo the jump that follows)
    g.open = true;
    g.wantTab = target;
    g.tab = target;
    gotoAddr(g.t[target], addr);
}

void registerCpuTools(DebugSession& s) {
    DebugTool cpu;
    cpu.id = "cpu";
    cpu.label = "CPU debugger...";
    cpu.shortcut = "F9 / F10";
    cpu.isOpen = [] { return g.open; };
    cpu.toggle = [] { g.open = !g.open; };
    s.registerTool(cpu);
    s.views().setDisasm(&disasmRows);   // the listing is built on the emulation thread (Musashi for the 68000)
    if (g.hooked) return;   // one session per process; the hooks are added once
    g.hooked = true;
    g.ctl = std::make_unique<CpuControl>(s);
    s.ownsBreakAt = [](int target, unsigned pc) { return g.ctl && g.ctl->ownsHaltAt(target, pc); };   // run to cursor / step over are ours, not gdb's
    s.onHaltUi.push_back([&s](int target, unsigned pc, int reason) {
        if (!g.ctl) g.ctl = std::make_unique<CpuControl>(s);
        g.ctl->onHalt(target, pc, reason);
        for (TabState& t : g.t) {
            t.prev = t.regs;
            t.havePrev = t.haveRegs;
            t.followPc = ~0u;
        }
        s.requestRefresh();   // the registers changed: the window re-reads at once
        if (target < 0 || target >= VJ_DBG_NUM_TARGETS) return;
        g.wantTab = target;
        g.tab = target;
        if (reason != VJ_DBG_STOP_STEP) {
            g.open = true;          // a breakpoint or a Break: bring the window up
            g.t[target].follow = true;
        }
        g.t[target].lastPc = ~0u;
        setStatus("", false);
    });
    s.onForcedClose.push_back([&s](const char* why) {
        // A reload of the same program keeps the window where it is: the new core's registers and listing arrive through
        // the views' epoch (syncCore above), and the breakpoint list is the session's.
        if (!why || std::strcmp(why, "reload") != 0) g.open = false;
        g.feed.release(s);
        if (g.ctl) g.ctl->forget();
        for (TabState& t : g.t) {
            t.haveRegs = t.havePrev = false;
            t.rows.clear();
            t.topValid = false;
        }
    });
}

namespace {

// Developer aid (not a user feature): VJ_CPU_DEV=break[:gpu|:dsp][:bp=HEX[,HEX]] opens the window about 90 UI
// frames after a game starts and breaks into it, optionally with breakpoints set -- so a screenshot of the
// halted window can be taken from a windowed run without synthesising key presses.
void devHook(DebugSession& s) {
    static const char* const env = std::getenv("VJ_CPU_DEV");
    static int frames = 0;
    static bool done = false;
    if (!env || done || !s.enabled()) return;
    if (++frames < 90) return;
    done = true;
    int target = VJ_DBG_TARGET_M68K;
    if (std::strstr(env, ":gpu")) target = VJ_DBG_TARGET_GPU;
    else if (std::strstr(env, ":dsp")) target = VJ_DBG_TARGET_DSP;
    if (const char* bp = std::strstr(env, ":bp=")) {
        for (const char* p = bp + 4; *p;) {
            char* end = nullptr;
            unsigned long a = std::strtoul(p, &end, 16);
            if (end == p) break;
            s.addBreakpoint(target, (unsigned)a);
            p = *end == ',' ? end + 1 : end;
        }
    }
    g.open = true;
    g.wantTab = target;
    g.tab = target;
    if (!g.ctl) g.ctl = std::make_unique<CpuControl>(s);
    g.ctl->breakIn(target);
}

}  // namespace

void drawCpuTools(DebugSession& s) {
    devHook(s);
    if (!g.open) {
        releaseFeed(s);
        return;
    }
    drawWindow(s);
}

}  // namespace vj
