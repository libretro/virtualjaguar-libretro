#pragma once

#include "desktop_updates.h"
#include "neuro/neuro_json.h"
#include <string_view>

namespace vj::desktop_updates {
inline Channel parseChannel(std::string_view name)
{
    if (name == "nightly") return Channel::Nightly;
    if (name == "candidate" || name == "prerelease") return Channel::Candidate;
    return Channel::Release;
}

struct Preview {
    Channel channel = Channel::Nightly;
    std::string uploaded;
    std::string commit;
};

// Rolling releases reuse their release records. Compare the platform artifacts,
// not release creation dates or the order of GitHub's releases list.
inline void consider(Preview& best, const neuro::Json& release, Channel expected, const char* suffix)
{
    const bool rc = expected == Channel::Candidate;
    if (release["tag_name"].asString() != (rc ? "release-candidate" : "nightly-build")
        || release["draft"].asBool()) return;
    const std::string name = std::string(rc ? "VirtualJaguar-prerelease" : "VirtualJaguar-nightly") + suffix;
    for (const auto& asset : release["assets"].items()) {
        const auto& date = asset["updated_at"].asString();
        if (asset["name"].asString() != name || asset["state"].asString() != "uploaded"
            || date <= best.uploaded) continue;

        // The rolling tag can retain old ZIPs when a platform skipped this build.
        // Only advertise an asset listed in this publication's checksum block.
        // This checks freshness, not authenticity. Installation stays external.
        const auto& digest = asset["digest"].asString();
        if (digest.size() != 71 || digest.compare(0, 7, "sha256:") != 0) continue;
        const auto& body = release["body"].asString();
        const auto line = digest.substr(7) + "  " + name;
        const auto pos = body.find(line);
        if (pos == std::string::npos || (pos && body[pos - 1] != '\n')) continue;
        const auto end = pos + line.size();
        if (end < body.size() && body[end] != '\n' && body[end] != '\r') continue;
        best = {expected, date, release["target_commitish"].asString()};
    }
}

enum class Lookup { Found, Missing, Failed };

// A missing rolling tag is normal between releases. A failed request leaves
// the comparison incomplete, so never redirect to a potentially older feed.
template <typename Fetch>
Lookup lookupPreview(Channel selected, const char* suffix, Preview& result, Fetch fetch)
{
    Preview best;
    for (Channel lane : {Channel::Nightly, Channel::Candidate}) {
        if (lane == Channel::Nightly && selected != Channel::Nightly) continue;
        const auto tag = lane == Channel::Nightly ? "nightly-build" : "release-candidate";
        neuro::Json release;
        const auto status = fetch((std::string("releases/tags/") + tag).c_str(), release);
        if (status == Lookup::Missing) continue;
        if (status == Lookup::Failed || release["tag_name"].asString() != tag) return Lookup::Failed;
        consider(best, release, lane, suffix);
    }
    if (best.uploaded.empty()) return Lookup::Missing;
    result = best;
    return Lookup::Found;
}

inline bool sameRevision(std::string_view version, std::string_view sha)
{
    const auto space = version.find(' ');
    if (space == version.npos || sha.size() != 40) return false;
    version.remove_prefix(space + 1);
    auto id = version.substr(0, version.find(' '));
    if (id.size() >= 6 && id.substr(id.size() - 6) == "-dirty") id.remove_suffix(6);
    return id.size() >= 7 && sha.find_first_not_of("0123456789abcdef") == sha.npos
        && sha.substr(0, id.size()) == id;
}
} // namespace vj::desktop_updates
