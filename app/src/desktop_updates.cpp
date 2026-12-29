#include "update_feed.h"
#ifdef VJ_WINDOWS_DIRECT_UPDATES
#include "platform/winsparkle_updates.h"
#endif
#ifdef VJ_MAC_DIRECT_SPARKLE
#include "platform/sparkle_macos.h"
#endif

#include "app.h"
#ifdef __linux__
#include "record/install_hint.h"
#endif
#ifdef _WIN32
#include "platform/platform_os.h"
#endif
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
// Read on the UI thread only after the worker has completed.
Channel resolved = Channel::Nightly;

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

Lookup getJson(const char* endpoint, neuro::Json& result)
{
    http::Options options;
    options.followRedirects = false;
    http::Response response;
    if (!http::get(std::string(kReleaseApi) + endpoint, response, 1024 * 1024, &cancelled, options)
        || cancelled.load())
        return Lookup::Failed;
    if (response.status == 404) return Lookup::Missing;
    if (response.status != 200) return Lookup::Failed;
    std::string error;
    return neuro::Json::parse(std::string(response.body.begin(), response.body.end()), result, error)
        && result["assets"].isArray() ? Lookup::Found : Lookup::Failed;
}

std::string check(Channel selected, const std::string& coreVersion, bool manual)
{
#if defined(__APPLE__)
    constexpr char suffix[] = "-macos-universal.zip";
#elif defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    constexpr char suffix[] = "-windows-arm64.zip";
#else
    constexpr char suffix[] = "-windows-x64.zip";
#endif
#elif defined(__aarch64__)
    constexpr char suffix[] = "-linux-aarch64.AppImage";
#elif defined(__x86_64__)
    constexpr char suffix[] = "-linux-x86_64.AppImage";
#else
    return manual ? "No desktop package for this architecture." : "";
    constexpr char suffix[] = "";
#endif
    neuro::Json release;
    if (selected != Channel::Release) {
        Preview best;
        if (selected == Channel::Nightly) resolved = Channel::Nightly;
        const auto status = lookupPreview(selected, suffix, best, getJson);
        if (status == Lookup::Failed) return manual ? kCheckError : "";
        if (status == Lookup::Missing)
            return manual ? "The selected preview has no current package for this platform." : "";
        if (selected == Channel::Nightly) resolved = best.channel;
        if (sameRevision(coreVersion, best.commit))
            return manual ? "Your build matches the selected preview commit." : "";
        return best.channel == Channel::Candidate
            ? "A release candidate is available. See Settings > Interface > Updates."
            : "A nightly is available. See Settings > Interface > Updates.";
    }

    if (getJson("releases/latest", release) != Lookup::Found) return manual ? kCheckError : "";
    const auto& tag = release["tag_name"].asString();
    std::array<unsigned, 3> remote{}, local{};
    if (tag.size() < 2 || tag.front() != 'v' || !parseVersion(std::string_view(tag).substr(1), remote)
        || !parseVersion(VJ_APP_VERSION, local))
        return manual ? kCheckError : "";
    if (remote < local || (remote == local && std::string_view(kBuildChannel) != "candidate"
                           && std::string_view(kBuildChannel) != "nightly"))
        return manual ? "You already have the latest release or a newer build." : "";
    const std::string name = "VirtualJaguar-" + tag.substr(1) + suffix;
    for (const auto& asset : release["assets"].items()) {
        if (asset["name"].asString() == name && asset["state"].asString() == "uploaded")
            return "Virtual Jaguar " + tag.substr(1) + " is available. See Settings > Interface > Updates.";
    }
    return manual ? "The release has no package for this platform." : "";
}

}  // namespace

bool storeManaged()
{
#if defined(VJ_MAC_APP_STORE)
    return true;
#elif defined(_WIN32)
    static const bool managed = platform::os::packaged();
    return managed;
#elif defined(__linux__)
    static const bool managed = rec::runningInFlatpak();
    return managed;
#else
    return false;
#endif
}

bool available(const App&)
{
    if (storeManaged()) return false;
#if defined(VJ_MAC_DIRECT_SPARKLE)
    return !sparkle::available();
#elif defined(VJ_WINDOWS_DIRECT_UPDATES)
    return !windows_updates::installed();
#else
    return true;
#endif
}

bool busy() { return pending.valid(); }

Channel channel(const App& app)
{
    return parseChannel(app.cfg.get("updates.channel", kBuildChannel));
}

const char* key(Channel value)
{
    if (value == Channel::Nightly) return "nightly";
    return value == Channel::Candidate ? "candidate" : "release";
}

const char* downloadsUrl(const App& app)
{
    const auto selected = channel(app);
    if (selected == Channel::Release) return kStableDownloads;
    if (selected == Channel::Candidate || (!busy() && resolved == Channel::Candidate))
        return "https://github.com/libretro/virtualjaguar-libretro/releases/tag/release-candidate";
    return kNightlyReleaseUrl;
}

bool start(const App& app, bool manual)
{
    if (!available(app) || busy() || !http::available()) return false;
    cancelled.store(false);
    try {
        pending = std::async(std::launch::async, check, channel(app),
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
    if (app.paths.instance != 1 || !http::available()) return;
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
