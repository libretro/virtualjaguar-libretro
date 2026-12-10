// Batch export, the window (#1273): File > Export recordings...  Pick recordings and presets, press Start, watch the table.
// The decisions (which jobs, what they are called, which presets work, the table's text) are in export_plan.cpp, the queue in
// export_queue.cpp, the ffmpeg job in export_job_ffmpeg.cpp; this file only draws and hands over.  Nothing here touches the
// Recorder or the emulator: an export runs while a game plays or records.
//
// Threads: everything below runs on the UI thread.  The queue's worker and the ffmpeg probe are the session's (export_session.h);
// the file dialogs answer on a thread of SDL's, into a mailbox that drawExportWindow() empties.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "app.h"
#include "imgui.h"
#include "paths.h"
#include "platform/file_access.h"
#include "platform/platform.h"
#include "record/export_plan.h"
#include "record/export_session.h"
#include "record/record_flow.h"
#include "record/record_presets.h"
#include "record/record_ui_state.h"
#include "ui_util.h"
#include "window_chrome.h"

namespace vj {

namespace {

std::mutex g_mu;
std::vector<std::string> g_files;   // chosen in the dialog, not yet taken
std::string g_folder;
bool g_folderSet = false;

void SDLCALL filesPicked(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_mu);
    for (; list && *list; ++list) g_files.emplace_back(*list);   // cancelled or failed: nothing
}

void SDLCALL folderPicked(void*, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_folderSet = true;
    g_folder = list && list[0] ? list[0] : "";
}

#ifdef __APPLE__
const char* const kReveal = "Show in Finder";
#elif defined(_WIN32)
const char* const kReveal = "Show in File Explorer";
#else
const char* const kReveal = "Show in file manager";
#endif

}  // namespace

struct ExportUi {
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
    exportOpen_ = true;
    u.nextRefresh = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_files.clear();   // an answer to a dialog from an earlier opening
        g_folderSet = false;
    }
    if (u.ticked.empty()) u.ticked.insert(effectiveRecordPresetName());
    u.session->configure(ffmpegConfig(recFfmpegUser_, recVaapiDevice_));   // the setting may have changed since the window was last open
    u.session->probeAsync();
    recordTick_ = true;
}

bool App::exportBusy() const { return exportUi_ && exportUi_->session && exportUi_->session->queue().busy(); }

void App::exportShutdown()
{
    exportOpen_ = false;
    exportUi_.reset();   // ~ExportSession: every job cancelled (partial outputs removed), the worker and the probe joined
}

// Once per UI frame while recordTick_ is set (record_ui.cpp keeps it set while exportBusy()): tells the person when the batch ends,
// as the window may be closed by then.
void App::exportFrame()
{
    if (!exportUi_ || !exportUi_->session) return;
    ExportUi& u = *exportUi_;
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

bool App::exportAcceptDrop(const std::string& path, float x, float y)
{
    if (!exportOpen_ || !exportUi_ || !exportUi_->haveWin) return false;
    ExportUi& u = *exportUi_;
    const ImVec2 vp = ImGui::GetMainViewport()->Pos;
    const float px = x + vp.x, py = y + vp.y;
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
        {
            std::lock_guard<std::mutex> lk(g_mu);
            files.swap(g_files);
            folderSet = g_folderSet;
            g_folderSet = false;
            folder = g_folder;
        }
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
            files::openFile(filesPicked, nullptr, window(), kFilters, 2, start.c_str(), true);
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
            files::openFolder(folderPicked, nullptr, window(), u.folderBuf[0] ? u.folderBuf : eff.c_str(), false);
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
        const rec::ExportRequest req = rec::requestFromSelection(sel);
        const bool can = !req.inputs.empty() && !req.presets.empty();
        ImGui::BeginDisabled(!can);
        if (ImGui::Button("Start export")) {
            session.start(req);
            u.files.clear();
            recordTick_ = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (req.inputs.empty()) ui::hint("Add one or more recordings.");
        else if (req.presets.empty()) ui::hint("Tick at least one preset.");
        else ui::hint("%llu file(s) x %llu preset(s) = %llu job(s)", (unsigned long long)req.inputs.size(), (unsigned long long)req.presets.size(),
                      (unsigned long long)(req.inputs.size() * req.presets.size()));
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
