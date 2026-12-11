#include <algorithm>

#include "app.h"
#include "imgui.h"
#include "ui_util.h"
#include "window_chrome.h"

namespace vj {

const char* serverStatusText(const ContentServerTab& tab) {
    switch (tab.status) {
    case ContentServerTab::Status::Unchecked: return "not checked yet";
    case ContentServerTab::Status::Refreshing: return "refreshing";
    case ContentServerTab::Status::Online: return "online";
    case ContentServerTab::Status::Offline: return "offline";
    case ContentServerTab::Status::AuthFailed: return "sign-in failed";
    }
    return "";
}

namespace {

void drawServer(App& app, ContentServerBrowser& manager, ContentServerTab& tab, size_t index, int& remove) {
    ImGui::TextDisabled("%s, %s", tab.protocol == ecs::Protocol::RomM ? "RomM" : "Emulation Server", tab.origin.c_str());
    ImGui::Text("Status: %s, %zu games", serverStatusText(tab), tab.games.size());
    ImGui::BeginDisabled(tab.refreshing());
    ImGui::SetNextItemWidth(ui::fitWidth(0.7f, 14, 42));
    ImGui::InputText("Access token", tab.token, sizeof tab.token, ImGuiInputTextFlags_Password);
    ImGui::Checkbox("Remember token in credential store", &tab.rememberToken);
    if (!tab.credentialNotice.empty()) ImGui::TextWrapped("%s", tab.credentialNotice.c_str());
    if (tab.protocol == ecs::Protocol::RomM)
        ui::hint("Use a RomM client API token with platforms.read and roms.read.");
    else
        ui::hint("Use an Emulation Server device or guest token. Admitted LAN clients can leave it empty.");
    ui::Flow flow;
    if (ImGui::Button("Save and refresh")) {
        manager.saveToken(tab);
        tab.refresh();
    }
    flow.next(ui::Flow::buttonW("Show in library"));
    if (ImGui::Button("Show in library")) {
        manager.select(int(index));
        app.library.show = true;
    }
    flow.next(ui::Flow::buttonW("Forget server"));
    ImGui::BeginDisabled(tab.busy);   // not while a download writes into its cache
    if (ImGui::Button("Forget server")) remove = int(index);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (tab.refreshing() && ImGui::Button("Cancel refresh")) tab.cancelRefresh();
    if (!tab.message.empty()) ImGui::TextWrapped("%s", tab.message.c_str());
}

} // namespace

void drawContentServers(App& app) {
    ContentServerBrowser& manager = app.contentServers;
    if (!manager.startupRefreshed) {   // once per run: every server's status (and fresh list) without opening its tab
        manager.startupRefreshed = true;
        for (auto& tab : manager.tabs) tab->refresh();
    }
    for (auto& tab : manager.tabs) {
        tab->pump();
        if (tab->patchReady) {
            std::string error;
            if (app.bootServerPatch(*tab->patchReady, error)) {
                if (app.library.hideOnLaunch) app.library.show = false;
            } else tab->message = std::move(error);
            tab->patchReady.reset();
        }
        if (tab->launchReady) {
            tab->launchReady = false;
            if (tab->copiedToLibrary) app.library.rescan();
            if (app.openContent(tab->readyPath) && app.library.hideOnLaunch) app.library.show = false;
        }
    }
    if (!manager.show) return;
    ui::nextWindow(40.0f, 34.0f, 26.0f, 20.0f);
    const bool expanded = ui::beginWindow("Servers", &manager.show);
    ui::keepOnScreen();
    int remove = -1;
    bool add = false;
    if (expanded) {
        ui::hint("Each server is a tab in the game library. Its game list is saved, so it shows even when the "
                 "server is offline.");
        for (size_t i = 0; i < manager.tabs.size(); ++i) {
            auto& tab = *manager.tabs[i];
            ImGui::PushID(tab.credentialKey().c_str());
            std::string header = tab.name + " (" + serverStatusText(tab) + ")###server";
            if (ImGui::CollapsingHeader(header.c_str(), tab.status == ContentServerTab::Status::AuthFailed ||
                                                            tab.token[0] == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0))
                drawServer(app, manager, tab, i, remove);
            ImGui::PopID();
        }
        ImGui::SeparatorText("Add a server");
        const char* protocols[] = {"Emulation Server", "RomM"};
        ImGui::Combo("Server type", &manager.protocol, protocols, 2);
        ImGui::InputText("Name", manager.name, sizeof manager.name);
        ImGui::InputText("Server address", manager.address, sizeof manager.address);
        if (!manager.message.empty()) ImGui::TextWrapped("%s", manager.message.c_str());
        add = ImGui::Button("Add server");
    }
    ImGui::End();
    if (remove >= 0) manager.forget(size_t(remove));
    if (add && manager.add()) {
        // A new server opens with its token field; the list loads once the token is saved (or now, for an open server).
        manager.tabs.back()->refresh();
    }
}

} // namespace vj
