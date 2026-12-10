// The parts of the recording UI that need no window, no GL and no App (#1261): the start / stop state machine, the
// indicator text, the encoder list the Recording tab shows, preset validation, and the default output folder.
// record_ui.cpp (the App's side and the ImGui drawing) is built on these; tests/record_ui_smoke.cpp tests them.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "record/backend_select.h"
#include "record/ffmpeg_probe.h"
#include "record/record_presets.h"
#include "record/record_types.h"
#include "record/stream_status.h"

namespace vj::rec {

// An encoder that drives hardware (and so may be listed by ffmpeg yet unusable on this machine).
bool isHardwareEncoder(const std::string& encoder);

// The encoder the preset will use, with every hardware candidate on the way tested once (the probe's one-frame encode)
// and the result kept in `info`.  "" = nothing usable.  Blocks: up to 10 s per hardware encoder tested, so never on the UI thread.
// `cancel` (optional): set from another thread, the test in flight is killed and "" is returned at once (quitting).
std::string chooseEncoder(const std::string& wanted, FfmpegInfo& info, const std::atomic<bool>* cancel = nullptr);

// ---- the indicator ---------------------------------------------------------------------------------------------------
// "MM:SS", or "H:MM:SS" from one hour on.  Negative times read as zero.
std::string formatDuration(int64_t ns);
// "REC 01:42" recording, "PAUSED 01:42" paused; "  N dropped" is appended when droppedFrames + skippedFrames > 0.
// What follows the label: "01:42" or "01:42  3 dropped" (formatIndicator without its first word).
std::string indicatorTail(const Stats& s);
// The screen draws a filled circle or two bars in place of the first word (those glyphs are not in the app's font) and the tail as text.
std::string formatIndicator(const Stats& s, bool paused);
// The stream's indicator (#1275): "LIVE 01:42" (with "  N dropped" when the send queue shed something), "RECONNECTING… 2/5" while ffmpeg is
// started again, "CONNECTING…" before the first connection.  "" for a stream that failed or ended.  `ns`: the stream's running time.
std::string streamIndicatorText(StreamState state, int64_t ns, int attempt, int maxAttempts, uint64_t dropped);
extern const char* const kIndicatorFinishing;   // "Finishing…" while ffmpeg closes the file: plain text, no timer
extern const char* const kIndicatorChecking;    // "Checking ffmpeg…" while ffmpeg is found and probed

// ---- the start / stop state machine ------------------------------------------------------------------------------------
//   Idle       nothing is going on
//   Checking   ffmpeg is being found, probed and its encoder tested on a background thread
//   Recording  a session exists (the Recorder says Recording or Paused)
//   Finishing  Recorder::stop() runs on a helper thread; every start / stop / pause request is ignored
// The class holds the phase only; App (record_ui.cpp) performs what each answer says, on the UI thread.  Not thread-safe.
enum class Phase { Idle, Checking, Recording, Finishing };

enum class FlowAct {
    None,          // nothing to do (the request was recorded)
    NeedGame,      // toast "Load a game to record"
    Ignored,       // Finishing: dropped
    BeginCheck,    // start the background check; the recording starts when it arrives
    StartNow,      // ffmpeg is ready: start (then call started())
    StopNow,       // stop on the helper thread (the phase is already Finishing)
    CancelStart,   // the user asked again while Checking: the pending start is withdrawn
};

class Flow {
public:
    Phase phase() const { return phase_; }
    bool wantStart() const { return wantStart_; }   // a start is waiting for the check
    // What the start that is waiting (or was just released by checkDone) is: a stream or a recording.  The request owns it: it is set by
    // the toggle that arms the start, cleared by the one that cancels it, and a recording toggle can never inherit a stream (#1285).
    bool stream() const { return stream_; }
    // Start / Stop (F12, the menu).  `ready`: ffmpeg is probed and the encoder tested (or the backend needs neither).  `stream`: this
    // toggle asks for a stream (it only matters when it arms a start).
    FlowAct toggle(bool gameLoaded, bool ready, bool stream = false);
    // The Recording tab asked for a check with no start behind it (Idle -> Checking).
    void beginBackgroundCheck();
    // The check finished (Checking -> Idle).  True when the recording the user asked for should be started now.
    bool checkDone(bool gameLoaded);
    void started(bool ok);          // a start was attempted from Idle (or just after checkDone): Recording on success
    FlowAct failed();               // the session failed: Recording -> Finishing (StopNow), otherwise None
    bool canPause() const { return phase_ == Phase::Recording; }
    void finished() { if (phase_ == Phase::Finishing) phase_ = Phase::Idle; }   // the helper thread is joined
    // The game was closed or replaced (stopRecording runs at every such point): a start still waiting for the check was asked for
    // the old one, so it is withdrawn.  The check itself carries on.
    void contentChanged() { wantStart_ = false; stream_ = false; }
    void reset() { phase_ = Phase::Idle; wantStart_ = false; stream_ = false; }                  // a synchronous stop (content close, quit)
private:
    Phase phase_ = Phase::Idle;
    bool wantStart_ = false;
    bool stream_ = false;
};

// What the indicator shows now; "" when nothing is going on.
std::string indicatorText(Phase phase, const Stats& s, bool paused);

// ---- the encoder list ----------------------------------------------------------------------------------------------------
struct EncoderChoice {
    std::string value;        // what the preset stores: "auto-h264", "libx264", "h264_videotoolbox", ...
    std::string label;        // what the combo shows
    bool hardware = false;
    bool enabled = true;      // false: untested or unusable
    bool checking = false;    // a hardware encoder whose test has not finished
};
// The video encoders this ffmpeg has, in order: the automatic picks, then hardware, then software.  A hardware encoder
// that failed its test is listed greyed with the reason; one that has not been tested is "<name> (checking…)".
std::vector<EncoderChoice> encoderChoices(const FfmpegInfo& info);
// Hardware encoders this ffmpeg lists and nobody has tested yet.
std::vector<std::string> untestedHardware(const FfmpegInfo& info);

// ---- presets ------------------------------------------------------------------------------------------------------------------
// Why this preset cannot be saved or used, one plain sentence each.  Empty: fine.  Includes the codecs a container cannot hold
// where that is certain (WebM takes VP8 / VP9 / AV1 video and Opus / Vorbis audio only); run it on the preset as it will really
// be used, after the encoder setting replaced the preset's own.
std::vector<std::string> presetErrors(const Preset& p);
// The same for the backend that will record (#1271): ffmpeg's rules as above, or for BackendKind::Os the rules every backend shares
// (name, ranges, one line of extra arguments) plus what the OS encoder cannot write (osPresetErrors, preset_neutral.h): FFV1 or
// Matroska, VP9 / WebM, Opus, a frame rate of its own, extra ffmpeg arguments.  The speed word and the pixel format are not judged there.
std::vector<std::string> presetErrors(const Preset& p, BackendKind backend);
const std::vector<std::string>& containerChoices();   // mp4 mkv mov webm images
// What stops a preset from starting a recording, as one sentence (the first of presetErrors); "" when it can start.  A preset read
// from the user's file is held to the same rules as one being edited: it stays in the list and can be opened and fixed, and this is
// the reason the screen shows beside it and the start refuses with.
std::string presetBlockReason(const Preset& p);
std::string presetBlockReason(const Preset& p, BackendKind backend);
// How the preset is listed: its name, then "  (built in)" or, for one that cannot start a recording, "  (needs fixing)".
std::string presetChoiceLabel(const Preset& p);
// The preset as a recording will use it: `encoderOverride` (Settings > Recording > Encoder, "" = none) replaces its own video encoder.
Preset withEncoderOverride(const Preset& p, const std::string& encoderOverride);
// presetChoiceLabel of the preset as it will be used, so the list agrees with the errors shown and with whether Start is allowed.
std::string presetChoiceLabel(const Preset& p, const std::string& encoderOverride);
std::string presetChoiceLabel(const Preset& p, const std::string& encoderOverride, BackendKind backend);

// ---- small decisions the screens make -----------------------------------------------------------------------------------------
// The Pause / Resume menu item says "Resume" from the moment the pause was asked for, not from the core's next frame end, when the
// Recorder applies it: two presses in a row then read right, and the item never lags the key.
bool pauseRequestShown(Phase phase, bool pauseRequested);
// What the screen says after a take is saved.  The desktop: "Saved <file>" (a button beside it shows the file in the file manager).
// TV mode has no file manager to open: "Saved <file> in <folder>", and the toast stays longer.
std::string savedToastText(const std::string& path, bool tvMode);
double savedToastSeconds(bool tvMode);
// The folder "Show folder" opens: `folder` (as recordingFolder gives it, with its trailing separator) without that separator, which a
// shell may read as part of a name; a lone root ("/", "C:\") is left as it is.
std::string folderToOpen(const std::string& folder);
// The folder the file manager is asked to open: folderToOpen, made absolute against the working directory the recorder resolves it
// against (a relative folder such as "clips/session" is not a URL path).
std::string folderToReveal(const std::string& folder);

// ---- the output folder -----------------------------------------------------------------------------------------------------
// The folder named in settings, else "<Videos>/Virtual Jaguar/", else (portable mode, or no Videos folder) "<root>recordings/".
// Always ends with a separator.  `videos` is SDL_GetUserFolder(SDL_FOLDER_VIDEOS), "" when there is none; `root` ends with one.
std::string recordingFolder(const std::string& configured, const std::string& videos, bool portable, const std::string& root);
// Whether a file can be made in `folder` (which ends with a separator): makes and removes one.  A file that is already there
// is never opened, truncated or removed: the probe takes the first ".vj-write-test", ".vj-write-test-1", ... that does not exist.
bool folderWritable(const std::string& folder);

}  // namespace vj::rec
