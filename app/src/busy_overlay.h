// The words and buttons on the busy frame (App::busyFrame): what the app is waiting for, for how long, Cancel, and a
// last-resort Quit when a step has stopped answering.
//
// The busy frame runs on the UI thread from inside EmuThread::call() -- possibly in the middle of the app's own ImGui
// frame -- so it cannot draw with the app's ImGui context.  This owns a second, private context (its own font atlas and
// its own OpenGL renderer state) that is made current only for the duration of frame().  It has no platform backend:
// the pointer and Escape are read from SDL's state, which SDL_PumpEvents keeps current without dispatching anything.
#pragma once

#include "busy_status.h"

#include <cstdint>

struct ImGuiContext;
struct SDL_Window;

namespace vj {

class BusyOverlay {
public:
    enum class Action { None, Cancel, Quit };

    ~BusyOverlay() { shutdown(); }
    // After the app's own ImGui_ImplOpenGL3_Init, with its GL context current.  False: frame() draws nothing.
    bool init(const char* glslVersion, float uiScale);
    void shutdown();
    bool ready() const { return ctx_ != nullptr; }
    // A wait began (tick 0): forget what the pointer and Escape were doing and any half-made choice.
    void reset();
    // Builds the overlay for one busy frame and renders it into the bound framebuffer (the caller has cleared it and
    // set the viewport).  `waited` is how long the call() has blocked.  Returns what the user chose this frame.
    Action frame(SDL_Window* window, const BusyStatus::View& view, double waited);

    // Test hook (VJ_TEST_BUSY_PRESS): queues the SDL event a left click on "cancel" or "quit", or a press of "esc",
    // would queue, aimed at the button as last drawn.  False while that button is not on the frame.
    bool testPress(SDL_Window* window, const char* which);

    // After this long in one step the overlay explains itself and offers Quit.
    static constexpr double kExplainAfter = 4.0;
    static constexpr double kQuitAfter = 10.0;
    static constexpr double kQuitAfterCancel = 3.0;

private:
    ImGuiContext* ctx_ = nullptr;
    bool rendererUp_ = false;
    bool pointerArmed_ = false;   // the button that was down when the wait began has been released
    bool escArmed_ = false, escDown_ = false;
    bool quitArmed_ = false;      // Quit was clicked once: the next click means it
    double lastAt_ = 0;
    bool haveCancel_ = false, haveQuit_ = false;   // drawn on the last frame, and where (window points)
    float cancelX_ = 0, cancelY_ = 0, quitX_ = 0, quitY_ = 0;
    std::uint64_t seenNs_ = 0;           // queued presses up to this time have been looked at
};

}  // namespace vj
