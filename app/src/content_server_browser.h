#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include "content_server.h"
#include "library_service.h"

namespace vj {

class Config;

// One server as a library tab: its whole Jaguar catalog, cached on disk so the tab fills at startup
// with no network, and refreshed in the background.  UI state is owned by the main thread; the
// worker delivers one result through pump().
class ContentServerTab {
public:
    ContentServerTab(std::string name, std::string origin, ecs::Protocol protocol, std::string root);
    ~ContentServerTab() { stop(); }
    void stop();
    void pump();
    // Fetches the full catalog on its own worker, so cached games stay playable meanwhile.  A failure keeps the
    // cached list and only changes the status.
    void refresh();
    void cancelRefresh() { refreshCancel_.store(true); }
    void selectGame(int game);
    void loadAddons();
    // Downloads into the server cache and launches it.  With `copyTo` set (a library folder), the
    // published files are then copied to <copyTo>/<server name>/<game>/ and that copy is launched.
    void download(int game, const std::string& copyTo = "");
    void downloadAddon(const ecs::Addon& addon, bool boot);
    ArtView cover(const ecs::Game& game, LibraryService& library);
    void clearCovers();
    void cancel() { cancel_.store(true); }   // the running download or add-on request

    enum class Status { Unchecked, Refreshing, Online, Offline, AuthFailed };
    const std::string name, origin;
    const ecs::Protocol protocol;
    std::string credentialKey() const;
    std::string cacheDir() const;   // <root>/servers/<hash of credentialKey>/
    bool loadCache();
    Status status = Status::Unchecked;
    bool busy = false, downloading = false, rememberToken = true;   // busy: a download or add-on request
    bool refreshing() const { return status == Status::Refreshing; }
    bool launchReady = false, copiedToLibrary = false;
    bool loadInPlace = true;   // boot from the server cache; off = copy into a library folder first
    int filter = 0;            // 0 all, 1 cartridges, 2 CDs
    int selectedGame = -1, downloadingGame = -1;
    int64_t refreshed = 0;     // when the catalog was last fetched (seconds since the epoch), 0 = never
    char token[2048] = {};
    std::string message, credentialNotice, readyPath;
    bool messageIsError = false;   // the last download / add-on request failed: the status line shows it as a warning
    std::string failedKey;         // gameKey() of the game whose download failed last, "" = none
    static std::string gameKey(const ecs::Game& game) { return game.entityType + "\n" + game.id; }
    void saveCache() const;        // the catalog as it is now (after a download taught it a CRC)
    // Where a game was last downloaded to (the server cache or its library copy) when that file is still there,
    // else "".  Clicking the game boots it from there while the server is offline, or when a download fails.
    std::string cachedLaunch(const ecs::Game& game) const;
    std::vector<ecs::Game> games;
    std::vector<ecs::Addon> addons;
    bool addonsLoaded = false;
    struct PatchLaunch {
        std::string base, patch;
        ecs::Addon addon;
    };
    std::optional<PatchLaunch> patchReady;
    uint64_t received() const { return received_.load(); }
    uint64_t total() const { return total_.load(); }

private:
    friend class ContentServerBrowser;
    enum class Kind { Catalog, Addons, Download, AddonDownload, Error };
    struct Result {
        Kind kind = Kind::Error;
        std::vector<ecs::Game> games;
        std::vector<ecs::Addon> addons;
        std::optional<PatchLaunch> patch;
        std::string path, error;
        ecs::RequestError::Kind failure = ecs::RequestError::Other;
        bool failed = false, copied = false;
        int64_t refreshed = 0;
        std::string gameKey;   // Download / Addons: the game it was for
        uint32_t crc = 0;      // Download: the cartridge's CRC-32 (without a copier header), 0 = not a cartridge
    };
    // `kind` and `key` tag the result even when the task throws, so a failure still names its game.
    void start(std::function<Result()> task, Kind kind = Kind::Error, const std::string& key = std::string());
    static Result run(const std::function<Result()>& task, Kind kind = Kind::Error, const std::string& key = std::string());
    void pumpCovers(LibraryService& library);
    struct Cover {
        ArtView view;
        uint64_t used = 0;
    };
    void rememberLaunch(const std::string& key, const std::string& path);
    std::map<std::string, std::string> launches_;   // gameKey -> launch path, <cacheDir>/launches.json
    std::string root_;
    std::map<std::string, Cover> covers_;
    uint64_t coverSequence_ = 0;
    std::function<void(unsigned)> destroyTexture_;
    Worker artWorker_;
    std::atomic<bool> artCancel_{false};
    std::set<std::string> pendingCovers_;
    struct CoverResult {
        std::string key;
        int w = 0, h = 0;
        std::vector<unsigned char> rgba;
    };
    std::vector<CoverResult> coverResults_;
    Worker worker_;
    std::atomic<bool> cancel_{false};
    std::atomic<uint64_t> received_{0}, total_{0};
    std::mutex mutex_;
    std::optional<Result> result_;
    Worker refreshWorker_;
    std::atomic<bool> refreshCancel_{false};
    std::optional<Result> refreshResult_;
};

class ContentServerBrowser {
public:
    void init(Config& config, const std::string& dataRoot, bool persistSettings);
    void stop();
    bool add();
    bool forget(size_t index);
    void save();
    void saveToken(ContentServerTab& tab);
    // The server tab shown in the library, or null for the local tabs.
    ContentServerTab* active();
    int activeIndex() const;
    void select(int index);   // -1 = the local library

    bool show = false;   // the Servers window (add, sign in, forget)
    bool startupRefreshed = false;
    int protocol = 0;
    char name[128] = {};
    char address[512] = {};
    std::string message;
    std::vector<std::unique_ptr<ContentServerTab>> tabs;

private:
    Config* config_ = nullptr;
    std::string root_, activeKey_;
    bool persist_ = false;
};

const char* serverStatusText(const ContentServerTab& tab);   // "online", "offline", "sign-in failed", ...

class App;
// Pumps every server (launches, patches) each frame and draws the Servers window when it is open.
void drawContentServers(App& app);

} // namespace vj
