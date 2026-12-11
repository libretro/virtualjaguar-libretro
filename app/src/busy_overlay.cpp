// The busy frame's words and buttons: see busy_overlay.h.
#include "busy_overlay.h"

#include "imgui.h"
#include "imgui_impl_opengl3.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <string>

namespace vj {

namespace {

// Restores the app's ImGui context however frame() leaves.
struct ContextSwap {
    ImGuiContext* prev;
    explicit ContextSwap(ImGuiContext* c) : prev(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(c); }
    ~ContextSwap() { ImGui::SetCurrentContext(prev); }
};

std::string capitalized(std::string s) {
    if (!s.empty() && s[0] >= 'a' && s[0] <= 'z') s[0] = (char)(s[0] - 'a' + 'A');
    return s;
}

void centeredText(const std::string& text, ImU32 color, float wrap) {
    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 size = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap);
    if (size.x < avail) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - size.x) * 0.5f);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

}  // namespace

bool BusyOverlay::init(const char* glslVersion, float uiScale) {
    if (ctx_) return true;
    ImGuiContext* created = ImGui::CreateContext();   // its own font atlas
    if (!created) return false;
    {
        ContextSwap swap(created);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        ImGui::StyleColorsDark();
        ImGuiStyle& st = ImGui::GetStyle();
        const float scale = uiScale >= 0.5f ? uiScale : 1.0f;
        st.ScaleAllSizes(scale);
        st.FontScaleDpi = scale;
        st.FontSizeBase = 15.0f;
        st.WindowRounding = 6.0f * scale;
        st.FrameRounding = 4.0f * scale;
        io.Fonts->AddFontDefaultVector();
        rendererUp_ = ImGui_ImplOpenGL3_Init(glslVersion);
    }
    if (!rendererUp_) {
        ImGui::DestroyContext(created);
        return false;
    }
    ctx_ = created;
    return true;
}

void BusyOverlay::shutdown() {
    if (!ctx_) return;
    {
        ContextSwap swap(ctx_);
        if (rendererUp_) ImGui_ImplOpenGL3_Shutdown();
        rendererUp_ = false;
    }
    ImGui::DestroyContext(ctx_);
    ctx_ = nullptr;
}

void BusyOverlay::reset() {
    pointerArmed_ = escArmed_ = escDown_ = quitArmed_ = false;
    lastAt_ = 0;
    seenNs_ = SDL_GetTicksNS();   // presses queued before the wait began are not for the busy frame
}

BusyOverlay::Action BusyOverlay::frame(SDL_Window* window, const BusyStatus::View& view, double waited) {
    if (!ctx_ || !window) return Action::None;
    int w = 0, h = 0, pw = 0, ph = 0;
    SDL_GetWindowSize(window, &w, &h);
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
    if (w <= 0 || h <= 0 || pw <= 0 || ph <= 0) return Action::None;

    ContextSwap swap(ctx_);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DisplayFramebufferScale = ImVec2((float)pw / (float)w, (float)ph / (float)h);
    io.DeltaTime = lastAt_ > 0 && waited > lastAt_ ? (float)std::min(0.25, waited - lastAt_) : 1.0f / 60.0f;
    lastAt_ = waited;

    // The pointer and Escape, from SDL's state.  Whatever was held when the wait began (the click or key that started
    // it) is ignored until it has been released once.
    float mx = 0, my = 0;
    const SDL_MouseButtonFlags buttons = SDL_GetMouseState(&mx, &my);
    const bool focused = SDL_GetMouseFocus() == window;
    const bool left = (buttons & SDL_BUTTON_LMASK) != 0;
    if (!left) pointerArmed_ = true;
    // A press and its release can both land between two busy frames, which the state above never shows: the queued
    // presses (peeked, they stay queued for the app to drop) say so.
    const SDL_WindowID wid = SDL_GetWindowID(window);
    bool tap = false, escTap = false;
    float tx = 0, ty = 0;
    Uint64 newest = seenNs_;
    SDL_Event ev[32];
    int n = SDL_PeepEvents(ev, 32, SDL_PEEKEVENT, SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_BUTTON_DOWN);
    for (int i = 0; i < n; i++) {
        if (ev[i].button.timestamp <= seenNs_) continue;
        newest = std::max(newest, ev[i].button.timestamp);
        if (ev[i].button.button != SDL_BUTTON_LEFT || ev[i].button.windowID != wid) continue;
        tap = true;
        tx = ev[i].button.x;
        ty = ev[i].button.y;
    }
    n = SDL_PeepEvents(ev, 32, SDL_PEEKEVENT, SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_DOWN);
    for (int i = 0; i < n; i++) {
        if (ev[i].key.timestamp <= seenNs_) continue;
        newest = std::max(newest, ev[i].key.timestamp);
        if (ev[i].key.scancode == SDL_SCANCODE_ESCAPE && !ev[i].key.repeat && ev[i].key.windowID == wid) escTap = true;
    }
    seenNs_ = newest;
    if (tap && !left) {   // already released: the whole click, which ImGui spreads over two of its frames
        io.AddMousePosEvent(tx, ty);
        io.AddMouseButtonEvent(0, true);
        io.AddMouseButtonEvent(0, false);
    } else {
        io.AddMousePosEvent(focused ? mx : -FLT_MAX, focused ? my : -FLT_MAX);
        io.AddMouseButtonEvent(0, pointerArmed_ && focused && left);
    }
    int keys = 0;
    const bool* kb = SDL_GetKeyboardState(&keys);
    const bool esc = kb && SDL_SCANCODE_ESCAPE < keys && kb[SDL_SCANCODE_ESCAPE] && SDL_GetKeyboardFocus() == window;
    if (!esc) escArmed_ = true;
    const bool escPressed = (escArmed_ && esc && !escDown_) || (escTap && !esc);
    escDown_ = esc;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    Action action = Action::None;
    haveCancel_ = haveQuit_ = false;
    const float scale = ImGui::GetStyle().FontScaleDpi;
    const float width = std::min((float)w - 32.0f, 460.0f * scale);
    ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, (float)h * 0.5f + (float)std::min(w, h) * 0.1f + 16.0f * scale), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.0f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##busy", nullptr, flags)) {
        const float wrap = ImGui::GetContentRegionAvail().x;
        const ImU32 bright = IM_COL32(232, 234, 238, 255), dim = IM_COL32(155, 163, 178, 255),
                    warn = IM_COL32(240, 190, 90, 255);
        char num[64];
        if (view.active) {
            centeredText(view.what, bright, wrap);
            std::snprintf(num, sizeof num, view.stageSeconds >= 1.0 ? " (%.0f s)" : "", view.stageSeconds);
            centeredText(capitalized(view.stage) + num, dim, wrap);
        } else {
            centeredText("Waiting for the emulation thread", bright, wrap);
            std::snprintf(num, sizeof num, "%.0f s", waited);
            if (waited >= 1.0) centeredText(num, dim, wrap);
        }
        const double stuck = view.active ? view.stageSeconds : waited;
        if (view.active && view.cancelRequested) {
            centeredText(view.stageCancellable ? "Cancelling..."
                                               : "Cancelling: this step has to finish first.",
                         warn, wrap);
        } else if (stuck >= kExplainAfter) {
            centeredText("This step has not finished yet. If the game is on a network drive or a server, that may "
                         "have stopped answering; the step carries on by itself when it does.",
                         dim, wrap);
        }
        ImGui::Spacing();
        const bool offerCancel = view.active && view.canCancel && !view.cancelRequested;
        const bool offerQuit = view.active && view.cancelRequested ? view.cancelSeconds >= kQuitAfterCancel
                                                                    : stuck >= kQuitAfter;
        if (!offerQuit) quitArmed_ = false;
        const char* quitLabel = quitArmed_ ? "Quit now (unsaved progress is lost)" : "Quit Virtual Jaguar";
        float buttons = 0;
        const float pad = ImGui::GetStyle().FramePadding.x * 2.0f, gap = ImGui::GetStyle().ItemSpacing.x;
        if (offerCancel) buttons += ImGui::CalcTextSize("Cancel (Esc)").x + pad;
        if (offerQuit) buttons += ImGui::CalcTextSize(quitLabel).x + pad + (offerCancel ? gap : 0.0f);
        if (buttons > 0 && buttons < wrap) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (wrap - buttons) * 0.5f);
        if (offerCancel) {
            const bool clicked = ImGui::Button("Cancel (Esc)");
            haveCancel_ = true;
            cancelX_ = (ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f;
            cancelY_ = (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f;
            if (clicked || escPressed) action = Action::Cancel;
            if (offerQuit) ImGui::SameLine();
        }
        if (offerQuit) {
            const bool clicked = ImGui::Button(quitLabel);
            haveQuit_ = true;
            quitX_ = (ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f;
            quitY_ = (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f;
            if (clicked) {
                if (quitArmed_) action = Action::Quit;
                else quitArmed_ = true;
            }
        }
    }
    ImGui::End();
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return action;
}

bool BusyOverlay::testPress(SDL_Window* window, const char* which) {
    if (!ctx_ || !window || !which) return false;
    const std::string w = which;
    SDL_Event e;
    SDL_zero(e);
    if (w == "esc") {
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.windowID = SDL_GetWindowID(window);
        e.key.scancode = SDL_SCANCODE_ESCAPE;
        e.key.key = SDLK_ESCAPE;
        e.key.down = true;
    } else {
        const bool quit = w == "quit";
        if (quit ? !haveQuit_ : (w != "cancel" || !haveCancel_)) return false;
        e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        e.button.windowID = SDL_GetWindowID(window);
        e.button.button = SDL_BUTTON_LEFT;
        e.button.down = true;
        e.button.clicks = 1;
        e.button.x = quit ? quitX_ : cancelX_;
        e.button.y = quit ? quitY_ : cancelY_;
    }
    return SDL_PushEvent(&e);   // the timestamp is filled in: newer than anything frame() has looked at
}

}  // namespace vj
