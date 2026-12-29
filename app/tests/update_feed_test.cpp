#include "update_feed.h"
#include <cstdio>

using namespace vj::desktop_updates;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "failed: %s\n", #x); return 1; } } while (0)

int main()
{
    CHECK(parseChannel("dev") == Channel::Release);
    CHECK(parseChannel("release") == Channel::Release);
    CHECK(parseChannel("candidate") == Channel::Candidate);
    CHECK(parseChannel("prerelease") == Channel::Candidate);
    CHECK(parseChannel("nightly") == Channel::Nightly);
    CHECK(parseChannel("invalid") == Channel::Release);

    vj::neuro::Json nightly, rc;
    std::string err;
    CHECK(vj::neuro::Json::parse(R"({
        "tag_name":"nightly-build",
        "body":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa  VirtualJaguar-nightly-macos-universal.zip",
        "assets":[{"digest":"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","name":"VirtualJaguar-nightly-macos-universal.zip","state":"uploaded","updated_at":"2026-12-27T12:00:00Z"}]
    })", nightly, err));
    CHECK(vj::neuro::Json::parse(R"({
        "tag_name":"release-candidate",
        "target_commitish":"bac0907f6ad272e1322507281d7fa5b4214c64bb",
        "body":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa  VirtualJaguar-prerelease-macos-universal.zip",
        "assets":[{"digest":"sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","name":"VirtualJaguar-prerelease-macos-universal.zip","state":"uploaded","updated_at":"2026-12-28T12:00:00Z"},
                  {"name":"VirtualJaguar-prerelease-windows-x64.zip","state":"starter","updated_at":"2026-12-29T12:00:00Z"}]
    })", rc, err));
    Preview best;
    constexpr char mac[] = "-macos-universal.zip";
    consider(best, rc, Channel::Nightly, mac);
    consider(best, rc, Channel::Candidate, "-windows-x64.zip");
    consider(best, rc, Channel::Candidate, "-linux-aarch64.AppImage");
    CHECK(best.uploaded.empty());
    consider(best, nightly, Channel::Nightly, mac);
    CHECK(best.channel == Channel::Nightly && !best.uploaded.empty());
    consider(best, rc, Channel::Candidate, mac);
    consider(best, nightly, Channel::Nightly, mac);
    CHECK(best.channel == Channel::Candidate);
    CHECK(sameRevision("v3.17.0 bac0907-dirty 20261228", best.commit));
    CHECK(sameRevision("v3.17.0 bac0907f", best.commit));
    CHECK(!sameRevision("v3.16.0 unknown-rev", best.commit));
    CHECK(!sameRevision("v3.16.0 bac090", best.commit));
    CHECK(!sameRevision("v3.16.0 12345678", best.commit));
    Preview retained;
    rc.set("body", vj::neuro::Json::string("No macOS build in this publication"));
    consider(retained, rc, Channel::Candidate, mac);
    CHECK(retained.uploaded.empty());
    return 0;
}
