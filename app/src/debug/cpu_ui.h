// The CPU debugger window (debug tools WP4): one window with three tabs -- 68000, GPU, DSP.  ImGui only;
// every decision (disassembly, flag decoding, step over, the temporary breakpoint) is in cpu_view.* and
// unit-tested.
//
// One window rather than three: the run controls (Break, Continue, Step, Step over, Run to cursor), the
// halted banner and the breakpoint list are shared by the three processors -- a halt stops the whole
// machine, and "step the GPU while the 68000 is parked" is a normal thing to do -- so splitting them would
// triplicate that chrome and the breakpoint table.  Each tab keeps its own view position, cursor and
// follow-PC setting.
//
// Wiring (App owns the call site):  debug.addProvider({registerCpuTools, drawCpuTools});
#pragma once

#include <cstddef>
#include <string>

namespace vj {

class DebugSession;

// Registers the Tools-menu entry "cpu" (replacing the greyed placeholder), the halt hooks that open the
// window and select the halted processor's tab, and closes the window when the session switches the tools off.
void registerCpuTools(DebugSession& s);

// Draws the window if it is open.  Also runs while the machine is halted (inside App::haltedFrame()).
void drawCpuTools(DebugSession& s);

// Test hooks: whether the tab being looked at has registers, and how many listing rows it holds.
namespace cpu_test {
bool haveRegs();
size_t rowCount();
void toggleBreakpoint(DebugSession& s, int target, unsigned addr);   // the action behind every breakpoint-adding control
const std::string& status();                                         // the window's status line, and whether it is an error
bool statusIsError();
bool gotoText(DebugSession& s, const std::string& text);              // the Go to box: an address or a symbol name
unsigned listingTop();                                               // where the listing of the tab being looked at starts
// The source line drawn beside the row at `addr` of the tab being looked at ("game.s:25  movei #BG,r1"), "" for none.
std::string sourceAt(const DebugSession& s, unsigned addr);
// A row's source label `labelW` wide at `x` in a list `width` wide: whether it is drawn, and whether the row's tooltip
// carries it (any of it cut or left out).
void sourceFit(float x, float labelW, float charW, float width, bool& drawn, bool& tooltip);
// The watchpoint row's Set button: `where` as typed, indices into its length (1, 2, 4, ...) and kind (w, r, rw) lists.
void setWatch(DebugSession& s, const std::string& where, int lenIndex, int kindIndex);
}  // namespace cpu_test

// Open state, for menu code that wants it directly.
bool& cpuWindowOpen();

// Opens the window on `target`'s tab with the disassembly at `addr` (for other tools: "disassemble here").
void showCpuAt(DebugSession& s, int target, unsigned addr);

}  // namespace vj
