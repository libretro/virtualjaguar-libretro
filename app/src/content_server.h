#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "http.h"
#include "neuro/neuro_json.h"

namespace vj::ecs {

enum class Protocol { Ecs, RomM };

struct Library {
    std::string id, name;
};

struct Game {
    std::string id, name, entityType, systemId;
    neuro::Json payload;
    std::string artwork = {};
};

struct Addon {
    std::string id, kind, filename, format, hash, endpoint;
    uint64_t size = 0;
    std::optional<uint64_t> baseSize;
    std::string baseHash, baseCrc, rommSha1;
    bool canBoot(const Game& game) const;
};

struct Page {
    std::vector<Game> games;
    std::string nextCursor;
};

// A failed request, typed so the library can tell an unreachable server from a rejected token.
struct RequestError : std::runtime_error {
    enum Kind { Offline, Auth, Other };
    RequestError(Kind k, const std::string& message) : std::runtime_error(message), kind(k) {}
    Kind kind;
};

// Server origins and remote paths are validated before credentials or local files are used.
std::string normalizeOrigin(const std::string& address);
bool safeRelativePath(const std::string& path);

using Transport = std::function<bool(const std::string&, http::Response&, uint64_t,
                                     const std::atomic<bool>*, const http::Options&)>;

class Client {
public:
    Client(std::string origin, std::string token, Transport transport = http::get,
           Protocol protocol = Protocol::Ecs);
    std::vector<Library> libraries(const std::atomic<bool>* cancel = nullptr) const;
    Page games(const std::string& library, const std::string& search, const std::string& system,
               const std::string& cursor, const std::atomic<bool>* cancel = nullptr) const;
    // Immutable local cache. A cancelled or failed transfer never publishes a launchable game.
    std::string download(const Game& game, const std::string& cacheRoot, const std::atomic<bool>* cancel,
                         const std::function<void(uint64_t, uint64_t)>& progress = {}) const;

    std::vector<Addon> addons(const Game& game, const std::atomic<bool>* cancel = nullptr) const;
    std::string downloadAddon(const Addon& addon, const std::string& cacheRoot,
                              const std::atomic<bool>* cancel,
                              const std::function<void(uint64_t, uint64_t)>& progress = {}) const;
    std::vector<unsigned char> artwork(const Game& game, const std::atomic<bool>* cancel) const;

private:
    neuro::Json json(const std::string& path, const std::atomic<bool>* cancel,
                     bool optional = false) const;
    std::string origin_, token_;
    Transport transport_;
    Protocol protocol_;
};

// Every Jaguar cartridge and CD the token can read, across all ECS libraries, fetched page by page
// (cancellable between pages) and de-duplicated.  At most 10000 games.
std::vector<Game> fetchCatalog(const Client& client, const std::atomic<bool>* cancel = nullptr);
bool isDisc(const Game& game);

// The on-disk catalog cache: a schema version, when it was fetched, and the games.  Never holds credentials.
std::string catalogJson(const std::vector<Game>& games, int64_t refreshed);
bool parseCatalog(const std::string& text, std::vector<Game>& games, int64_t& refreshed);

} // namespace vj::ecs
