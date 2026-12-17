// What to tell a user who has no (usable) ffmpeg (#1261).  The app shows the command; it never runs it.
#pragma once

#include <set>
#include <string>

namespace vj::rec {

enum class Os { MacOS, Windows, Linux };

struct InstallHint {
    std::string summary;   // one or two sentences for the panel
    std::string command;   // what to copy; empty when there is no host command to give
    std::string url;       // the ffmpeg.org download page
};

// The package managers found on PATH and in the usual install locations: brew port winget scoop choco apt dnf yum
// pacman zypper.  Looks for the executables only; runs nothing.
std::set<std::string> detectPackageManagers();
// True inside a Flatpak sandbox (/.flatpak-info exists).  The caller passes the answer to chooseInstallHint().
bool runningInFlatpak();
// First match wins per platform; see the table in the design spec.  `tooOld` changes the summary, not the command.
InstallHint chooseInstallHint(Os os, const std::set<std::string>& managers, bool flatpak, bool tooOld);

}  // namespace vj::rec
