#include "record/install_hint.h"

#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "record/proc.h"

namespace vj::rec {

namespace {

const char* const kDownloadUrl = "https://ffmpeg.org/download.html";

struct Row {
    const char* manager;
    const char* label;     // how the summary names the manager
    const char* command;
};

// Package names were checked against each manager's index (see the task report); do not edit one without evidence.
const Row kMac[] = {
    {"brew", "Homebrew", "brew install ffmpeg"},
    {"port", "MacPorts", "sudo port install ffmpeg"},
};
const Row kWindows[] = {
    {"winget", "winget", "winget install Gyan.FFmpeg"},
    {"scoop", "Scoop", "scoop install ffmpeg"},
    {"choco", "Chocolatey", "choco install ffmpeg"},
};
const Row kLinux[] = {
    {"apt", "apt", "sudo apt install ffmpeg"},
    {"dnf", "dnf", "sudo dnf install ffmpeg-free"},
    {"yum", "yum", "sudo yum install ffmpeg"},
    {"pacman", "pacman", "sudo pacman -S ffmpeg"},
    {"zypper", "zypper", "sudo zypper install ffmpeg"},
};

template <size_t N>
bool firstMatch(const Row (&rows)[N], const std::set<std::string>& managers, const Row*& hit)
{
    for (const Row& r : rows) {
        if (managers.count(r.manager)) {
            hit = &r;
            return true;
        }
    }
    return false;
}

}  // namespace

std::set<std::string> detectPackageManagers()
{
    static const char* const kNames[] = {"brew", "port", "winget", "scoop", "choco", "apt", "dnf", "yum", "pacman", "zypper"};
    std::vector<std::string> dirs = pathDirs();
    // A GUI app on macOS does not inherit the shell's PATH.
    for (const char* d : {"/opt/homebrew/bin", "/usr/local/bin", "/opt/local/bin"}) dirs.push_back(d);
    std::set<std::string> found;
    for (const char* n : kNames) {
        if (!findExecutable(n, dirs).empty()) found.insert(n);
    }
    return found;
}

bool runningInFlatpak()
{
    std::error_code ec;
    return std::filesystem::exists("/.flatpak-info", ec);
}

InstallHint chooseInstallHint(Os os, const std::set<std::string>& managers, bool flatpak, bool tooOld)
{
    InstallHint h;
    h.url = kDownloadUrl;
    const std::string lead = tooOld ? "ffmpeg is too old (5.1 or newer is needed). " : "ffmpeg was not found. ";

    if (flatpak) {
        // The Flatpak ships /app/bin/ffmpeg (#1276), so this is a broken install or a user-chosen program that failed.
        // The sandbox cannot see the host's ffmpeg, so no install command is named.  (The Recording tab shows the
        // "not found" / "too old" line itself, above this text.)
        h.summary = "This Flatpak includes its own ffmpeg, but it is missing or unusable. Reinstall the app, or choose an ffmpeg program in a folder the app can read.";
        return h;
    }

    const Row* hit = nullptr;
    bool found = false;
    switch (os) {
        case Os::MacOS: found = firstMatch(kMac, managers, hit); break;
        case Os::Windows: found = firstMatch(kWindows, managers, hit); break;
        case Os::Linux: found = firstMatch(kLinux, managers, hit); break;
    }
    if (found) {
        h.summary = lead + std::string("Install it with ") + hit->label + ", then choose Check again.";
        h.command = hit->command;
        return h;
    }

    switch (os) {
        case Os::MacOS:
            h.summary = lead + "Install Homebrew (https://brew.sh) and then ffmpeg with it, or download ffmpeg from ffmpeg.org "
                               "and choose it with Choose ffmpeg.";
            break;
        case Os::Windows:
            h.summary = lead + "Download ffmpeg from ffmpeg.org and choose it with Choose ffmpeg.";
            break;
        case Os::Linux:
            h.summary = lead + "Install the ffmpeg package with your distribution's package manager, or download ffmpeg from "
                               "ffmpeg.org and choose it with Choose ffmpeg.";
            break;
    }
    return h;
}

}  // namespace vj::rec
