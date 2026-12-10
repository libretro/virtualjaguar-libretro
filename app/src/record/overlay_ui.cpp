// Settings > Recording > Overlays (#1272): choose the overlay set a recording or a stream uses, and edit the sets.  The editor's logic is in
// overlay_editor.cpp (and unit tested); this file only lays it out.  Compiled only outside the Mac App Store edition.
//
// NOT SEEN IN A WINDOW when it was written: it builds and the logic under it is tested, but how it looks is unchecked.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "app.h"
#include "imgui.h"
#include "platform/file_access.h"
#include "record/overlay_editor.h"
#include "record/overlay_store.h"
#include "record/record_ui_state.h"
#include "ui_util.h"
#include "video.h"

namespace vj {

namespace {

// File dialogs answer on whatever thread SDL likes: the answer waits here for the UI thread.
std::mutex g_ovlMailMu;
bool g_ovlMailSet = false;
int g_ovlMailField = 0;
std::string g_ovlMailPath;

struct PickCtx {
    int field;
};
PickCtx g_pickCtx[3] = {{0}, {1}, {2}};   // 0 image, 1 font, 2 watched file

void SDLCALL pathPicked(void* ud, const char* const* list, int)
{
    std::lock_guard<std::mutex> lk(g_ovlMailMu);
    if (!list || !list[0]) return;   // cancelled or failed: ignored
    g_ovlMailSet = true;
    g_ovlMailField = static_cast<PickCtx*>(ud)->field;
    g_ovlMailPath = list[0];
}

// A std::string edited through a fixed buffer.  Returns true when the text changed.
bool inputStr(const char* label, std::string& s, size_t maxBytes, const char* hint = nullptr)
{
    char buf[2200];
    const size_t cap = std::min(sizeof buf, maxBytes + 1);
    std::snprintf(buf, cap, "%s", s.c_str());
    const bool changed = hint ? ImGui::InputTextWithHint(label, hint, buf, cap) : ImGui::InputText(label, buf, cap);
    if (changed) s = buf;
    return changed;
}

const char* const kAnchorNames[9] = {"Top left", "Top", "Top right", "Left", "Centre", "Right", "Bottom left", "Bottom", "Bottom right"};

ImVec4 argbToVec(uint32_t c)
{
    return ImVec4(float((c >> 16) & 255u) / 255.0f, float((c >> 8) & 255u) / 255.0f, float(c & 255u) / 255.0f, float(c >> 24) / 255.0f);
}
uint32_t vecToArgb(const ImVec4& v)
{
    auto b = [](float x) { return uint32_t(std::min(255.0f, std::max(0.0f, x * 255.0f + 0.5f))); };
    return (b(v.w) << 24) | (b(v.x) << 16) | (b(v.y) << 8) | b(v.z);
}

}  // namespace

void App::drawOverlaysSection()
{
    RecordUiState& u = recUi();
    if (!u.overlays || u.ovlLastFrame + 1 < ImGui::GetFrameCount()) {   // the section was not drawn last frame: the file may have changed meanwhile
        if (!u.overlays) u.overlays = std::make_unique<rec::OverlayStore>(paths.root + "recording-overlays.ini");
        else if (!u.ovl.open) u.overlays->reload();
    }
    u.ovlLastFrame = ImGui::GetFrameCount();
    rec::OverlayStore& store = *u.overlays;
    rec::OverlayEditor& ed = u.ovl;

    ImGui::Spacing();
    ImGui::SeparatorText("Overlays");
    ImGui::TextWrapped("Draw text, game statistics and pictures over the recording or the stream. They are never on the game's own screen.");

    {   // a file picked in a dialog
        std::lock_guard<std::mutex> lk(g_ovlMailMu);
        if (g_ovlMailSet) {
            g_ovlMailSet = false;
            if (ed.open) {
                if (g_ovlMailField == 2) ed.set.watchFile = g_ovlMailPath;
                else if (ed.selected >= 0 && size_t(ed.selected) < ed.set.items.size()) {
                    if (g_ovlMailField == 0) ed.set.items[size_t(ed.selected)].image = g_ovlMailPath;
                    else ed.set.items[size_t(ed.selected)].font = g_ovlMailPath;
                }
                ed.touch();
            }
        }
    }

    // ---- which set --------------------------------------------------------------------------------------------------------------------
    const std::string eff = effectiveOverlayName();
    const std::vector<std::string> names = store.names();
    {
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        if (ImGui::BeginCombo("Overlay set", eff.empty() ? "None" : eff.c_str())) {
            if (ImGui::Selectable("None", eff.empty())) {
                recCliOverlay_.clear();
                setRecordingSetting("record.overlay", "");
            }
            for (const std::string& n : names)
                if (ImGui::Selectable(n.c_str(), n == eff)) {
                    recCliOverlay_.clear();
                    setRecordingSetting("record.overlay", n);
                }
            ImGui::EndCombo();
        }
        if (!recCliOverlay_.empty()) ui::hint("--record-overlay sets this for now. It is not saved.");
        if (!eff.empty() && !store.find(eff))
            ui::coloredWrapped(ui::vec4(ui::pal().warning), ("The overlay set \"" + eff + "\" is not there. Recordings start without overlays.").c_str());
        ui::hint("A recording and a stream both use the set chosen here. It is applied when a recording or a stream starts.");
    }
    if (ImGui::Button("New set")) {
        rec::OverlaySet s;
        std::string n = "New overlay";
        for (int i = 2; store.find(n); ++i) n = "New overlay " + std::to_string(i);
        s.name = n;
        ed.begin(s, true);
        ed.addItem(rec::OverlayKind::Text);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(eff.empty() || !store.find(eff));
    if (ImGui::Button("Edit")) ed.begin(*store.find(eff), false);
    ImGui::SameLine();
    if (ImGui::Button("Duplicate")) {
        const std::string n = store.duplicate(eff);
        if (n.empty()) toast("Could not save the overlay set", 4.0, 2);
        else if (const rec::OverlaySet* d = store.find(n)) ed.begin(*d, false);
    }
    ImGui::SameLine();
    if (ImGui::Button("Delete")) ImGui::OpenPopup("Delete overlay set?");
    ImGui::EndDisabled();
    if (ImGui::BeginPopupModal("Delete overlay set?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete \"%s\"?", eff.c_str());
        if (ImGui::Button("Delete")) {
            const std::string gone = eff;
            if (store.remove(gone)) {
                if (recOverlayName_ == gone) setRecordingSetting("record.overlay", "");
                if (ed.open && ed.original == gone) ed.close();
            } else {
                toast("Could not delete the overlay set", 4.0, 2);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!ed.open) {
        for (const std::string& p : store.loadProblems()) ui::coloredWrapped(ui::vec4(ui::pal().warning), p.c_str());
        return;
    }

    // ---- the editor -------------------------------------------------------------------------------------------------------------------
    ImGui::Spacing();
    ImGui::SeparatorText(ed.isNew ? "New overlay set" : "Edit overlay set");
    {
        ImGui::SetNextItemWidth(ui::fitWidth(0.6f, 14.0f, 28.0f));
        if (inputStr("Name", ed.set.name, rec::kOverlayMaxNameBytes)) ed.touch();
        if (inputStr("Watched file", ed.set.watchFile, rec::kOverlayMaxPathBytes, "optional: a file of name=value lines")) ed.touch();
        ImGui::SameLine();
        if (ImGui::Button("Choose\xE2\x80\xA6##watch") && window()) files::openFile(pathPicked, &g_pickCtx[2], window(), nullptr, 0, nullptr, false);
        ui::hint("Another program can write lines like score=1200 into this file while you record; an item shows it as ${score}. The file is read ten times a second and is never run.");
    }
    // static values
    if (ImGui::TreeNode("Values of this set")) {
        for (size_t i = 0; i < ed.set.values.size(); ++i) {
            ImGui::PushID(int(i));
            std::string name = ed.set.values[i].first, val = ed.set.values[i].second;
            ImGui::SetNextItemWidth(ui::em(9));
            const bool a = inputStr("##n", name, rec::kOverlayMaxNameBytes);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ui::em(14));
            const bool b = inputStr("##v", val, rec::kOverlayMaxValueBytes);
            if (a || b) {
                if (rec::validVarName(name) && !rec::isBuiltinVar(name)) {
                    ed.set.values[i] = {name, val};
                    ed.touch();
                }
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) {
                ed.removeValue(i);
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
        if (ImGui::SmallButton("Add a value")) {
            std::string n = "value";
            for (int i = 2; std::any_of(ed.set.values.begin(), ed.set.values.end(), [&](const auto& kv) { return kv.first == n; }); ++i) n = "value" + std::to_string(i);
            ed.setValue(n, "");
        }
        ui::hint("A name is letters, digits and _ . -. The built-in names (frame, time, fps...) cannot be used.");
        ImGui::TreePop();
    }
    // items
    ImGui::TextUnformatted("Items");
    {
        ImGui::BeginChild("##ovlitems", ImVec2(ui::em(14), ui::em(9)), ImGuiChildFlags_Borders);
        for (size_t i = 0; i < ed.set.items.size(); ++i) {
            const rec::OverlayItem& it = ed.set.items[i];
            const std::string label = (it.enabled ? "" : "(off) ") + (it.name.empty() ? std::string("Item") : it.name) + "###item" + std::to_string(i);
            if (ImGui::Selectable(label.c_str(), ed.selected == int(i))) ed.selected = int(i);
        }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginGroup();
        if (ImGui::Button("Add text")) ed.addItem(rec::OverlayKind::Text);
        if (ImGui::Button("Add stats")) ed.addItem(rec::OverlayKind::Stats);
        if (ImGui::Button("Add image")) ed.addItem(rec::OverlayKind::Image);
        ImGui::BeginDisabled(ed.selected < 0);
        if (ImGui::Button("Up")) ed.moveItem(ed.selected, -1);
        ImGui::SameLine();
        if (ImGui::Button("Down")) ed.moveItem(ed.selected, +1);
        if (ImGui::Button("Duplicate item")) ed.duplicateItem(ed.selected);
        ImGui::SameLine();
        if (ImGui::Button("Remove item")) ed.removeItem(ed.selected);
        ImGui::EndDisabled();
        ImGui::EndGroup();
    }
    if (ed.selected >= 0 && size_t(ed.selected) < ed.set.items.size()) {
        rec::OverlayItem& it = ed.set.items[size_t(ed.selected)];
        bool ch = false;
        ImGui::PushID(ed.selected);
        ImGui::SetNextItemWidth(ui::fitWidth(0.5f, 12.0f, 24.0f));
        ch |= inputStr("Item name", it.name, rec::kOverlayMaxNameBytes);
        ch |= ImGui::Checkbox("Shown", &it.enabled);
        int kind = int(it.kind);
        const char* kinds[] = {"Text", "Statistics", "Image"};
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::Combo("Type", &kind, kinds, 3)) {
            it.kind = static_cast<rec::OverlayKind>(kind);
            if (it.kind == rec::OverlayKind::Stats && it.stats.empty()) it.stats = {"fps", "speed", "dropped"};
            ch = true;
        }
        if (it.kind == rec::OverlayKind::Text) {
            char buf[rec::kOverlayMaxTemplateBytes + 1];
            std::snprintf(buf, sizeof buf, "%s", it.text.c_str());
            if (ImGui::InputTextMultiline("Text", buf, sizeof buf, ImVec2(ui::fitWidth(0.7f, 16.0f, 32.0f), ImGui::GetTextLineHeight() * 4.5f))) {
                it.text = buf;
                ch = true;
            }
            ui::hint("${name} is replaced by a value: frame, time, time.ms, fps, speed, dropped, title, crc, date, clock, debug.state, debug.target, debug.pc, or your own. $$ is a dollar sign.");
        } else if (it.kind == rec::OverlayKind::Stats) {
            for (const rec::OverlayVarInfo& v : rec::overlayBuiltinVars()) {
                bool on = std::find(it.stats.begin(), it.stats.end(), v.name) != it.stats.end();
                if (ImGui::Checkbox(v.name, &on)) {
                    ed.toggleStat(ed.selected, v.name);
                    ch = false;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", v.what);
            }
        } else {
            ch |= inputStr("Image file", it.image, rec::kOverlayMaxPathBytes, "PNG, JPEG, GIF or SVG");
            ImGui::SameLine();
            if (ImGui::Button("Choose\xE2\x80\xA6##img") && window()) files::openFile(pathPicked, &g_pickCtx[0], window(), nullptr, 0, nullptr, false);
        }
        if (it.kind != rec::OverlayKind::Image) {
            ch |= inputStr("Font file", it.font, rec::kOverlayMaxPathBytes, "empty: the built-in font (a TrueType file)");
            ImGui::SameLine();
            if (ImGui::Button("Choose\xE2\x80\xA6##font") && window()) files::openFile(pathPicked, &g_pickCtx[1], window(), nullptr, 0, nullptr, false);
        }
        int anchor = int(it.anchor);
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::Combo("Anchor", &anchor, kAnchorNames, 9)) {
            it.anchor = static_cast<rec::Anchor>(anchor);
            ch = true;
        }
        float ox = float(it.offsetX), oy = float(it.offsetY), sz = float(it.size), pad = float(it.padding), op = float(it.opacity);
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::DragFloat("Across %", &ox, 0.1f, -100.0f, 100.0f, "%.1f")) { it.offsetX = ox; ch = true; }
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::DragFloat("Down %", &oy, 0.1f, -100.0f, 100.0f, "%.1f")) { it.offsetY = oy; ch = true; }
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::DragFloat(it.kind == rec::OverlayKind::Image ? "Height %" : "Size %", &sz, 0.1f, 0.5f, 100.0f, "%.1f")) { it.size = sz; ch = true; }
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::DragFloat("Padding %", &pad, 0.05f, 0.0f, 50.0f, "%.2f")) { it.padding = pad; ch = true; }
        ImGui::SetNextItemWidth(ui::fitWidth(0.4f, 10.0f, 18.0f));
        if (ImGui::DragFloat("Opacity %", &op, 0.5f, 0.0f, 100.0f, "%.0f")) { it.opacity = op; ch = true; }
        ui::hint("Offsets, size and padding are percentages of the recorded picture, so a set looks the same at any size. At an edge anchor the offset is a margin from that edge.");
        ImVec4 c = argbToVec(it.color), bg = argbToVec(it.background);
        if (it.kind != rec::OverlayKind::Image && ImGui::ColorEdit4("Text colour", &c.x, ImGuiColorEditFlags_AlphaBar)) { it.color = vecToArgb(c); ch = true; }
        if (ImGui::ColorEdit4("Background", &bg.x, ImGuiColorEditFlags_AlphaBar)) { it.background = vecToArgb(bg); ch = true; }
        ImGui::PopID();
        if (ch) ed.touch();
    }
    // problems and the preview
    for (const std::string& p : ed.problems()) ui::coloredWrapped(ui::vec4(ui::pal().warning), p.c_str());
    for (const std::string& p : ed.saveBlockers()) ui::coloredWrapped(ui::vec4(ui::pal().error), p.c_str());
    for (const std::string& p : ed.errors) ui::coloredWrapped(ui::vec4(ui::pal().error), p.c_str());
    {   // redrawn when something changed, and not more than ten times a second while it does
        const double t = now();
        if (rec::previewNeedsRender(u.ovlPreviewGen, ed.rev, u.ovlPreviewTex != 0, t - u.ovlPreviewAt)) {
            std::vector<std::string> notes;
            const rec::Bitmap pic = rec::renderOverlayPreview(rec::sanitizedSet(ed.set), 2, notes);
            std::vector<unsigned char> rgba(pic.px.size() * 4);
            for (size_t i = 0; i < pic.px.size(); ++i) {
                rgba[i * 4 + 0] = (unsigned char)(pic.px[i] >> 16);
                rgba[i * 4 + 1] = (unsigned char)(pic.px[i] >> 8);
                rgba[i * 4 + 2] = (unsigned char)pic.px[i];
                rgba[i * 4 + 3] = 255;
            }
            if (u.ovlPreviewTex) VideoOut::destroyTexture(u.ovlPreviewTex);
            u.ovlPreviewTex = VideoOut::createTextureRGBA(rgba.data(), pic.w, pic.h);
            u.ovlPreviewW = pic.w;
            u.ovlPreviewH = pic.h;
            u.ovlPreviewGen = ed.rev;
            u.ovlPreviewAt = t;
            u.ovlNotes = notes;
        }
        for (const std::string& n : u.ovlNotes) ui::coloredWrapped(ui::vec4(ui::pal().warning), n.c_str());
        if (u.ovlPreviewTex) {
            const float w = std::min(ImGui::GetContentRegionAvail().x, ui::em(26));
            ImGui::Image(ImTextureID((intptr_t)u.ovlPreviewTex), ImVec2(w, w * float(u.ovlPreviewH) / float(std::max(1, u.ovlPreviewW))));
            ui::hint("A sample picture with sample values. The real recording shows the real ones.");
        }
    }
    // save / cancel
    if (ImGui::Button("Save")) {
        std::string err;
        ed.errors.clear();
        if (!ed.saveBlockers().empty()) {
            ed.errors = ed.saveBlockers();
        } else if (!ed.original.empty() && ed.original != ed.set.name && store.find(ed.set.name)) {
            ed.errors.push_back("There is already an overlay set with that name.");
        } else if (ed.isNew && store.find(ed.set.name)) {
            ed.errors.push_back("There is already an overlay set with that name.");
        } else if (store.save(ed.set, err)) {
            if (!ed.original.empty() && ed.original != ed.set.name) {
                store.remove(ed.original);
                if (recOverlayName_ == ed.original) setRecordingSetting("record.overlay", ed.set.name);
            }
            if (ed.isNew) setRecordingSetting("record.overlay", ed.set.name);
            recCliOverlay_.clear();
            ed.close();
            if (u.ovlPreviewTex) {
                VideoOut::destroyTexture(u.ovlPreviewTex);
                u.ovlPreviewTex = 0;
                u.ovlPreviewGen = 0;
            }
            return;
        } else {
            ed.errors.push_back(err);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
        ed.close();
        if (u.ovlPreviewTex) {
            VideoOut::destroyTexture(u.ovlPreviewTex);
            u.ovlPreviewTex = 0;
            u.ovlPreviewGen = 0;
        }
    }
}

}  // namespace vj
