// Batch export, the window (#1273): File > Export recordings...  Pick recordings and presets, press Start, watch the table.
// The decisions (which jobs, what they are called, which presets work, the table's text) are in export_plan.cpp, the queue in
// export_queue.cpp, the ffmpeg job in export_job_ffmpeg.cpp; this file only draws and hands over.  Nothing here touches the
// Recorder or the emulator: an export runs while a game plays or records.
//
// Threads: everything below runs on the UI thread.  The queue's worker and the ffmpeg probe are the session's (export_session.h);
// the file dialogs answer on a thread of SDL's, into a mailbox that drawExportWindow() empties.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <memory>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "app.h"
#include "imgui.h"
#include "paths.h"
#include "platform/file_access.h"
#include "platform/platform.h"
#include "record/export_mailbox.h"
#include "record/export_plan.h"
#include "record/export_session.h"
#include "record/export_shader_gl.h"
#include "record/record_flow.h"
#include "record/record_presets.h"
#include "record/record_ui_state.h"
#include "shaders_ui.h"
#include "ui_util.h"
#include "window_chrome.h"

namespace vj {

namespace {

rec::ExportMailbox g_mail;   // the dialogs' answers, by opening of the window (export_mailbox.h)

void SDLCALL filesPicked(void* token, const char* const* list, int) { g_mail.filesPicked(token, list); }
void SDLCALL folderPicked(void* token, const char* const* list, int) { g_mail.folderPicked(token, list); }

#ifdef __APPLE__
const char* const kReveal = "Show in Finder";
#elif defined(_WIN32)
const char* const kReveal = "Show in File Explorer";
#else
const char* const kReveal = "Show in file manager";
#endif

}  // namespace

struct ExportUi {
    // The shader host is declared before the session so it is destroyed after it: the session's worker thread is joined first, and only then
    // may the host (which the jobs open lanes on) go.
    std::unique_ptr<rec::ExportShaderHost> shaderHost;   // shaders on the recordings (#1274); made when the window opens with a GL context
    std::unique_ptr<rec::ExportSession> session;
    std::vector<std::string> files;     // the inputs, in the order added
    std::set<std::string> ticked;       // preset names
    char folderBuf[512] = {};
    bool folderInit = false;
    bool wasBusy = false;               // jobs were running at the last exportFrame()
    // What the window last showed of ffmpeg, refreshed twice a second (a snapshot copies ffmpeg's encoder list).
    double nextRefresh = 0;
    rec::FfmpegInfo info;
    std::vector<rec::Preset> presets;
    std::vector<rec::PresetChoice> choices;
    ImVec2 winPos{0, 0}, winSize{0, 0};   // last frame's, for a dropped file
    bool haveWin = false;
    // Shaders on the recordings (#1274).  The host (above) does the GL work on the UI thread, a few milliseconds per frame (exportFrame).
    std::vector<rec::ShaderChoice> shaders;   // what the screen's shader list offers, refreshed when the window opens
    std::set<std::string> tickedShaders;      // their paths
    char shaderFilter[64] = "";
    bool plain = true;                        // "None": the plain re-encodes of the ticked presets
    std::string shaderEncoder;                // the preset the shaded files are encoded with ("" = the recording preset in use)
    rec::ShaderOutputSize shaderSize;
};

namespace {

bool addFile(ExportUi& u, const std::string& path)
{
    if (path.empty() || std::find(u.files.begin(), u.files.end(), path) != u.files.end()) return false;
    u.files.push_back(path);
    return true;
}

}  // namespace

static rec::FfmpegHandle::Config ffmpegConfig(const std::string& userFfmpeg, const std::string& vaapiDevice)
{
    rec::FfmpegHandle::Config cfg;
    cfg.userPath = userFfmpeg;
    cfg.vaapiDevice = vaapiDevice;
    const char* base = SDL_GetBasePath();
    cfg.exeDir = base ? base : "";
    cfg.dirs = rec::ffmpegSearchDirs();
    return cfg;
}

static ExportUi& exportUi(std::shared_ptr<ExportUi>& slot, const rec::FfmpegInfo* seed, const std::string& userFfmpeg, const std::string& vaapiDevice)
{
    if (!slot) {
        slot = std::make_shared<ExportUi>();
        slot->session.reset(new rec::ExportSession(ffmpegConfig(userFfmpeg, vaapiDevice), seed ? *seed : rec::FfmpegInfo()));
    }
    return *slot;
}

void App::showExportRecordings()
{
    ExportUi& u = exportUi(exportUi_, ffmpegProbed_ ? &ffmpegInfo_ : nullptr, recFfmpegUser_, recVaapiDevice_);
    if (!exportOpen_) g_mail.reopened();   // a new opening: a dialog asked in an earlier one no longer has an answer to give
    exportOpen_ = true;
    if (!u.shaderHost && !headless_ && gl_) {   // a window with its GL context: shaders can run
        u.shaderHost.reset(new rec::ExportShaderHost(paths.root));
        u.shaderHost->probeLimits();   // (the context is current here) so the first job already knows the driver's texture limit
        u.session->setShaderHost(u.shaderHost.get());
    }
    if (u.shaderHost) {
        u.shaders.clear();
        for (const std::string& path : shaderPresetPaths(*this)) u.shaders.push_back({pathStem(path), path});
    }
    u.nextRefresh = 0;
    if (u.ticked.empty()) u.ticked.insert(effectiveRecordPresetName());
    u.session->configure(ffmpegConfig(recFfmpegUser_, recVaapiDevice_));   // the setting may have changed since the window was last open
    u.session->probeAsync();
    recordTick_ = true;
}

bool App::exportBusy() const { return exportUi_ && exportUi_->session && exportUi_->session->queue().busy(); }

bool App::exportGlPending() const { return exportUi_ && exportUi_->shaderHost && !exportUi_->shaderHost->idle(); }

void App::exportShutdown()
{
    exportOpen_ = false;
    if (exportUi_) {
        exportUi_->session.reset();   // ~ExportSession: every job cancelled (partial outputs removed), the worker and the probe joined
        if (exportUi_->shaderHost) exportUi_->shaderHost->shutdown();   // then the GL objects of a lane that was cut short (the context is still current)
    }
    exportUi_.reset();
}

// Once per UI frame while recordTick_ is set (record_ui.cpp keeps it set while exportBusy()): tells the person when the batch ends,
// as the window may be closed by then.
void App::exportFrame()
{
    if (!exportUi_ || !exportUi_->session) return;
    ExportUi& u = *exportUi_;
    if (u.shaderHost && !u.shaderHost->idle()) u.shaderHost->run(4000000);   // the shader jobs' GL work: about 4 ms of this frame (the context is current)
    const bool busy = u.session->queue().busy();
    if (u.wasBusy && !busy) {
        const std::vector<rec::JobView> jobs = u.session->queue().snapshot();
        size_t done = 0, failed = 0;
        for (const rec::JobView& v : jobs) {
            if (v.state == rec::JobState::Done) ++done;
            else if (v.state == rec::JobState::Failed) ++failed;
        }
        if (done + failed > 0) toast(failed ? "Export finished: " + std::to_string(done) + " done, " + std::to_string(failed) + " failed" : "Export finished", 6.0, failed ? 2 : 1);
    }
    u.wasBusy = busy;
}

bool App::exportAcceptDrop(const std::string& path, float x, float y, SDL_WindowID window)
{
    if (!exportOpen_ || !exportUi_ || !exportUi_->haveWin) return false;
    ExportUi& u = *exportUi_;
    // ImGui's window positions are on the desktop once windows can leave the main one, so a drop is placed there: the origin of the window it
    // landed on (an extra OS window, or the main viewport) plus where in it.
    ImVec2 origin = ImGui::GetMainViewport()->Pos;
    if (window != 0 && window_ && window != SDL_GetWindowID(window_)) {
        SDL_Window* w = SDL_GetWindowFromID(window);
        int wx = 0, wy = 0;
        if (!w || !SDL_GetWindowPosition(w, &wx, &wy)) return false;
        origin = ImVec2((float)wx, (float)wy);
    }
    const float px = x + origin.x, py = y + origin.y;
    if (px < u.winPos.x || py < u.winPos.y || px > u.winPos.x + u.winSize.x || py > u.winPos.y + u.winSize.y) return false;
    addFile(u, path);
    return true;
}

void App::drawExportWindow()
{
    if (!exportUi_ || !exportUi_->session) {
        exportOpen_ = false;
        return;
    }
    ExportUi& u = *exportUi_;
    rec::ExportSession& session = *u.session;
    rec::PresetStore& store = *recUi().store;

    // Dialog answers.
    {
        std::vector<std::string> files;
        std::string folder;
        bool folderSet = false;
        g_mail.take(files, folderSet, folder);
        for (const std::string& f : files) addFile(u, f);
        if (folderSet && !folder.empty()) {
            std::snprintf(u.folderBuf, sizeof u.folderBuf, "%s", folder.c_str());
            u.folderInit = true;
        }
    }
    const double t = ImGui::GetTime();
    if (t >= u.nextRefresh) {
        u.nextRefresh = t + 0.5;
        session.configure(ffmpegConfig(recFfmpegUser_, recVaapiDevice_));   // follows Settings > Recording; compares, and looks again only on a change
        u.info = session.ffmpeg()->snapshot();
        u.presets = store.all();
        u.choices = rec::exportPresetChoices(u.presets, u.info);
    }

    ui::nextWindow(46.0f, 34.0f, 30.0f, 20.0f);
    bool open = ui::beginWindow("Export recordings", &exportOpen_);
    ui::keepOnScreen();
    u.winPos = ImGui::GetWindowPos();
    u.winSize = ImGui::GetWindowSize();
    u.haveWin = true;
    if (!open) {
        ImGui::End();
        return;
    }

    ImGui::TextWrapped("Re-encode recordings to other formats. Each file is made once for every preset you tick; the originals are not changed.");
    // ffmpeg
    if (session.probing()) {
        ui::hint("Looking for ffmpeg\xE2\x80\xA6");
    } else if (u.info.path.empty()) {
        ui::coloredWrapped(ui::vec4(ui::pal().warning), "ffmpeg was not found. Exporting needs it (a free program that Virtual Jaguar does not include).");
        if (ImGui::SmallButton("Recording settings\xE2\x80\xA6")) showRecordingSettings(true);
        ImGui::SameLine();
        if (ImGui::SmallButton("Check again")) session.recheck();
    } else if (u.info.tooOld) {
        ui::coloredWrapped(ui::vec4(ui::pal().warning), ("ffmpeg " + u.info.version.text + " is too old: 5.1 or newer is needed.").c_str());
    } else {
        ui::hint("ffmpeg %s", u.info.version.text.c_str());
    }

    // Files
    ImGui::SeparatorText("Recordings");
    {
        const bool dialogOk = window() != nullptr;
        ImGui::BeginDisabled(!dialogOk);
        if (ImGui::Button("Add files\xE2\x80\xA6")) {
            static const SDL_DialogFileFilter kFilters[] = {{"Videos", "mkv;mp4;mov;webm;avi;m4v;ts"}, {"All files", "*"}};
            const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
            const std::string start = rec::recordingFolder(recFolder_, videos ? videos : "", paths.portable, paths.root);
            files::openFile(filesPicked, g_mail.token(), window(), kFilters, 2, start.c_str(), true);
            recordTick_ = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(u.files.empty());
        if (ImGui::Button("Clear list")) u.files.clear();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ui::hint("Or drop files here.");
        int remove = -1;
        const float listH = std::min(ui::em(8.0f), std::max(ui::em(2.5f), ImGui::GetTextLineHeightWithSpacing() * (float)u.files.size() + ui::em(0.8f)));
        if (ImGui::BeginChild("##exfiles", ImVec2(0, listH), ImGuiChildFlags_Borders)) {
            if (u.files.empty()) ui::hint("No files yet.");
            for (size_t i = 0; i < u.files.size(); ++i) {
                ImGui::PushID((int)i);
                if (ImGui::SmallButton("x")) remove = (int)i;
                ImGui::SetItemTooltip("Remove from the list");
                ImGui::SameLine();
                ImGui::TextUnformatted(rec::fileNameOf(u.files[i]).c_str());
                ImGui::SetItemTooltip("%s", u.files[i].c_str());
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        if (remove >= 0) u.files.erase(u.files.begin() + remove);
    }

    // Presets
    ImGui::SeparatorText("Presets");
    for (size_t i = 0; i < u.choices.size() && i < u.presets.size(); ++i) {
        const rec::PresetChoice& c = u.choices[i];
        bool on = u.ticked.count(c.name) > 0;
        if (ImGui::Checkbox((c.name + "##expreset" + std::to_string(i)).c_str(), &on)) {
            if (on) u.ticked.insert(c.name);
            else u.ticked.erase(c.name);
        }
        if (!c.usable) {   // still tickable: its jobs fail with this reason rather than vanish
            ImGui::SameLine();
            ui::coloredWrapped(ui::vec4(ui::pal().warning), ("(" + c.why + ")").c_str());
        }
    }
    ui::hint("The Lossless preset's files make the best sources. Presets are edited in Settings > Recording.");

    // Shaders
    if (u.shaderHost) {
        ImGui::SeparatorText("Shaders");
        ImGui::TextWrapped("Run each recording through shader presets (CRT, scanlines ...), one file per shader, to compare them or to publish. Best from a recording of the game's own picture (the Lossless preset).");
        ImGui::Checkbox("None: re-encode as is, with the presets above", &u.plain);
        if (!video.shader.libraryLoaded() && !video.shader.probeLibrary())
            ui::coloredWrapped(ui::vec4(ui::pal().warning), "The shader runtime was not found, so a shader job will fail. See Settings > Video > Shader.");
        ImGui::SetNextItemWidth(ui::em(14));
        ImGui::InputTextWithHint("##exshfilter", "Filter", u.shaderFilter, sizeof u.shaderFilter);
        ImGui::SameLine();
        ImGui::Text("%llu ticked", (unsigned long long)u.tickedShaders.size());
        std::string filt = u.shaderFilter;
        for (char& c : filt) c = (char)std::tolower((unsigned char)c);
        if (ImGui::BeginListBox("##exshaders", ImVec2(-FLT_MIN, ui::em(9)))) {
            if (u.shaders.empty()) ui::hint("No shader presets were found.");
            for (const rec::ShaderChoice& c : u.shaders) {
                if (!filt.empty()) {
                    std::string low = c.path;
                    for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
                    if (low.find(filt) == std::string::npos) continue;
                }
                const bool on = u.tickedShaders.count(c.path) > 0;
                if (ImGui::Selectable((c.name + "##exsh" + c.path).c_str(), on)) {
                    if (on) u.tickedShaders.erase(c.path);
                    else u.tickedShaders.insert(c.path);
                }
                ImGui::SetItemTooltip("%s", c.path.c_str());
            }
            ImGui::EndListBox();
        }
        // Size
        {
            bool lines = u.shaderSize.kind == rec::ShaderOutputSize::Kind::Lines;
            if (ImGui::RadioButton("A multiple of the picture", !lines)) {
                u.shaderSize.kind = rec::ShaderOutputSize::Kind::Multiple;
                if (u.shaderSize.value < 1 || u.shaderSize.value > rec::kShaderMaxMultiple) u.shaderSize.value = 4;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("A height in lines", lines)) {
                u.shaderSize.kind = rec::ShaderOutputSize::Kind::Lines;
                if (u.shaderSize.value < 16 || u.shaderSize.value > rec::kShaderExportMaxLines) u.shaderSize.value = 1080;
            }
            lines = u.shaderSize.kind == rec::ShaderOutputSize::Kind::Lines;
            ImGui::SetNextItemWidth(ui::em(8));
            if (!lines) {
                int m = (int)u.shaderSize.value;
                if (ImGui::SliderInt("##exshmul", &m, 1, (int)rec::kShaderMaxMultiple, "%dx")) u.shaderSize.value = (unsigned)m;
            } else {
                static const unsigned kLines[] = {480, 720, 1080, 1440};
                std::string cur = std::to_string(u.shaderSize.value) + " lines";
                if (ImGui::BeginCombo("##exshlines", cur.c_str())) {
                    for (unsigned l : kLines)
                        if (ImGui::Selectable((std::to_string(l) + " lines").c_str(), l == u.shaderSize.value)) u.shaderSize.value = l;
                    ImGui::EndCombo();
                }
            }
            ImGui::SameLine();
            ui::hint("Taller than %u lines is scaled down to that.", rec::kShaderExportMaxLines);
        }
        // Encoder
        {
            if (u.shaderEncoder.empty()) u.shaderEncoder = effectiveRecordPresetName();
            ImGui::SetNextItemWidth(ui::em(16));
            if (ImGui::BeginCombo("Encode shaded files with", u.shaderEncoder.c_str())) {
                for (size_t i = 0; i < u.choices.size() && i < u.presets.size(); ++i) {
                    ImGui::BeginDisabled(!u.choices[i].usable);
                    if (ImGui::Selectable(u.choices[i].name.c_str(), u.choices[i].name == u.shaderEncoder)) u.shaderEncoder = u.choices[i].name;
                    ImGui::EndDisabled();
                }
                ImGui::EndCombo();
            }
        }
        ui::hint("Each shaded file is named after the recording and the shader. The shaders run at their default settings, on the graphics card, a little at a time while you use the app.");
    }

    // Folder
    ImGui::SeparatorText("Folder");
    {
        const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
        const std::string eff = rec::recordingFolder(recFolder_, videos ? videos : "", paths.portable, paths.root);
        const float btnW = ui::Flow::buttonW("Choose\xE2\x80\xA6") + ImGui::GetStyle().ItemSpacing.x;
        ImGui::SetNextItemWidth(std::max(ui::em(8), ImGui::GetContentRegionAvail().x - btnW - ui::em(5)));
        ImGui::InputTextWithHint("Folder##export", eff.c_str(), u.folderBuf, sizeof u.folderBuf);
        ImGui::SameLine();
        if (ImGui::Button("Choose\xE2\x80\xA6##exfolder") && window()) {
            files::openFolder(folderPicked, g_mail.token(), window(), u.folderBuf[0] ? u.folderBuf : eff.c_str(), false);
            recordTick_ = true;
        }
        ui::hint("Named after the file and the preset. Nothing is overwritten: a taken name gets (2).");
    }

    // Start
    {
        const char* videos = SDL_GetUserFolder(SDL_FOLDER_VIDEOS);
        rec::ExportSelection sel;
        sel.files = u.files;
        sel.presets = u.presets;
        sel.ticked = u.ticked;
        sel.folderText = u.folderBuf;
        sel.defaultFolder = rec::recordingFolder(recFolder_, videos ? videos : "", paths.portable, paths.root);
        sel.shaders = u.shaders;
        sel.tickedShaders = u.tickedShaders;
        sel.shaderEncoderName = u.shaderEncoder;
        sel.shaderSize = u.shaderSize;
        sel.plain = u.plain;
        const rec::ExportRequest req = rec::requestFromSelection(sel);
        const bool can = !req.inputs.empty() && (!req.presets.empty() || !req.shaders.empty());
        ImGui::BeginDisabled(!can);
        if (ImGui::Button("Start export")) {
            session.start(req);
            u.files.clear();
            recordTick_ = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (req.inputs.empty()) ui::hint("Add one or more recordings.");
        else if (req.presets.empty() && req.shaders.empty()) ui::hint("Tick at least one preset (or a shader).");
        else ui::hint("%llu file(s) x %llu preset(s) and %llu shader(s) = %llu job(s)", (unsigned long long)req.inputs.size(), (unsigned long long)req.presets.size(),
                      (unsigned long long)req.shaders.size(), (unsigned long long)rec::exportJobCount(req));
    }

    // The jobs
    const std::vector<rec::JobView> jobs = session.queue().snapshot();
    if (!jobs.empty()) {
        ImGui::SeparatorText("Jobs");
        ImGui::TextUnformatted(rec::exportSummary(jobs).c_str());
        ImGui::SameLine();
        const bool busy = session.queue().busy();
        ImGui::BeginDisabled(!busy);
        if (ImGui::SmallButton("Cancel all")) session.queue().cancelAll();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(jobs.empty() || (busy && jobs.size() == 1));
        if (ImGui::SmallButton("Clear finished")) session.queue().clearFinished();
        ImGui::EndDisabled();
        if (ImGui::BeginTable("##exjobs", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Job", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("Progress", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, ui::em(11.0f));
            for (const rec::JobView& v : jobs) {
                ImGui::PushID(v.id);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", rec::jobDescription(v).c_str());
                ImGui::SetItemTooltip("%s", v.info.output.c_str());
                ImGui::TableNextColumn();
                if (v.state == rec::JobState::Running) {
                    const std::string label = rec::jobStateText(v);
                    ImGui::ProgressBar(v.progress < 0 ? -1.0f * (float)ImGui::GetTime() : (float)v.progress, ImVec2(-1, 0), label.c_str());
                } else if (v.state == rec::JobState::Failed) {
                    ui::coloredWrapped(ui::vec4(ui::pal().error), v.error.empty() ? "Failed" : v.error.c_str());
                    if (!v.detail.empty()) ImGui::SetItemTooltip("%s", v.detail.c_str());
                } else {
                    ImGui::TextUnformatted(rec::jobStateText(v).c_str());
                }
                ImGui::TableNextColumn();
                if (v.state == rec::JobState::Queued || v.state == rec::JobState::Running) {
                    if (ImGui::SmallButton("Cancel")) session.queue().cancel(v.id);
                } else if (rec::canReveal(v) && ImGui::SmallButton(kReveal)) {
                    platform::revealFile(rec::revealTarget(v));
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        recordTick_ = true;   // the table is live: keep the per-frame step (the finish toast) running
    }
    ImGui::End();
}

}  // namespace vj
