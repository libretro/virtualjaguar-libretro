// The state the windowed recording UI keeps (record_ui.cpp), and the few helpers record_ui_selftest.cpp shares with it (#1261).
// Internal to src/record/; compiled only outside the Mac App Store edition.
#pragma once

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "record/ffmpeg_probe.h"
#include "record/install_hint.h"
#include "record/overlay_editor.h"
#include "record/overlay_store.h"
#include "record/record_presets.h"
#include "record/record_types.h"

namespace vj {

struct PresetEditor {
    bool open = false;
    bool isNew = false;
    std::string original;                // the user preset being edited ("" for a new one)
    char name[128] = {}, speed[64] = {}, extra[512] = {}, pixFmt[48] = {}, audioCodec[48] = {};
    rec::Preset p;                       // the numbers and choices
    std::vector<std::string> errors;     // from presetErrors and the store's own refusal, shown above the buttons
};

struct RecordUiState {
    // The ffmpeg job: find + probe + test the encoder (+ the other hardware encoders, a "sweep").  Inputs are copied in; the
    // thread writes `info` / `found` and then sets `done`.  The UI thread reads them only after seeing `done`.
    struct Job {
        std::thread th;
        // `cancel`: the sweep of the other hardware encoders gives way (a start only needs the chosen one).  `abort`: stop everything now
        // -- the app is quitting, or the answer is stale: the child in flight (a probe or an encoder test) is killed, not waited for.
        std::atomic<bool> done{false}, cancel{false}, abort{false};
        bool running = false, sweep = false;
        bool recheck = false;            // Check again was pressed while it ran: its answer is dropped and a fresh job follows
        uint64_t gen = 0;
        bool found = false;
        rec::FfmpegInfo info;
    } job;
    int startTries = 0;                  // checks one start has gone through (a guard against a loop)

    // The finish helper: Recorder::stop().
    std::thread finishThr;
    std::atomic<bool> finishDone{false};
    rec::CloseResult finishResult;

    // The session
    bool failureToasted = false;         // the failure was already shown: the report after stop() must not say it again
    bool sizeNoticed = false;
    bool useCliPath = false;             // the next start writes to --record FILE
    std::string failureDetail;           // for Settings > Recording > Details
    std::string lastPath;                // the last good recording
    double revealUntil = 0;              // the "Show in ..." button after a save stays up until then

    // Settings > Recording
    std::unique_ptr<rec::PresetStore> store;
    PresetEditor ed;
    std::unique_ptr<rec::OverlayStore> overlays;   // (#1272) created on first use
    rec::OverlayEditor ovl;                        // Settings > Recording > Overlays: the editor's working state (overlay_ui.cpp)
    unsigned ovlPreviewTex = 0;                    // its preview picture (a GL texture; UI thread)
    uint64_t ovlPreviewGen = 0;                    // the editor revision the texture shows
    int ovlPreviewW = 0, ovlPreviewH = 0;
    double ovlPreviewAt = 0;
    int ovlLastFrame = -10;                        // the ImGui frame the section last drew in
    std::vector<std::string> ovlNotes;             // what the preview could not draw
    char folderBuf[512] = {};
    bool folderEdited = false;
    char vaapiBuf[256] = {};
    bool vaapiEdited = false;
    bool scrollToInstall = false;
    rec::InstallHint hint;
    bool haveHint = false;
    std::string cmdBuf;

    // Settings > Recording > Keys: which recording key is waiting for the user's key press ("" = none), and what the last try said.
    enum class KeyWait { None, Toggle, Pause, Stream };
    KeyWait keyWait = KeyWait::None;
    std::string keyNote;
    int keyWaitFrame = 0;   // ImGui frame count when the Keys section last drew with a wait active: a wait nobody draws any more (the tab was left) is dropped

    // Settings > Recording > Streaming (stream_ui.cpp).  The key is typed into keyBuf and wiped as soon as it is saved: the stored key is never read back into the screen.
    char streamServerBuf[256] = {};
    bool streamServerEdited = false;
    char streamKeyBuf[512] = {};
    bool streamKeyShown = false;
    std::string streamNote;               // what the last key save said

    ~RecordUiState()
    {
        job.cancel.store(true);
        job.abort.store(true);
        if (job.th.joinable()) job.th.join();
        if (finishThr.joinable()) finishThr.join();   // (App::recordingShutdown did this earlier; this is the backstop)
    }
};

namespace recui {
// File dialog answers (they arrive on whatever thread SDL likes and wait for the UI thread: App::recordingFrame).
void dialogAsked();   // a dialog was opened: keeps the per-frame step running until its answer is taken
void SDLCALL ffmpegPicked(void*, const char* const* list, int);
void SDLCALL folderPicked(void*, const char* const* list, int);
std::string baseName(const std::string& path);
}  // namespace recui

}  // namespace vj
