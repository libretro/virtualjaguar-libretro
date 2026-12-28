#include "desktop_updates.h"

#include "app.h"
#include "build_channel.h"
#include "http.h"
#include "neuro/neuro_json.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <future>
#include <string_view>
#include <system_error>

namespace vj::desktop_updates {
namespace {

constexpr char kReleaseApi[] = "https://api.github.com/repos/libretro/virtualjaguar-libretro/";
constexpr char kStableDownloads[] = "https://github.com/libretro/virtualjaguar-libretro/releases/latest";
constexpr Uint64 kDayMs = 24ull * 60 * 60 * 1000;
Uint64 nextCheck = 0;
bool attempted = false;
constexpr char kCheckError[] = "Could not check for a Virtual Jaguar update.";
std::atomic<bool> cancelled{false};
std::future<std::string> pending;

bool parseVersion(std::string_view version, std::array<unsigned, 3>& parts)
{
    const char* position = version.data();
    const char* end = position + version.size();
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto parsed = std::from_chars(position, end, parts[i]);
        if (parsed.ec != std::errc{})
            return false;
        if (i + 1 == parts.size())
            return parsed.ptr == end;
        if (parsed.ptr == end || *parsed.ptr != '.')
            return false;
        position = parsed.ptr + 1;
    }
    return false;
}

bool getJson(const char* endpoint, neuro::Json& result)
{
    http::Options options;
    options.followRedirects = false;
    http::Response response;
    if (!http::get(std::string(kReleaseApi) + endpoint, response, 1024 * 1024, &cancelled, options)
        || response.status != 200)
        return false;
    std::string error;
    return neuro::Json::parse(std::string(response.body.begin(), response.body.end()), result, error);
}

std::string check(bool nightly, const std::string& coreVersion, bool manual)
{
    neuro::Json release;
    if (!getJson(nightly ? "releases/tags/nightly-build" : "releases/latest", release))
        return manual ? kCheckError : "";
    const std::string& tag = release["tag_name"].asString();
    std::string label;
    if (nightly) {
        if (tag != "nightly-build") return manual ? kCheckError : "";
        label = "nightly";
    } else {
        std::array<unsigned, 3> remote{}, local{};
        if (tag.size() < 2 || tag.front() != 'v' || !parseVersion(std::string_view(tag).substr(1), remote)
            || !parseVersion(VJ_APP_VERSION, local))
            return manual ? kCheckError : "";
        if (remote < local || (remote == local && std::string_view(kBuildChannel) == "release"))
            return manual ? "You already have the latest release or a newer build." : "";
        label = tag.substr(1);
    }

#if defined(__APPLE__)
    constexpr char kZipSuffix[] = "-macos-universal.zip";
#elif defined(_M_ARM64) || defined(__aarch64__)
    constexpr char kZipSuffix[] = "-windows-arm64.zip";
#else
    constexpr char kZipSuffix[] = "-windows-x64.zip";
#endif
    const std::string zipName = "VirtualJaguar-" + label + kZipSuffix;
    bool hasZip = false;
    for (const auto& asset : release["assets"].items()) {
        if (asset["name"].asString() == zipName) {
            hasZip = true;
            break;
        }
    }
    if (!hasZip) return manual ? "The selected channel has no desktop ZIP for this platform." : "";

    if (nightly) {
        neuro::Json ref;
        if (!getJson("git/ref/tags/nightly-build", ref)) return manual ? kCheckError : "";
        const std::string& sha = ref["object"]["sha"].asString();
        const auto separator = coreVersion.find(' ');
        if (sha.size() != 40 || separator == std::string::npos)
            return manual ? kCheckError : "";
        auto commit = std::string_view(coreVersion).substr(separator + 1);
        commit = commit.substr(0, commit.find(' '));  // optional build timestamp
        if (commit.size() < 7 || commit.find_first_not_of("0123456789abcdef") != std::string_view::npos)
            return manual ? kCheckError : "";
        if (std::string_view(sha).substr(0, commit.size()) == commit)
            return manual ? "Your build matches the current nightly commit." : "";
    }
    return nightly ? "A Virtual Jaguar nightly is available. See Settings > Interface > Updates."
                   : "Virtual Jaguar " + label + " is available. See Settings > Interface > Updates.";
}

}  // namespace

bool available(const App& app)
{
    if (std::string_view(kBuildChannel) == "dev" || app.paths.instance != 1) return false;
#if defined(__APPLE__) && !defined(VJ_MAC_APP_STORE) && !defined(VJ_MAC_DIRECT_SPARKLE)
    return true;
#elif defined(_WIN32)
    return app.paths.portable;
#else
    return false;
#endif
}

bool busy() { return pending.valid(); }

bool nightlyChannel(const App& app)
{
    return app.cfg.get("updates.channel", kBuildChannel) == "nightly";
}

const char* downloadsUrl(const App& app)
{
    return nightlyChannel(app) ? kNightlyReleaseUrl : kStableDownloads;
}

bool start(const App& app, bool manual)
{
    if (!available(app) || busy()) return false;
    cancelled.store(false);
    try {
        pending = std::async(std::launch::async, check, nightlyChannel(app),
                             std::string(app.host.coreVersion()), manual);
        // A manual check can satisfy a due check without delaying a future one.
        if (!manual || SDL_GetTicks() >= nextCheck) {
            attempted = true;
            nextCheck = SDL_GetTicks() + kDayMs;
        }
        return true;
    } catch (const std::system_error&) {
        // Retry failed worker creation without spinning on every UI frame.
        if (!manual) nextCheck = SDL_GetTicks() + 60000;
        return false;
    }
}

static std::string poll()
{
    if (!pending.valid() || pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return {};
    try {
        return pending.get();
    } catch (const std::exception&) {
        return kCheckError;
    }
}

void frame(App& app)
{
    if (!available(app)) return;
    const auto message = poll();
    if (!message.empty()) app.toast(message, 8.0);
    const int mode = app.cfg.getInt("updates.check_mode", 0);
    if (((mode == 1 && !attempted) || mode == 2) && SDL_GetTicks() >= nextCheck) {
        start(app, false);
    }
}

void stop()
{
    cancelled.store(true);
    if (pending.valid()) {
        pending.wait();
        pending = {};
    }
}

}  // namespace vj::desktop_updates
