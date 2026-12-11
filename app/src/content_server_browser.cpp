#include "content_server_browser.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "config.h"
#include "library.h"
#include "paths.h"
#include "secret_store.h"

namespace vj {
namespace fs = std::filesystem;
namespace {
const char* kService = "io.github.libretro.VirtualJaguar.ContentServer";
constexpr size_t kCoverTextures = 256;   // decoded covers kept as textures, per server
constexpr int kCoverSide = 512;          // covers are scaled down to fit this square
constexpr size_t kCoverQueue = 6;        // covers requested at once, per server

std::string fnvHex(const std::string& text) {
    uint64_t hash = 1469598103934665603ull;
    for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ull;
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(hash));
    return out;
}

int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// A file or folder name for a title: path separators and reserved characters become '_'.
std::string folderName(const std::string& title, const char* fallback) {
    std::string name = lib::sanitizeThumbName(title);
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) name.pop_back();
    while (!name.empty() && (name.front() == '.' || name.front() == ' ')) name.erase(name.begin());
    return name.empty() ? fallback : name.substr(0, 120);
}
} // namespace

ContentServerTab::ContentServerTab(std::string label, std::string server, ecs::Protocol kind, std::string root)
    : name(std::move(label)), origin(std::move(server)), protocol(kind), root_(std::move(root)) {}

std::string ContentServerTab::credentialKey() const {
    return protocol == ecs::Protocol::Ecs ? origin : "romm:" + origin;
}

std::string ContentServerTab::cacheDir() const { return root_ + "servers/" + fnvHex(credentialKey()) + "/"; }

bool ContentServerTab::loadCache() {
    std::vector<unsigned char> bytes;
    if (!readFile(cacheDir() + "catalog.json", bytes)) return false;
    std::vector<ecs::Game> cached;
    int64_t when = 0;
    if (!ecs::parseCatalog(std::string(bytes.begin(), bytes.end()), cached, when)) return false;
    games = std::move(cached);
    refreshed = when;
    launches_.clear();
    neuro::Json saved;
    std::string error;
    if (readFile(cacheDir() + "launches.json", bytes) && neuro::Json::parse(std::string(bytes.begin(), bytes.end()), saved, error))
        for (const auto& entry : saved.members())
            if (entry.second.isString()) launches_[entry.first] = entry.second.asString();
    return true;
}

std::string ContentServerTab::cachedLaunch(const ecs::Game& game) const {
    const auto found = launches_.find(gameKey(game));
    std::error_code error;
    return found != launches_.end() && fs::is_regular_file(fs::u8path(found->second), error) ? found->second : std::string();
}

void ContentServerTab::rememberLaunch(const std::string& key, const std::string& path) {
    if (launches_[key] == path) return;
    launches_[key] = path;
    neuro::Json saved = neuro::Json::object();
    for (const auto& entry : launches_) saved.set(entry.first, neuro::Json::string(entry.second));
    std::error_code error;
    fs::create_directories(fs::u8path(cacheDir()), error);
    const std::string text = saved.dump();
    writeFileAtomic(cacheDir() + "launches.json", text.data(), text.size());
}

void ContentServerTab::stop() {
    cancel_.store(true);
    refreshCancel_.store(true);
    worker_.stop();
    refreshWorker_.stop();
    clearCovers();
    std::lock_guard<std::mutex> lock(mutex_);
    result_.reset();
    refreshResult_.reset();
    busy = downloading = false;
    downloadingGame = -1;
    if (status == Status::Refreshing) status = Status::Unchecked;
}

ContentServerTab::Result ContentServerTab::run(const std::function<Result()>& task, Kind kind, const std::string& key) {
    Result result;
    result.kind = kind;
    result.gameKey = key;
    try { result = task(); }
    catch (const ecs::RequestError& error) {
        result.failed = true;
        result.failure = error.kind;
        result.error = error.what();
    } catch (const std::exception& error) {
        result.failed = true;
        result.error = error.what();
    }
    return result;
}

void ContentServerTab::start(std::function<Result()> task, Kind kind, const std::string& key) {
    if (busy) return;
    busy = true;
    message.clear();
    cancel_.store(false);
    worker_.start();
    worker_.post([this, task = std::move(task), kind, key] {
        Result result = run(task, kind, key);
        std::lock_guard<std::mutex> lock(mutex_);
        result_ = std::move(result);
    });
}

void ContentServerTab::pump() {
    std::optional<Result> catalog, result;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        catalog.swap(refreshResult_);
        result.swap(result_);
    }
    if (catalog && status == Status::Refreshing) {
        if (refreshCancel_.load()) {
            status = Status::Unchecked;
            message = "Refresh cancelled.";
        } else if (catalog->failed) {
            message = catalog->error;
            status = catalog->failure == ecs::RequestError::Auth ? Status::AuthFailed : Status::Offline;
        } else {
            // A download in flight copied its game when it started; only its progress bar follows it to the new index.
            status = Status::Online;
            message.clear();
            std::string inFlight;
            if (downloadingGame >= 0 && size_t(downloadingGame) < games.size())
                inFlight = games[size_t(downloadingGame)].entityType + "\n" + games[size_t(downloadingGame)].id;
            std::map<std::string, uint32_t> known;
            for (const auto& game : games)
                if (game.crc) known[gameKey(game)] = game.crc;
            games = std::move(catalog->games);
            bool learned = false;
            for (auto& game : games) {
                const auto found = known.find(gameKey(game));
                if (!game.crc && found != known.end()) { game.crc = found->second; learned = true; }
            }
            if (learned) saveCache();
            if (!inFlight.empty()) {
                downloadingGame = -1;
                for (size_t i = 0; i < games.size(); ++i)
                    if (games[i].entityType + "\n" + games[i].id == inFlight) downloadingGame = int(i);
            }
            refreshed = catalog->refreshed;
            selectGame(-1);
        }
    }
    if (!result) return;
    busy = downloading = false;
    downloadingGame = -1;
    messageIsError = false;
    if (cancel_.load()) {
        message = "Cancelled.";
        return;
    }
    if (result->failed) {
        if (result->failure == ecs::RequestError::Auth) status = Status::AuthFailed;
        else if (result->failure == ecs::RequestError::Offline && !refreshing()) status = Status::Offline;
        // The server could not hand it over again, but an earlier download is still on disk: play that.
        std::string earlier;
        if (result->kind == Kind::Download && result->failure != ecs::RequestError::Other)
            for (const auto& game : games)
                if (gameKey(game) == result->gameKey) earlier = cachedLaunch(game);
        if (!earlier.empty()) {
            message = "The server is unreachable: playing the copy downloaded earlier.";
            readyPath = earlier;
            launchReady = true;
            return;
        }
        message = result->error;
        messageIsError = true;
        failedKey = result->kind == Kind::Download ? result->gameKey : std::string();
        return;
    }
    switch (result->kind) {
    case Kind::Catalog:
        break;
    case Kind::Addons:   // dropped when another game was selected (or the list refreshed) meanwhile
        if (selectedGame >= 0 && size_t(selectedGame) < games.size() && gameKey(games[size_t(selectedGame)]) == result->gameKey) {
            addons = std::move(result->addons);
            addonsLoaded = true;
        }
        break;
    case Kind::AddonDownload:
        patchReady = std::move(result->patch);
        if (!patchReady) message = "Saved add-on to " + result->path;
        break;
    case Kind::Download:
        failedKey.clear();
        if (result->crc) {   // remembered with the list: the tile can now be identified by checksum
            for (auto& game : games)
                if (gameKey(game) == result->gameKey && game.crc != result->crc) {
                    game.crc = result->crc;
                    saveCache();
                }
        }
        readyPath = std::move(result->path);
        rememberLaunch(result->gameKey, readyPath);
        copiedToLibrary = result->copied;
        launchReady = true;
        if (!refreshing()) status = Status::Online;
        break;
    case Kind::Error:
        message = "The server request failed.";
        break;
    }
}

void ContentServerTab::saveCache() const {
    std::error_code error;
    fs::create_directories(fs::u8path(cacheDir()), error);
    const std::string text = ecs::catalogJson(games, refreshed);
    writeFileAtomic(cacheDir() + "catalog.json", text.data(), text.size());
}

void ContentServerTab::refresh() {
    if (refreshing()) return;
    if (!http::available()) {
        status = Status::Offline;
        message = "This build has no HTTP support.";
        return;
    }
    status = Status::Refreshing;
    refreshCancel_.store(false);
    const ecs::Client client(origin, token, http::get, protocol);
    const std::string dir = cacheDir();
    refreshWorker_.start();
    refreshWorker_.post([this, client, dir] {
        Result result = run([&] {
            Result fetched;
            fetched.kind = Kind::Catalog;
            fetched.games = ecs::fetchCatalog(client, &refreshCancel_);
            fetched.refreshed = now();
            // The cache is a convenience: a failure to write it never fails the refresh.
            std::error_code error;
            fs::create_directories(fs::u8path(dir), error);
            const std::string text = ecs::catalogJson(fetched.games, fetched.refreshed);
            writeFileAtomic(dir + "catalog.json", text.data(), text.size());
            return fetched;
        });
        std::lock_guard<std::mutex> lock(mutex_);
        refreshResult_ = std::move(result);
    });
}

void ContentServerTab::selectGame(int index) {
    if (selectedGame == index) return;
    selectedGame = index;
    addons.clear();
    addonsLoaded = false;
}

void ContentServerTab::loadAddons() {
    if (busy || selectedGame < 0 || size_t(selectedGame) >= games.size()) return;
    const ecs::Client client(origin, token, http::get, protocol);
    const auto game = games[size_t(selectedGame)];
    start([this, client, game] {
        Result result;
        result.kind = Kind::Addons;
        result.gameKey = gameKey(game);
        result.addons = client.addons(game, &cancel_);
        return result;
    }, Kind::Addons, gameKey(game));
}

void ContentServerTab::downloadAddon(const ecs::Addon& addon, bool boot) {
    if (busy || selectedGame < 0 || size_t(selectedGame) >= games.size()) return;
    const auto game = games[size_t(selectedGame)];
    if (boot && !addon.canBoot(game)) return;
    received_ = 0;
    total_ = addon.size;
    downloading = true;
    downloadingGame = selectedGame;
    const ecs::Client client(origin, token, http::get, protocol);
    start([this, client, game, addon, boot] {
        Result result;
        result.kind = Kind::AddonDownload;
        const auto progress = [this](uint64_t received, uint64_t total) {
            received_.store(received);
            total_.store(total);
        };
        result.path = client.downloadAddon(addon, root_, &cancel_, progress);
        if (boot)
            result.patch = PatchLaunch{client.download(game, root_, &cancel_, progress), result.path, addon};
        return result;
    }, Kind::AddonDownload, gameKey(game));
}

void ContentServerTab::download(int index, const std::string& copyTo) {
    if (busy || index < 0 || size_t(index) >= games.size()) return;
    received_ = total_ = 0;
    readyPath.clear();
    launchReady = copiedToLibrary = false;
    // Known to be unreachable: boot the earlier download without asking the server.
    if (status == Status::Offline || status == Status::AuthFailed) {
        const std::string earlier = cachedLaunch(games[size_t(index)]);
        if (!earlier.empty()) {
            failedKey.clear();
            messageIsError = false;
            message = "Playing the copy downloaded earlier.";
            readyPath = earlier;
            launchReady = true;
            return;
        }
    }
    downloading = true;
    downloadingGame = index;
    const ecs::Client client(origin, token, http::get, protocol);
    const ecs::Game game = games[size_t(index)];
    const std::string server = name, serverKey = credentialKey();
    failedKey.clear();
    start([this, client, game, copyTo, server, serverKey] {
        Result result;
        result.kind = Kind::Download;
        result.gameKey = gameKey(game);
        result.path = client.download(game, root_, &cancel_, [this](uint64_t received, uint64_t total) {
            received_.store(received);
            total_.store(total);
        });
        std::vector<unsigned char> image;
        std::error_code sizeError;
        const uint64_t imageSize = fs::file_size(fs::u8path(result.path), sizeError);
        if (lib::isCartExt(pathExt(result.path)) && !sizeError && imageSize <= (64u << 20) &&   // size first: no huge read
            readFile(result.path, image)) {
            const uint32_t header = lib::cartHeaderSize(image.data(), image.size());
            result.crc = lib::crc32Update(0, image.data() + header, image.size() - header);
        }
        if (copyTo.empty()) return result;
        // The published copy is <root>/<identity hash>/<version>/...: copy that folder, keeping its layout
        // (a CD's tracks sit next to its descriptor).
        const fs::path launch = fs::u8path(result.path);
        const fs::path relative = launch.lexically_relative(fs::u8path(root_));
        auto part = relative.begin();
        if (relative.empty() || part == relative.end() || *part == "..")
            throw std::runtime_error("Could not locate the downloaded game.");
        fs::path published = fs::u8path(root_) / *part++;
        if (part == relative.end()) throw std::runtime_error("Could not locate the downloaded game.");
        published /= *part;
        // One folder per game: a marker names its owner (the server too: two RomM servers number games alike),
        // and a same-titled game gets a folder of its own.
        const std::string owner = serverKey + "\n" + game.entityType + "\n" + game.id + "\n";
        const fs::path shelf = fs::u8path(copyTo) / fs::u8path(folderName(server, "Server"));
        fs::path target = shelf / fs::u8path(folderName(game.name, "Game"));
        // Never write through a link or junction someone left in the library: only real folders and files.
        const auto plain = [](const fs::path& path, bool folder) {
            std::error_code error;
            const fs::file_type type = fs::symlink_status(path, error).type();
            if (type == fs::file_type::not_found) return;
            if (type != (folder ? fs::file_type::directory : fs::file_type::regular))
                throw std::runtime_error("The library folder holds a link where the game would go: " + path.u8string());
        };
        plain(shelf, true);
        const auto ownedBy = [](const fs::path& dir) {
            std::vector<unsigned char> marker;
            return readFile((dir / ".vj-server-game").u8string(), marker) ? std::string(marker.begin(), marker.end())
                                                                             : std::string();
        };
        plain(target, true);
        if (fs::exists(target) && ownedBy(target) != owner)
            target = shelf / fs::u8path(folderName(game.name, "Game") + " [" + fnvHex(owner).substr(0, 8) + "]");
        plain(target, true);
        fs::create_directories(target);
        plain(target / ".vj-server-game", false);
        for (const auto& entry : fs::recursive_directory_iterator(published)) {   // what the copy will write
            const fs::path into = target / entry.path().lexically_relative(published);
            std::string leaf = entry.path().filename().u8string();
            std::transform(leaf.begin(), leaf.end(), leaf.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            if (leaf == ".vj-server-game")   // the marker is ours: a server file must not replace it
                throw std::runtime_error("The game holds a file named .vj-server-game, which the app reserves.");
            plain(into, entry.is_directory());
        }
        if (ownedBy(target) != owner && !writeFileAtomic((target / ".vj-server-game").u8string(), owner.data(), owner.size()))
            throw std::runtime_error("Could not write to the library folder.");
        fs::copy(published, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        result.path = (target / launch.lexically_relative(published)).u8string();
        result.copied = true;
        return result;
    }, Kind::Download, gameKey(game));
}

void ContentServerTab::clearCovers() {
    artCancel_.store(true);
    artWorker_.stop();
    for (const auto& cover : covers_)
        if (cover.second.view.tex && destroyTexture_) destroyTexture_(cover.second.view.tex);
    covers_.clear();
    pendingCovers_.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    coverResults_.clear();
}

void ContentServerTab::pumpCovers(LibraryService& library) {
    std::vector<CoverResult> results;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        results.swap(coverResults_);
    }
    for (auto& result : results) {
        pendingCovers_.erase(result.key);
        destroyTexture_ = library.destroyTexture;
        if (covers_.size() >= kCoverTextures) {
            const auto oldest = std::min_element(covers_.begin(), covers_.end(), [](const auto& a, const auto& b) {
                return a.second.used < b.second.used;
            });
            if (oldest->second.view.tex) destroyTexture_(oldest->second.view.tex);
            covers_.erase(oldest);
        }
        auto& cover = covers_[result.key];
        cover.used = ++coverSequence_;
        cover.view.state = ArtView::Missing;
        if (!result.rgba.empty()) {
            const unsigned texture = library.createTexture(result.rgba.data(), result.w, result.h);
            cover.view = {ArtView::Ready, texture, result.w, result.h};
        }
    }
}

ArtView ContentServerTab::cover(const ecs::Game& game, LibraryService& library) {
    if (game.artwork.empty() || !library.createTexture || !library.destroyTexture) return {ArtView::Missing};
    pumpCovers(library);
    const auto found = covers_.find(game.artwork);
    if (found != covers_.end()) {
        found->second.used = ++coverSequence_;
        return found->second.view;
    }
    if (pendingCovers_.count(game.artwork)) return {ArtView::Loading};
    if (pendingCovers_.size() >= kCoverQueue) return {ArtView::Loading};
    pendingCovers_.insert(game.artwork);
    artCancel_.store(false);
    artWorker_.start();
    const ecs::Client client(origin, token, http::get, protocol);
    const std::string file = cacheDir() + "art/" + fnvHex(game.artwork) + ".png";
    artWorker_.post([this, client, game, file] {
        CoverResult result;
        result.key = game.artwork;
        try {
            // Covers are kept on disk next to the catalog, so they show offline and on the next start.
            std::vector<unsigned char> bytes;
            if (!readFile(file, bytes) || bytes.empty()) {
                bytes = client.artwork(game, &artCancel_);
                if (!bytes.empty()) {
                    std::error_code error;
                    fs::create_directories(fs::u8path(file).parent_path(), error);
                    writeFileAtomic(file, bytes.data(), bytes.size());
                }
            }
            // Read PNG dimensions before decoding to bound allocations from remote covers.
            const auto dimension = [&](size_t i) {
                return (uint32_t(bytes[i]) << 24) | (uint32_t(bytes[i + 1]) << 16) |
                       (uint32_t(bytes[i + 2]) << 8) | bytes[i + 3];
            };
            if (bytes.size() >= 24 && std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) == 0 &&
                dimension(16) > 0 && dimension(16) <= 4096 && dimension(20) > 0 && dimension(20) <= 4096) {
                SDL_IOStream* io = SDL_IOFromConstMem(bytes.data(), bytes.size());
                using Surface = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;
                Surface source(io ? SDL_LoadPNG_IO(io, true) : nullptr, SDL_DestroySurface);
                if (source) {
                    const int side = std::max({kCoverSide, source->w, source->h});
                    Surface thumb(SDL_ScaleSurface(source.get(), std::max(1, source->w * kCoverSide / side),
                        std::max(1, source->h * kCoverSide / side), SDL_SCALEMODE_LINEAR), SDL_DestroySurface);
                    Surface rgba(thumb ? SDL_ConvertSurface(thumb.get(), SDL_PIXELFORMAT_RGBA32) : nullptr, SDL_DestroySurface);
                    if (rgba) {
                        result.w = rgba->w;
                        result.h = rgba->h;
                        result.rgba.resize(size_t(rgba->w) * rgba->h * 4);
                        for (int y = 0; y < rgba->h; ++y)
                            std::memcpy(result.rgba.data() + size_t(y) * rgba->w * 4,
                                        static_cast<const unsigned char*>(rgba->pixels) + size_t(y) * rgba->pitch,
                                        size_t(rgba->w) * 4);
                    }
                }
            }
        } catch (const std::exception&) {}
        std::lock_guard<std::mutex> lock(mutex_);
        coverResults_.push_back(std::move(result));
    });
    return {ArtView::Loading};
}

void ContentServerBrowser::init(Config& config, const std::string& dataRoot, bool persistSettings) {
    config_ = &config;
    root_ = dataRoot + "content-server/";
    persist_ = persistSettings;
    const auto restore = [&](const std::string& label, const std::string& address, ecs::Protocol protocol) -> ContentServerTab* {
        try {
            const std::string origin = ecs::normalizeOrigin(address);
            if (tabs.size() >= 16 || label.empty() || label.size() >= sizeof name) return nullptr;
            for (const auto& tab : tabs)
                if (tab->origin == origin && tab->protocol == protocol) return nullptr;
            auto tab = std::make_unique<ContentServerTab>(label, origin, protocol, root_);
            std::string saved;
            if (secret::active().get(kService, tab->credentialKey(), saved) == secret::Status::Ok)
                std::snprintf(tab->token, sizeof tab->token, "%s", saved.c_str());
            tab->loadCache();
            tabs.push_back(std::move(tab));
            return tabs.back().get();
        } catch (const std::exception&) { return nullptr; }
    };
    neuro::Json settings;
    std::string error;
    if (neuro::Json::parse(config.get("content_servers", ""), settings, error) && settings.isArray()) {
        for (const auto& item : settings.items()) {
            const auto& kind = item["protocol"].asString();
            if (kind != "ecs" && kind != "romm") continue;
            auto* tab = restore(item["name"].asString(), item["origin"].asString(),
                                kind == "romm" ? ecs::Protocol::RomM : ecs::Protocol::Ecs);
            if (!tab) continue;
            // Older releases stored a system / library / search per tab; a tab now lists everything.
            const double filter = item["filter"].asNumber();
            tab->filter = filter == 1 || filter == 2 ? int(filter) : 0;
            tab->loadInPlace = !item["inPlace"].isBool() || item["inPlace"].asBool();
        }
    } else {
        for (const auto& entry : config.withPrefix("ecs.server."))
            restore(entry.second.substr(0, sizeof name - 1), entry.second, ecs::Protocol::Ecs);
    }
    activeKey_ = config.get("content_servers_active", "");
    if (activeIndex() < 0) activeKey_.clear();
}

void ContentServerBrowser::stop() {
    for (auto& tab : tabs) tab->stop();
}

int ContentServerBrowser::activeIndex() const {
    if (activeKey_.empty()) return -1;
    for (size_t i = 0; i < tabs.size(); ++i)
        if (tabs[i]->credentialKey() == activeKey_) return int(i);
    return -1;
}

ContentServerTab* ContentServerBrowser::active() {
    const int index = activeIndex();
    return index < 0 ? nullptr : tabs[size_t(index)].get();
}

void ContentServerBrowser::select(int index) {
    const std::string key = index >= 0 && size_t(index) < tabs.size() ? tabs[size_t(index)]->credentialKey() : "";
    if (key == activeKey_) return;
    if (auto* left = active()) left->clearCovers();   // textures only: the covers stay on disk
    activeKey_ = key;
    if (auto* tab = active())
        if (tab->status == ContentServerTab::Status::Unchecked) tab->refresh();
    if (persist_ && config_) {
        config_->set("content_servers_active", activeKey_);
        config_->save();
    }
}

bool ContentServerBrowser::add() {
    std::string origin;
    try { origin = ecs::normalizeOrigin(address); }
    catch (const std::exception& error) { message = error.what(); return false; }
    if (!name[0]) { message = "Enter a server name."; return false; }
    const auto kind = protocol == 1 ? ecs::Protocol::RomM : ecs::Protocol::Ecs;
    for (const auto& tab : tabs) {
        if (tab->origin != origin || tab->protocol != kind) continue;
        message = "This server is already in the library.";
        return false;
    }
    if (tabs.size() >= 16) { message = "Remove a server before adding another."; return false; }
    tabs.push_back(std::make_unique<ContentServerTab>(name, origin, kind, root_));
    tabs.back()->loadCache();
    name[0] = address[0] = 0;
    message.clear();
    save();
    return true;
}

bool ContentServerBrowser::forget(size_t index) {
    auto& tab = tabs.at(index);
    if (persist_ && secret::active().erase(kService, tab->credentialKey()) == secret::Status::Unavailable) {
        tab->message = "Credential storage unavailable. Try removing this server again when it is unlocked.";
        return false;
    }
    const bool wasActive = int(index) == activeIndex();
    tab->stop();
    std::error_code error;
    fs::remove_all(fs::u8path(tab->cacheDir()), error);
    tabs.erase(tabs.begin() + index);
    if (wasActive) select(-1);
    save();
    return true;
}

void ContentServerBrowser::save() {
    if (!persist_ || !config_) return;
    using neuro::Json;
    Json settings = Json::array();
    for (const auto& tab : tabs) {
        Json item = Json::object();
        item.set("name", Json::string(tab->name)).set("origin", Json::string(tab->origin))
            .set("protocol", Json::string(tab->protocol == ecs::Protocol::Ecs ? "ecs" : "romm"))
            .set("filter", Json::number(tab->filter)).set("inPlace", Json::boolean(tab->loadInPlace));
        settings.push(std::move(item));
    }
    config_->set("content_servers", settings.dump());
    config_->set("content_servers_active", activeKey_);
    for (const auto& entry : config_->withPrefix("ecs.server.")) config_->erase("ecs.server." + entry.first);
    config_->erase("ecs.last_server");
    config_->save();
}

void ContentServerBrowser::saveToken(ContentServerTab& tab) {
    if (!persist_) return;
    auto& store = secret::active();
    tab.credentialNotice.clear();
    if (tab.rememberToken && tab.token[0]) {
        if (store.set(kService, tab.credentialKey(), tab.token) != secret::Status::Ok)
            tab.credentialNotice = "Credential storage unavailable. Token kept for this session.";
    } else if (store.erase(kService, tab.credentialKey()) == secret::Status::Unavailable) {
        tab.credentialNotice = "Credential storage unavailable. A previously saved token could not be removed.";
    }
}

} // namespace vj
