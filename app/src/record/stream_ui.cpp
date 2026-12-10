// Settings > Recording > Streaming (#1275).  The key is typed into a masked box and saved to its own file the moment the box is left; it is
// never shown again (the box starts empty), never written to config.ini, and never part of any text this screen builds.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "app.h"
#include "imgui.h"
#include "record/ffmpeg_probe.h"
#include "record/record_flow.h"
#include "record/record_ui_state.h"
#include "record/stream_args.h"
#include "record/stream_config.h"
#include "ui_util.h"

namespace vj {

namespace {

// Wipes a typed key out of memory (the compiler may not drop the stores).
void wipe(char* p, size_t n)
{
    volatile char* v = p;
    for (size_t i = 0; i < n; ++i) v[i] = 0;
}

}  // namespace

void App::drawStreamingSection()
{
    RecordUiState& u = recUi();
    ImGui::Spacing();
    ImGui::SeparatorText("Streaming");
    ImGui::TextWrapped("Send the game live to Twitch, YouTube or any service that takes RTMP, SRT or WHIP. File > Start Streaming starts it. It needs ffmpeg, like recording.");

    rec::StreamSettings& s = streamSettings_;
    bool changed = false;
    const float w = ui::fitWidth(0.6f, 14.0f, 28.0f);

    // ---- service, address, key -------------------------------------------------------------------------------------------------------------
    const std::vector<rec::StreamService>& services = rec::streamServices();
    const rec::StreamService* cur = &services.back();
    for (const rec::StreamService& sv : services)
        if (sv.id == s.service) cur = &sv;
    ImGui::SetNextItemWidth(w);
    if (ImGui::BeginCombo("Service", cur->name.c_str())) {
        for (const rec::StreamService& sv : services)
            if (ImGui::Selectable(sv.name.c_str(), sv.id == s.service)) {
                s.service = sv.id;
                changed = true;
                cur = &sv;
            }
        ImGui::EndCombo();
    }
    ui::hint("%s", cur->note.c_str());

    if (!u.streamServerEdited) std::snprintf(u.streamServerBuf, sizeof u.streamServerBuf, "%s", s.server.c_str());
    ImGui::SetNextItemWidth(w);
    ImGui::InputTextWithHint("Server", cur->serverForm.empty() ? "rtmp://host/app" : cur->serverForm.c_str(), u.streamServerBuf, sizeof u.streamServerBuf);
    if (ImGui::IsItemEdited()) u.streamServerEdited = true;
    const std::string serverNow = u.streamServerBuf;
    const std::string serverWhy = serverNow.empty() ? std::string() : rec::serverProblem(serverNow);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        u.streamServerEdited = false;
        std::string base, name;
        if (serverWhy.empty() && rec::splitStreamNameFromAddress(serverNow, base, name)) {
            // rtmp://host/app/KEY: the last part is a key pasted into the address, where config.ini would keep it.  It goes to the key file
            // and the address keeps the application.
            std::string err;
            if (streamKeys().save(name, err)) {
                s.server = base;
                changed = true;
                u.streamNote = "The last part of the address (after the application name) was moved to the stream key.";
                std::snprintf(u.streamServerBuf, sizeof u.streamServerBuf, "%s", base.c_str());
            } else {
                u.streamNote = "The address was not kept, because it holds a stream key and the key file could not be written: " + err;   // (stays in the box, unsaved)
                u.streamServerEdited = true;
            }
            wipe(name.data(), name.size());
        } else if (serverWhy.empty() && s.server != serverNow) {   // an address that holds a key or password is never stored
            s.server = serverNow;
            changed = true;
        }
    }
    if (!serverWhy.empty()) ui::coloredWrapped(ui::vec4(ui::pal().error), serverWhy.c_str());

    ImGui::SetNextItemWidth(w);
    ImGuiInputTextFlags kf = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_NoUndoRedo;
    if (!u.streamKeyShown) kf |= ImGuiInputTextFlags_Password;
    const bool keyEntered = ImGui::InputTextWithHint("Stream key", streamKeys().exists() ? "(saved: type a new one to replace it)" : "paste the key here", u.streamKeyBuf,
                                                     sizeof u.streamKeyBuf, kf);
    const bool keyLeft = ImGui::IsItemDeactivatedAfterEdit() || keyEntered;
    ImGui::SameLine();
    ImGui::Checkbox("Show", &u.streamKeyShown);
    if (keyLeft && u.streamKeyBuf[0]) {
        std::string err;
        if (streamKeys().save(u.streamKeyBuf, err)) {
            u.streamNote = "The key was saved.";
            wipe(u.streamKeyBuf, sizeof u.streamKeyBuf);
        } else {
            u.streamNote = err + " The key you typed is still in the box.";   // (kept, so it is not lost to a full disk or a folder that cannot be written)
        }
    }
    if (streamKeys().exists() && ImGui::Button("Remove the saved key")) {
        std::string err;
        u.streamNote = streamKeys().save("", err) ? "The key was removed." : err + " The saved key is still in use.";
    }
    if (!u.streamNote.empty()) ui::hint("%s", u.streamNote.c_str());
    ui::hint("The key is kept in its own file in the data folder (stream.key), readable by you alone, and is never written to config.ini. "
             "For a command-line run use the VJ_STREAM_KEY environment variable. While streaming, ffmpeg's command line holds the key, so other programs "
             "of your user can see it in the process list.");

    // ---- what is available -------------------------------------------------------------------------------------------------------------------
    if (ffmpegProbed_ && ffmpegInfo_.streamCapsKnown) {
        std::string missing;
        for (rec::StreamProto p : {rec::StreamProto::Rtmp, rec::StreamProto::Rtmps, rec::StreamProto::Srt, rec::StreamProto::Whip}) {
            const std::string why = rec::streamProtoUnavailable(p, ffmpegInfo_.outputProtocols, ffmpegInfo_.muxers);
            if (!why.empty()) missing += std::string(missing.empty() ? "" : "\n") + rec::streamProtoName(p) + ": " + why;
        }
        const std::string wanted = rec::streamProtoUnavailable(rec::streamProtoOf(s.server), ffmpegInfo_.outputProtocols, ffmpegInfo_.muxers);
        if (!wanted.empty() && !s.server.empty()) ui::coloredWrapped(ui::vec4(ui::pal().warning), wanted.c_str());
        if (!missing.empty()) {
            ImGui::BeginDisabled();
            ImGui::TextWrapped("Not available with this ffmpeg:\n%s", missing.c_str());
            ImGui::EndDisabled();
        }
    }

    // ---- quality -----------------------------------------------------------------------------------------------------------------------------
    {
        ImGui::SetNextItemWidth(w);
        if (ImGui::BeginCombo("Quality", s.presetName.empty() ? "Custom" : s.presetName.c_str())) {
            for (const rec::StreamPreset& p : rec::streamPresets())
                if (ImGui::Selectable(p.name.c_str(), p.name == s.presetName)) {
                    rec::applyStreamPreset(s, p);
                    changed = true;
                }
            ImGui::EndCombo();
        }
        ui::hint("The picture is scaled up by a whole number to fit. H.264 and AAC, constant bit rate, a key frame every 2 seconds.");
        int v = s.videoKbps, a = s.audioKbps;
        ImGui::SetNextItemWidth(ui::em(8));
        if (ImGui::InputInt("Video kbit/s", &v, 100, 500, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            s.videoKbps = std::clamp(v, 300, 50000);
            s.presetName.clear();
            changed = true;
        }
        ImGui::SetNextItemWidth(ui::em(8));
        if (ImGui::InputInt("Audio kbit/s", &a, 16, 32, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            s.audioKbps = std::clamp(a, 32, 512);
            s.presetName.clear();
            changed = true;
        }
    }
    {   // encoder: the automatic picks and what this ffmpeg has
        std::vector<rec::EncoderChoice> ch;
        if (ffmpegProbed_ && !ffmpegInfo_.path.empty()) ch = rec::encoderChoices(ffmpegInfo_);
        else ch = {{"auto-h264", "Automatic (H.264)", false, true, false}, {"auto-hevc", "Automatic (HEVC)", false, true, false}};
        std::string shown = s.encoder;
        for (const rec::EncoderChoice& c : ch)
            if (c.value == s.encoder) shown = c.label;
        ImGui::SetNextItemWidth(w);
        if (ImGui::BeginCombo("Stream encoder", shown.c_str())) {
            for (const rec::EncoderChoice& c : ch) {
                const std::string why = rec::streamEncoderProblem(rec::streamProtoOf(s.server) == rec::StreamProto::None ? rec::StreamProto::Rtmp : rec::streamProtoOf(s.server), c.value);
                const bool ok = c.enabled && (why.empty() || c.value.rfind("auto-", 0) == 0);
                if (ImGui::Selectable(c.label.c_str(), c.value == s.encoder, ok ? 0 : ImGuiSelectableFlags_Disabled)) {
                    s.encoder = c.value;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ui::hint("RTMP services take H.264. HEVC is for SRT. WHIP takes H.264 and Opus audio.");
    }

    // ---- pause, reconnect ----------------------------------------------------------------------------------------------------------------------
    {
        const char* modes[] = {"Hold the picture", "End the stream after a while"};
        int mode = s.pauseEndSeconds > 0 ? 1 : 0;
        ImGui::SetNextItemWidth(w);
        if (ImGui::Combo("While paused", &mode, modes, 2)) {
            s.pauseEndSeconds = mode == 1 ? 60 : 0;
            changed = true;
        }
        if (mode == 1) {
            int v = s.pauseEndSeconds;
            ImGui::SetNextItemWidth(ui::em(8));
            if (ImGui::InputInt("Seconds", &v, 10, 60, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
                s.pauseEndSeconds = std::clamp(v, 1, 24 * 3600);
                changed = true;
            }
        }
        ui::hint("A paused game keeps the last picture on the stream, with silence, so the stream does not drop.");
        int stall = s.stallSeconds, tries = s.maxReconnects;
        ImGui::SetNextItemWidth(ui::em(8));
        if (ImGui::InputInt("Lost after (seconds)", &stall, 1, 5, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            s.stallSeconds = std::clamp(stall, 1, 120);
            changed = true;
        }
        ImGui::SetNextItemWidth(ui::em(8));
        if (ImGui::InputInt("Reconnect tries", &tries, 1, 5, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
            s.maxReconnects = std::clamp(tries, 0, 100);
            changed = true;
        }
        ui::hint("When the connection stays down that long, or ffmpeg stops, the stream reconnects up to this many times, then ends.");
    }
    if (changed) saveStreamSettings();

    // ---- go ------------------------------------------------------------------------------------------------------------------------------------
    {
        const rec::Phase ph = recFlow_.phase();
        const bool live = ph == rec::Phase::Recording && streaming_;
        ImGui::BeginDisabled(ph == rec::Phase::Finishing || (ph == rec::Phase::Idle && !host.isLoaded()) || (ph != rec::Phase::Idle && !live && ph != rec::Phase::Checking));
        if (ImGui::Button(live ? "Stop streaming" : "Start streaming")) toggleStreaming();
        ImGui::EndDisabled();
        const std::string t = streamIndicatorText();
        if (!t.empty()) {
            ImGui::SameLine();
            ImGui::TextUnformatted(t.c_str());
        } else if (ph == rec::Phase::Idle && !host.isLoaded()) {
            ImGui::SameLine();
            ImGui::TextDisabled("Load a game to stream.");
        }
    }
}

}  // namespace vj
