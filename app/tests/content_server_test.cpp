#include "content_server.h"
#include "library.h"
#include "content_server_browser.h"
#include "config.h"
#include "m3u.h"
#include "paths.h"
#include "secret_store.h"
#include "sha256.h"

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <thread>

#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

namespace fs = std::filesystem;
using namespace vj;
using neuro::Json;
static int failures = 0;
#define CHECK(value) do { if (!(value)) { ++failures; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #value); } } while (0)

static bool rejects(const std::function<void()>& task) {
    try { task(); return false; } catch (const std::exception&) { return true; }
}

static std::string bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

struct Fixture {
    std::map<std::string, std::string> responses;
    int status = 200;
    bool cancelDuringWrite = false, truncate = false;
    std::atomic<bool> cancel{false};
    std::vector<std::string> paths;
    ecs::Transport transport() {
        return [this](const std::string& url, http::Response& response, uint64_t limit,
                      const std::atomic<bool>*, const http::Options& options) {
            CHECK(url.rfind("http://localhost:8473/api/v1/", 0) == 0);
            CHECK(options.bearerToken == "fixture-token");
            CHECK(!options.followRedirects);
            const std::string path = url.substr(std::string("http://localhost:8473").size());
            paths.push_back(path);
            CHECK(responses.count(path));
            const std::string& body = responses[path];
            response.status = status;
            if (options.write) {
                const size_t size = body.size() - (truncate && !body.empty() ? 1 : 0);
                CHECK(size <= limit);
                if (cancelDuringWrite) cancel.store(true);
                if (!options.write(body.data(), size)) { response.error = "cancelled"; return false; }
                response.bytesReceived = size;
            } else response.body.assign(body.begin(), body.end());
            return true;
        };
    }
    ecs::Client client() { return ecs::Client("http://LOCALHOST:8473/", "fixture-token", transport()); }
};

static Json parse(const std::string& value) {
    Json result;
    std::string error;
    CHECK(Json::parse(value, result, error));
    return result;
}

static ecs::Game item() { return {"game-1", "Fixture game", "item", "com.provenance.jaguar", Json::object()}; }

static std::string manifest(const std::string& path, const std::string& content, const std::string& hash = "") {
    return "{\"files\":[{\"id\":\"file-1\",\"kind\":\"rom\",\"relativePath\":" + neuro::jsonQuote(path) +
           ",\"required\":true,\"size\":" + std::to_string(content.size()) + ",\"sha256\":\"" +
           (hash.empty() ? sha256Hex(content.data(), content.size()) : hash) +
           "\",\"contentPath\":\"https://untrusted.invalid/steal\"}]}";
}

static void nativeLinkedCopy(const fs::path& root) {
    Fixture f;
    f.responses["/api/v1/items/game-1/manifest"] = R"({"files":[]})";
    f.responses["/api/v1/items/game-1/rom-copies"] =
        R"({"items":[{"id":"offline","kind":"source","availability":"offline","format":"j64"},)"
        R"({"id":"available","kind":"source","availability":"local","format":"j64",)"
        R"("name":"Example.j64","sizeBytes":4,"grouped":false}]})";
    f.responses["/api/v1/sources/available/content"] = "cart";
    CHECK(bytes(f.client().download(item(), root.u8string(), nullptr)) == "cart");
    CHECK(f.paths.size() == 3);
}

static void nativeAddons(const fs::path& root) {
    Fixture f;
    const ecs::Game game{"scanned", "Fixture", "source", "com.provenance.jaguar", {}};
    const std::string list = "/api/v1/sources/scanned/companions";
    const std::string patch = "PATCHEOF";
    const std::string mod = "texture data";
    const auto itemJson = [&](const std::string& id, const std::string& kind, const std::string& bytes,
                              const std::string& base) {
        return "{\"id\":\"" + id + "\",\"kind\":\"" + kind +
            "\",\"filename\":\"same.ips\",\"sizeBytes\":" + std::to_string(bytes.size()) +
            ",\"sha256\":\"" + sha256Hex(bytes.data(), bytes.size()) +
            "\",\"contentPath\":\"" + list + "/" + id + "/content\"" + base + "}";
    };
    f.responses[list] = "{\"items\":[" + itemJson("patch-1", "patch", patch,
        R"(,"base":{"sizeBytes":131072,"crc32":"12345678"})") + "," +
        itemJson("texture-2", "texture_pack", mod, "") + "]}";
    f.responses[list + "/patch-1/content"] = patch;
    f.responses[list + "/texture-2/content"] = mod;
    const auto client = f.client();
    const auto addons = client.addons(game);
    CHECK(addons.size() == 2 && f.paths.size() == 1);
    if (addons.size() != 2) return;
    CHECK(addons[0].id != addons[1].id && addons[0].filename == addons[1].filename);
    CHECK(addons[0].canBoot(game) && !addons[1].canBoot(game));
    CHECK(addons[0].baseSize == 131072 && addons[0].baseCrc == "12345678");
    auto disc = game;
    disc.systemId = "com.provenance.jaguarcd";
    CHECK(!addons[0].canBoot(disc));
    const auto saved = client.downloadAddon(addons[1], root.u8string(), nullptr);
    CHECK(bytes(saved) == mod && f.paths.size() == 2 && f.paths.back() == list + "/texture-2/content");
    const auto patched = client.downloadAddon(addons[0], root.u8string(), nullptr);
    CHECK(bytes(patched) == patch && bytes(saved) == mod && saved != patched);
    f.responses[list + "/patch-1/content"] = "PATCHeof";
    CHECK(rejects([&] { client.downloadAddon(addons[0], root.u8string(), nullptr); }));
    CHECK(bytes(patched) == patch);
    f.status = 401;
    CHECK(rejects([&] { client.addons(game); }));
    f.status = 403;
    CHECK(rejects([&] { client.downloadAddon(addons[0], root.u8string(), nullptr); }));
    f.status = 404;
    CHECK(client.addons(game).empty());
}

static void rommAddons() {
    std::vector<std::string> requests;
    const ecs::Client client("http://localhost:8080", "fixture-token",
        [&](const std::string& url, http::Response& response, uint64_t,
            const std::atomic<bool>*, const http::Options& options) {
            requests.push_back(url);
            CHECK(options.bearerToken == "fixture-token" && !options.followRedirects);
            const std::string body = R"({"id":42,"files":[
                {"id":1,"file_name":"Game.j64","category":"game","file_size_bytes":1024},
                {"id":2,"file_name":"same.ips","category":"patch","file_size_bytes":8,
                 "sha1_hash":"1234567890abcdef1234567890abcdef12345678"},
                {"id":3,"file_name":"same.ips","category":"mod","file_size_bytes":8}
            ]})";
            response.status = 200;
            response.body.assign(body.begin(), body.end());
            return true;
        }, ecs::Protocol::RomM);
    const ecs::Game game{"42", "Fixture", "romm", "com.provenance.jaguar", {}};
    const auto addons = client.addons(game);
    CHECK(requests == std::vector<std::string>{"http://localhost:8080/api/roms/42/simple"});
    CHECK(addons.size() == 2);
    if (addons.size() != 2) return;
    CHECK(addons[0].canBoot(game) && !addons[1].canBoot(game));
    CHECK(addons[0].rommSha1 == "1234567890abcdef1234567890abcdef12345678");
    CHECK(addons[0].endpoint.find("file_ids=2&") != std::string::npos);
    CHECK(addons[1].endpoint.find("file_ids=3&") != std::string::npos);
}

static void rommGatewayContract(const fs::path& root) {
    const std::string origin = "http://localhost:8080";
    const std::string rom = "cartridge";
    const std::string patch = "PATCHEOF";
    const std::string hash = sha256Hex(patch.data(), patch.size());
    const std::string group = "/api/roms/43/ecs-files";
    const std::string cue = "FILE \"Track.bin\" BINARY\n  TRACK 01 MODE1/2352\n";
    const std::string cueId(64, 'a');
    const std::string trackId(64, 'b');
    const std::string companion = "/api/roms/42/ecs-companions";
    const std::string content = companion + "/" + hash + "/content";
    std::vector<std::string> requests;
    const ecs::Client gateway(origin, "gateway-fixture-token",
        [&](const std::string& url, http::Response& response, uint64_t limit,
            const std::atomic<bool>*, const http::Options& options) {
            CHECK(url.rfind(origin, 0) == 0);
            CHECK(options.bearerToken == "gateway-fixture-token" && !options.followRedirects);
            const std::string path = url.substr(origin.size());
            requests.push_back(path);
            std::string body;
            if (path == "/api/platforms") {
                body = R"([{"id":7,"slug":"jaguar","ecs_system_id":"com.provenance.jaguar"}])";
            } else if (path.rfind("/api/roms?", 0) == 0) {
                CHECK(path.find("&platform_ids=7&") != std::string::npos);
                body = R"({"items":[{"id":42,"platform_id":7,"fs_name":"Fixture.j64"}],"total":1})";
            } else if (path == companion) {
                body = R"({"items":[{"kind":"patch","filename":"Test.ips","sizeBytes":8,"id":")" + hash +
                       R"(","sha256":")" + hash + R"(","contentPath":")" + content + R"("}]})";
            } else if (path == content) {
                body = patch;
            } else if (path == "/api/roms/43") {
                body = R"({"id":43,"fs_name":"Fixture.zip"})";
            } else if (path == group) {
                body = "{\"items\":[{\"id\":" + neuro::jsonQuote(cueId) +
                       ",\"relativePath\":\"Disc.cue\",\"sizeBytes\":" + std::to_string(cue.size()) +
                       "},{\"id\":" + neuro::jsonQuote(trackId) +
                       ",\"relativePath\":\"Track.bin\",\"sizeBytes\":5}]}";
            } else if (path == group + "/" + cueId + "/content") {
                body = cue;
            } else if (path == group + "/" + trackId + "/content") {
                body = "track";
            } else if (path == "/api/roms/42") {
                body = R"({"id":42,"fs_name":"Fixture.j64","fs_size_bytes":9})";
            } else if (path == "/api/roms/42/content/Fixture.j64") {
                body = rom;
            } else {
                CHECK(false);
                return false;
            }
            response.status = 200;
            if (options.write) {
                CHECK(body.size() == limit);
                response.bytesReceived = body.size();
                return options.write(body.data(), body.size());
            }
            response.body.assign(body.begin(), body.end());
            return true;
        }, ecs::Protocol::RomM);
    const auto libraries = gateway.libraries();
    CHECK(libraries.size() == 1 && libraries.front().id == "gateway:7,|");
    if (libraries.empty()) return;
    const auto page = gateway.games(libraries.front().id, "", "com.provenance.jaguar", "");
    CHECK(page.games.size() == 1);
    if (page.games.empty()) return;
    const auto& game = page.games.front();
    CHECK(game.entityType == "gateway");
    const auto addons = gateway.addons(game);
    CHECK(addons.size() == 1 && requests.size() == 3 && requests.back() == companion);
    if (addons.empty()) return;
    CHECK(addons.front().canBoot(game));
    CHECK(bytes(gateway.downloadAddon(addons.front(), root.u8string(), nullptr)) == patch);
    CHECK(bytes(gateway.download(game, root.u8string(), nullptr)) == rom);
    const ecs::Game disc{"43", "Fixture Disc", "gateway", "com.provenance.jaguarcd", Json::object()};
    const auto discPath = fs::u8path(gateway.download(disc, root.u8string(), nullptr));
    CHECK(bytes(discPath) == cue);
    CHECK(bytes(discPath.parent_path() / "Track.bin") == "track");
}

static void rommArtworkPaths() {
    unsigned requests = 0;
    const ecs::Client client("http://localhost:8080", "romm-fixture-token",
        [&](const std::string&, http::Response&, uint64_t,
            const std::atomic<bool>*, const http::Options&) {
            ++requests;
            return false;
        }, ecs::Protocol::RomM);
    auto game = item();
    for (const char* path : {"https://another-server.invalid/cover.png", "//another-server.invalid/cover.png",
                             "/assets/romm/resources/../cover.png", "/assets/romm/resources/%2e%2e/cover.png"}) {
        game.artwork = path;
        CHECK(client.artwork(game, nullptr).empty());
    }
    CHECK(requests == 0);
}

static void fullCatalog() {
    // Two ECS libraries, both systems, a second page, a game shelved twice: one merged, sorted list.
    Fixture fixture;
    const auto page = [](const std::string& items, const char* cursor) {
        return std::string("{\"items\":[") + items + "],\"nextCursor\":" + cursor + "}";
    };
    const auto game = [](const char* id, const char* name, const char* system) {
        return std::string("{\"id\":\"") + id + "\",\"name\":\"" + name + "\",\"entityType\":\"source\",\"systemId\":\"" +
               system + "\",\"source\":{\"name\":\"x.j64\",\"size\":4,\"availability\":\"local\"}}";
    };
    const std::string cart = "com.provenance.jaguar", cd = "com.provenance.jaguarcd";
    const std::string base = "/api/v1/browse?category=games&limit=100&libraryId=";
    fixture.responses["/api/v1/capabilities"] = "{\"protocol\":{\"major\":1}}";
    fixture.responses["/api/v1/browse-libraries"] = "{\"items\":[{\"id\":\"a\",\"name\":\"A\"},{\"id\":\"b\",\"name\":\"B\"}]}";
    fixture.responses[base + "a&systemId=" + cart + "&search="] = page(game("1", "Zoop", cart.c_str()), "\"p2\"");
    fixture.responses[base + "a&systemId=" + cart + "&search=&cursor=p2"] = page(game("2", "alien vs predator", cart.c_str()), "null");
    fixture.responses[base + "a&systemId=" + cd + "&search="] = page(game("3", "Myst", cd.c_str()), "null");
    fixture.responses[base + "b&systemId=" + cart + "&search="] = page(game("1", "Zoop", cart.c_str()), "null");
    fixture.responses[base + "b&systemId=" + cd + "&search="] = page("", "null");
    const auto games = ecs::fetchCatalog(fixture.client());
    CHECK(games.size() == 3);
    if (games.size() == 3) {
        CHECK(games[0].name == "alien vs predator" && games[1].name == "Myst" && games[2].name == "Zoop");
        CHECK(ecs::isDisc(games[1]) && !ecs::isDisc(games[0]));
    }
    // The cache keeps everything a download needs and nothing else.
    std::vector<ecs::Game> restored;
    int64_t when = 0;
    const std::string cached = ecs::catalogJson(games, 1765400000);
    CHECK(cached.find("fixture-token") == std::string::npos);
    CHECK(ecs::parseCatalog(cached, restored, when) && when == 1765400000 && restored.size() == 3);
    if (restored.size() == 3)
        CHECK(restored[1].id == "3" && restored[1].entityType == "source" && restored[1].payload["name"].asString() == "x.j64");
    CHECK(!ecs::parseCatalog("{\"version\":99,\"games\":[]}", restored, when));
    CHECK(!ecs::parseCatalog("not json", restored, when) && restored.size() == 3);   // a bad file leaves the list alone

    // A server that repeats its cursor must not loop forever.
    Fixture loop;
    loop.responses["/api/v1/capabilities"] = "{\"protocol\":{\"major\":1}}";
    loop.responses["/api/v1/browse-libraries"] = "{\"items\":[{\"id\":\"a\",\"name\":\"A\"}]}";
    loop.responses[base + "a&systemId=" + cart + "&search="] = page(game("1", "Zoop", cart.c_str()), "\"again\"");
    loop.responses[base + "a&systemId=" + cart + "&search=&cursor=again"] = page(game("2", "Zoo", cart.c_str()), "\"again\"");
    CHECK(rejects([&] { ecs::fetchCatalog(loop.client()); }));
}

// A zip built the way archivers write one: local headers, data (stored or raw deflate), central directory, end record.
static std::string zipOf(const std::vector<std::pair<std::string, std::string>>& entries, bool deflate) {
    std::string out, dir;
    const auto u16 = [](std::string& s, uint32_t v) { s += char(v & 0xff); s += char((v >> 8) & 0xff); };
    const auto u32 = [&](std::string& s, uint32_t v) { u16(s, v & 0xffff); u16(s, v >> 16); };
    for (const auto& entry : entries) {
        std::string data = entry.second;
        if (deflate) {
            size_t packed = 0;
            void* raw = tdefl_compress_mem_to_heap(entry.second.data(), entry.second.size(), &packed, TDEFL_DEFAULT_MAX_PROBES);
            data.assign(static_cast<const char*>(raw), packed);
            mz_free(raw);
        }
        const uint32_t crc = lib::crc32Update(0, entry.second.data(), entry.second.size());
        const uint32_t local = uint32_t(out.size());
        u32(out, 0x04034b50); u16(out, 20); u16(out, 0); u16(out, deflate ? 8 : 0); u32(out, 0);
        u32(out, crc); u32(out, uint32_t(data.size())); u32(out, uint32_t(entry.second.size()));
        u16(out, uint32_t(entry.first.size())); u16(out, 0);
        out += entry.first + data;
        u32(dir, 0x02014b50); u16(dir, 20); u16(dir, 20); u16(dir, 0); u16(dir, deflate ? 8 : 0); u32(dir, 0);
        u32(dir, crc); u32(dir, uint32_t(data.size())); u32(dir, uint32_t(entry.second.size()));
        u16(dir, uint32_t(entry.first.size())); u16(dir, 0); u16(dir, 0); u16(dir, 0); u16(dir, 0); u32(dir, 0);
        u32(dir, local);
        dir += entry.first;
    }
    const uint32_t dirAt = uint32_t(out.size());
    out += dir;
    u32(out, 0x06054b50); u16(out, 0); u16(out, 0); u16(out, uint32_t(entries.size())); u16(out, uint32_t(entries.size()));
    u32(out, uint32_t(dir.size())); u32(out, dirAt); u16(out, 0);
    return out;
}

static void zipArchives(const fs::path& root) {
    const std::string cart(4096, '\x5a'), header = "JAGUAR";
    const auto extract = [&](const std::string& zip, const char* name, uint32_t* crc = nullptr) {
        const fs::path file = root / "zips" / name;
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << zip;
        return ecs::extractZipCart(file.u8string(), (root / "zip-cache").u8string(), crc);
    };
    uint32_t crc = 0;
    const std::string stored = extract(zipOf({{"Game (World).j64", cart}}, false), "stored.zip", &crc);
    CHECK(bytes(fs::u8path(stored)) == cart && fs::u8path(stored).filename() == "stored.j64");
    CHECK(crc == lib::crc32Update(0, cart.data(), cart.size()));
    // Deflated, in a folder, next to a readme: the one cartridge image is what comes out.
    const std::string deflated = extract(zipOf({{"readme.txt", "hello"}, {"sub/Game.jag", cart + header}}, true), "deflated.zip");
    CHECK(bytes(fs::u8path(deflated)) == cart + header && fs::u8path(deflated).filename() == "deflated.jag");
    // Two zips holding the same file name launch under different names: the core keys saves on the name.
    const std::string other = extract(zipOf({{"sub/Game.jag", cart}}, true), "other.zip");
    CHECK(fs::u8path(other).filename() == "other.jag" && fs::u8path(other).stem() != fs::u8path(deflated).stem());
    CHECK(extract(zipOf({{"sub/Game.jag", cart + header}}, true), "deflated.zip") == deflated);   // reused
    CHECK(rejects([&] { extract(zipOf({{"a.j64", cart}, {"b.j64", cart}}, true), "two.zip"); }));
    CHECK(rejects([&] { extract(zipOf({{"readme.txt", "hello"}}, false), "none.zip"); }));
    CHECK(rejects([&] { extract("not a zip at all, just some bytes padding it out", "bogus.zip"); }));
    std::string corrupt = zipOf({{"c.j64", cart}}, false);
    corrupt[40] ^= 1;   // inside the stored data: the CRC no longer matches
    CHECK(rejects([&] { extract(corrupt, "corrupt.zip"); }));

    // Through the client: a server game that is a .zip boots as the cartridge inside it.
    Fixture fixture;
    const std::string zip = zipOf({{"Zip Game (USA).j64", cart}}, true);
    fixture.responses["/api/v1/sources/zip-1/content"] = zip;
    Json payload = Json::object();
    payload.set("name", Json::string("Zip Game (USA).zip")).set("size", Json::number(double(zip.size())))
        .set("availability", Json::string("local"));
    const ecs::Game game{"zip-1", "Zip Game (USA)", "source", "com.provenance.jaguar", payload};
    CHECK(ecs::fileName(game) == "Zip Game (USA).zip" && !ecs::unsupportedArchive(game));
    const std::string launch = fixture.client().download(game, (root / "zip-server").u8string(), nullptr);
    CHECK(bytes(fs::u8path(launch)) == cart && pathExt(launch) == "j64");
    CHECK(fs::u8path(launch).stem().u8string().find("-ecs-") != std::string::npos);   // the game's stable suffix
    // A 7z says what to do instead of failing generically, before anything downloads.
    Json sevenZip = Json::object();
    sevenZip.set("name", Json::string("Seven (USA).7z")).set("size", Json::number(10)).set("availability", Json::string("local"));
    const ecs::Game seven{"seven", "Seven (USA)", "source", "com.provenance.jaguar", sevenZip};
    CHECK(ecs::unsupportedArchive(seven));
    std::string why;
    try { fixture.client().download(seven, (root / "zip-server").u8string(), nullptr); }
    catch (const std::exception& error) { why = error.what(); }
    CHECK(why.find(".7z archive") != std::string::npos);
    // A known CRC survives the catalog cache.
    auto withCrc = game;
    withCrc.crc = 0xdeadbeef;
    std::vector<ecs::Game> restored;
    int64_t when = 0;
    CHECK(ecs::parseCatalog(ecs::catalogJson({withCrc}, 1), restored, when) && restored.size() == 1 &&
          restored.front().crc == 0xdeadbeef);
}

static void requestErrorKinds() {
    const auto kindOf = [](const ecs::Client& client) {
        try { client.libraries(); } catch (const ecs::RequestError& error) { return int(error.kind); }
        catch (const std::exception&) { return -1; }
        return -2;
    };
    Fixture rejected;
    rejected.status = 401;
    rejected.responses["/api/v1/capabilities"] = "{}";
    CHECK(kindOf(rejected.client()) == ecs::RequestError::Auth);
    rejected.status = 403;
    CHECK(kindOf(rejected.client()) == ecs::RequestError::Auth);
    const ecs::Client unreachable("http://localhost:8473", "t", [](const std::string&, http::Response&, uint64_t,
                                                                  const std::atomic<bool>*, const http::Options&) {
        return false;
    });
    CHECK(kindOf(unreachable) == ecs::RequestError::Offline);
}

static void persistedServerIdentity(const fs::path& root) {
    Config config;
    config.load((root / "legacy-servers.ini").u8string());
    config.set("ecs.server.0", "http://localhost:8473");
    secret::useMemoryBackend();
    constexpr const char* service = "io.github.libretro.VirtualJaguar.ContentServer";
    CHECK(secret::active().set(service, "http://localhost:8473", "old-ecs-token") == secret::Status::Ok);

    ContentServerBrowser manager;
    manager.init(config, root.u8string() + "/", true);
    CHECK(manager.tabs.size() == 1);
    if (manager.tabs.size() != 1) return;
    CHECK(std::string(manager.tabs.front()->token) == "old-ecs-token");

    std::snprintf(manager.name, sizeof manager.name, "%s", "Direct RomM");
    std::snprintf(manager.address, sizeof manager.address, "%s", "HTTP://LOCALHOST:8473/");
    CHECK(!manager.add()); // Equivalent ECS origins resolve to the same tab.
    manager.protocol = 1;
    CHECK(manager.add()); // The other protocol has a separate credential slot.
    if (manager.tabs.size() != 2) return;
    std::snprintf(manager.tabs.back()->token, sizeof manager.tabs.back()->token, "%s", "direct-romm-token");
    manager.saveToken(*manager.tabs.back());

    CHECK(manager.forget(1));
    std::string token;
    CHECK(secret::active().get(service, "romm:http://localhost:8473", token) == secret::Status::NotFound);
    CHECK(secret::active().get(service, "http://localhost:8473", token) == secret::Status::Ok);
    CHECK(token == "old-ecs-token");
    CHECK(config.withPrefix("ecs.server.").empty());
    CHECK(bytes(root / "legacy-servers.ini").find("-token") == std::string::npos);
}

static void tests(const fs::path& root) {
    nativeLinkedCopy(root / "linked-copy");
    nativeAddons(root);
    rommAddons();
    rommGatewayContract(root);
    rommArtworkPaths();
    fullCatalog();
    zipArchives(root);
    requestErrorKinds();
    persistedServerIdentity(root);
    CHECK(ecs::normalizeOrigin("HTTP://Example.COM:080/") == "http://example.com");
    CHECK(ecs::normalizeOrigin("https://[::1]:8473/") == "https://[::1]:8473");
    for (const char* url : {"file:///tmp", "http://user:secret@host", "http://host/ui", "http://host?token=x", "http://host:99999", "http://host\\evil"})
        CHECK(rejects([&] { ecs::normalizeOrigin(url); }));
    for (const char* path : {"../bad.j64", "/tmp/bad", "C:/bad", "a\\bad", "a/../bad", "a//bad", "CON.bin", "a./b", "a/", "game.j64:stream"})
        CHECK(!ecs::safeRelativePath(path));
    CHECK(ecs::safeRelativePath("disc/Game (USA).cue"));

    std::string longBytes(1000, 'x');
    Sha256 hash;
    for (size_t i = 0; i < longBytes.size(); i += 7) hash.update(longBytes.data() + i, std::min(size_t(7), longBytes.size() - i));
    CHECK(hash.hexDigest() == sha256Hex(longBytes.data(), longBytes.size()));
    CHECK(sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    Fixture fixture;
    fixture.responses["/api/v1/capabilities"] = "{\"protocol\":{\"major\":1}}";
    fixture.responses["/api/v1/browse-libraries"] = "{\"items\":[{\"id\":\"lib\",\"name\":\"Shelf\"}],\"nextCursor\":null}";
    CHECK(fixture.client().libraries().size() == 1);
    fixture.status = 401;
    CHECK(rejects([&] { fixture.client().libraries(); }));
    fixture.status = 200;
    fixture.responses["/api/v1/capabilities"] = "{\"protocol\":{\"major\":2}}";
    CHECK(rejects([&] { fixture.client().libraries(); }));
    fixture.responses["/api/v1/browse?category=games&limit=100&libraryId=lib&systemId=com.provenance.jaguar&search=hello%20world&cursor=next%2Bpage"] =
        "{\"items\":[{\"id\":\"game-1\",\"name\":\"Fixture\",\"entityType\":\"item\",\"systemId\":\"com.provenance.jaguar\",\"item\":{}}],\"nextCursor\":null}";
    const ecs::Page page = fixture.client().games("lib", "hello world", "com.provenance.jaguar", "next+page");
    CHECK(page.games.size() == 1 && page.nextCursor.empty());

    const std::string data = "generated-cartridge";
    fixture.responses["/api/v1/items/game-1/manifest"] = manifest("Game.j64", data);
    fixture.responses["/api/v1/files/file-1/content"] = data;
    const std::string local = fixture.client().download(item(), root.u8string(), &fixture.cancel);
    CHECK(bytes(fs::u8path(local)) == data);
    CHECK(fixture.paths.back() == "/api/v1/files/file-1/content");
    CHECK(fixture.client().download(item(), root.u8string(), &fixture.cancel) == local);
    ecs::Game other = item();
    other.id = "different-game";
    fixture.responses["/api/v1/items/different-game/manifest"] = manifest("Game.j64", data);
    const std::string otherLocal = fixture.client().download(other, root.u8string(), &fixture.cancel);
    CHECK(fs::u8path(local).stem() != fs::u8path(otherLocal).stem());
    std::string withBios = manifest("Game.j64", data);
    withBios.resize(withBios.size() - 2);
    const std::string biosHash = sha256Hex("bios", 4);
    withBios += ",{\"id\":\"bios\",\"kind\":\"bios\",\"required\":true,\"relativePath\":\"Firmware.rom\",\"size\":4,\"sha256\":\"" + biosHash + "\"}]}";
    fixture.responses["/api/v1/items/game-1/manifest"] = withBios;
    fixture.responses["/api/v1/files/bios/content"] = "bios";
    const std::string withFirmware = fixture.client().download(item(), root.u8string(), &fixture.cancel);
    CHECK(fs::u8path(withFirmware).filename() == fs::u8path(local).filename());
    CHECK(bytes(fs::u8path(withFirmware).parent_path() / "Firmware.rom") == "bios");
    fixture.responses["/api/v1/items/game-1/manifest"] = manifest("Game.j64", data);

    Fixture firstDownload, secondDownload;
    firstDownload.responses = fixture.responses;
    secondDownload.responses = fixture.responses;
    firstDownload.responses["/api/v1/items/concurrent/manifest"] = manifest("Game.j64", data);
    secondDownload.responses["/api/v1/items/concurrent/manifest"] = manifest("Game.j64", data);
    ecs::Game concurrent = item();
    concurrent.id = "concurrent";
    std::string firstPath, secondPath;
    bool firstOk = true, secondOk = true;
    const auto downloadTogether = [&](Fixture& input, std::string& output, bool& ok) {
        try { output = input.client().download(concurrent, root.u8string(), &input.cancel); }
        catch (const std::exception&) { ok = false; }
    };
    std::thread first(downloadTogether, std::ref(firstDownload), std::ref(firstPath), std::ref(firstOk));
    std::thread second(downloadTogether, std::ref(secondDownload), std::ref(secondPath), std::ref(secondOk));
    first.join();
    second.join();
    CHECK(firstOk && secondOk && firstPath == secondPath);
    // A modified cache entry is never launched as the verified downloaded version.
    { std::ofstream changed(fs::u8path(local)); changed << "modified"; }
    const std::string repaired = fixture.client().download(item(), root.u8string(), &fixture.cancel);
    CHECK(repaired != local && bytes(fs::u8path(repaired)) == data);
    fixture.responses["/api/v1/items/game-1/manifest"] = manifest("../escape.j64", data);
    CHECK(rejects([&] { fixture.client().download(item(), root.u8string(), &fixture.cancel); }));
    fixture.responses["/api/v1/items/game-1/manifest"] = manifest("Game.j64", data, std::string(64, '0'));
    CHECK(rejects([&] { fixture.client().download(item(), root.u8string(), &fixture.cancel); }));
    fixture.responses["/api/v1/items/game-1/manifest"] = manifest("Game.j64", data);
    fixture.truncate = true;
    CHECK(rejects([&] { fixture.client().download(item(), root.u8string(), &fixture.cancel); }));
    fixture.truncate = false;
    fixture.cancelDuringWrite = true;
    CHECK(rejects([&] { fixture.client().download(item(), root.u8string(), &fixture.cancel); }));
    fixture.cancelDuringWrite = false;
    fixture.cancel.store(false);

    ecs::Game source{"cue", "Game", "source", "com.provenance.jaguarcd", parse("{\"name\":\"Game.cue\",\"groupFileCount\":2}")};
    const std::string cue = "FILE \"../tracks/Track.bin\" BINARY\n TRACK 01 MODE1/2352\n INDEX 01 00:00:00\n";
    fixture.responses["/api/v1/sources/cue/group"] = "{\"error\":null,\"files\":[{\"id\":\"cue\",\"relativePath\":\"disc/Game.cue\",\"size\":" +
        std::to_string(cue.size()) + ",\"availability\":\"local\"},{\"id\":\"track\",\"relativePath\":\"tracks/Track.bin\",\"size\":3,\"availability\":\"local\"}]}";
    fixture.responses["/api/v1/sources/cue/content"] = cue;
    fixture.responses["/api/v1/sources/track/content"] = "bin";
    const std::string disc = fixture.client().download(source, root.u8string(), &fixture.cancel);
    CHECK(bytes(fs::u8path(disc)) == cue);
    CHECK(bytes(fs::u8path(disc).parent_path().parent_path() / "tracks/Track.bin") == "bin");

    // The loader keys states by the mounted disc's stem, including after a swap.
    // Two sets (and two same-named discs in one set) must never share that key.
    const auto downloadSet = [&](const std::string& id, bool rootPlaylist = false) {
        const std::string prefix = rootPlaylist ? "" : "../";
        const std::vector<std::pair<std::string, std::string>> files = {
            {rootPlaylist ? "Game.m3u" : "playlists/Game.m3u", "\xEF\xBB\xBF#EXTM3U\r\n" + prefix +
                "first/Disc 1.chd|First\r\n" + prefix + "second/Disc 1.chd\r\n" + prefix + "disc/Game.cue\r\n" + prefix + "disc/Game.iso\r\n"},
            {"first/Disc 1.chd", "generated-disc-one"},
            {"second/Disc 1.chd", "generated-disc-two"},
            {"disc/Game.cue", cue}, {"tracks/Track.bin", "bin"}, {"disc/Game.iso", "generated-iso"}};
        std::string body = "{\"files\":[";
        for (size_t i = 0; i < files.size(); ++i) {
            const std::string fileId = "set-file-" + std::to_string(i);
            const auto& file = files[i];
            if (i) body += ",";
            body += "{\"id\":" + neuro::jsonQuote(fileId) + ",\"kind\":\"rom\",\"required\":true,\"relativePath\":" +
                neuro::jsonQuote(file.first) + ",\"size\":" + std::to_string(file.second.size()) + ",\"sha256\":\"" +
                sha256Hex(file.second.data(), file.second.size()) + "\"}";
            fixture.responses["/api/v1/files/" + fileId + "/content"] = file.second;
        }
        fixture.responses["/api/v1/items/" + id + "/manifest"] = body + "]}";
        ecs::Game game = item();
        game.id = id;
        return fs::u8path(fixture.client().download(game, root.u8string(), &fixture.cancel));
    };
    const fs::path firstSet = downloadSet("multi-disc-one");
    const fs::path secondSet = downloadSet("multi-disc-two", true);
    CHECK(downloadSet("multi-disc-one") == firstSet); // rewritten descriptors participate in cache verification
    const auto firstDiscs = parseM3u(bytes(firstSet), "");
    const auto secondDiscs = parseM3u(bytes(secondSet), "");
    CHECK(firstDiscs.size() == 4 && secondDiscs.size() == 4);
    for (size_t i = 0; i < std::min(firstDiscs.size(), secondDiscs.size()); ++i) {
        const fs::path firstDisc = firstSet.parent_path() / fs::u8path(firstDiscs[i]);
        const fs::path secondDisc = secondSet.parent_path() / fs::u8path(secondDiscs[i]);
        CHECK(fs::exists(firstDisc) && fs::exists(secondDisc));
        CHECK(firstDisc.stem() != secondDisc.stem());
        CHECK(bytes(firstDisc) == bytes(secondDisc));
        for (size_t j = 0; j < i; ++j) CHECK(firstDisc.stem() != fs::u8path(firstDiscs[j]).stem());
        if (firstDisc.extension() == ".cue") {
            CHECK(bytes(firstDisc) == cue);
            CHECK(bytes(firstDisc.parent_path().parent_path() / "tracks/Track.bin") == "bin");
        }
    }
    const std::string unsafe = "FILE \"../../secrets.bin\" BINARY\n";
    fixture.responses["/api/v1/sources/cue/group"] = "{\"error\":null,\"files\":[{\"id\":\"cue\",\"relativePath\":\"disc/Game.cue\",\"size\":" + std::to_string(unsafe.size()) + ",\"availability\":\"local\"}]}";
    fixture.responses["/api/v1/sources/cue/content"] = unsafe;
    CHECK(rejects([&] { fixture.client().download(source, root.u8string(), &fixture.cancel); }));
    for (const auto& entry : fs::recursive_directory_iterator(root))
        CHECK(entry.path().filename().string().rfind(".download-", 0) != 0);
}

static int network(const std::string& origin, const std::string& rommOrigin, const std::string& offlineOrigin,
                   const fs::path& root) {
    Config config;
    config.load((root / "config.ini").u8string());
    secret::useMemoryBackend();
    ContentServerBrowser manager;
    manager.init(config, root.u8string() + "/", true);
    const auto add = [&](const std::string& address, const char* name, const char* token, int protocol) {
        std::snprintf(manager.address, sizeof manager.address, "%s", address.c_str());
        std::snprintf(manager.name, sizeof manager.name, "%s", name);
        manager.protocol = protocol;
        if (!manager.add()) throw std::runtime_error(manager.message);
        auto& tab = *manager.tabs.back();
        std::snprintf(tab.token, sizeof tab.token, "%s", token);
        manager.saveToken(tab);
    };
    add(origin, "ECS fixture", "fixture-token", 0);
    add(rommOrigin, "RomM fixture", "romm-fixture-token", 1);
    add(offlineOrigin, "Offline fixture", "offline-fixture-token", 0);
    auto& browser = *manager.tabs[0];
    auto& romm = *manager.tabs[1];
    auto& offline = *manager.tabs[2];
    offline.refresh();
    romm.refresh();
    browser.refresh();
    // Waits for the tab's download / add-on request and its catalog refresh; waitDownload for the former only.
    const auto waitFor = [](ContentServerTab& state, bool refresh) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while ((state.busy || (refresh && state.refreshing())) && std::chrono::steady_clock::now() < deadline) {
            state.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return !state.busy && !(refresh && state.refreshing());
    };
    const auto wait = [&](ContentServerTab& state) { return waitFor(state, true); };
    const auto waitDownload = [&](ContentServerTab& state) { return waitFor(state, false); };
    using Status = ContentServerTab::Status;
    // The whole catalog arrives in one refresh: no paging in the UI.
    if (!wait(browser) || browser.status != Status::Online || browser.games.size() != 2) {
        std::fprintf(stderr, "FAIL catalog: %s (%zu games)\n", browser.message.c_str(), browser.games.size());
        return 2;
    }
    LibraryService art;
    art.createTexture = [](const void* rgba, int w, int h) {
        const auto* pixels = static_cast<const unsigned char*>(rgba);
        CHECK(w == 1 && h == 1 && pixels[0] == 0x20 && pixels[3] == 0xff);
        return 1u;
    };
    art.destroyTexture = [](unsigned texture) { CHECK(texture == 1); };
    const auto coverDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto withCover = std::find_if(browser.games.begin(), browser.games.end(), [](const ecs::Game& g) { return !g.artwork.empty(); });
    CHECK(withCover != browser.games.end());
    unsigned texture = 0;
    while (withCover != browser.games.end() && !(texture = browser.cover(*withCover, art).tex) &&
           std::chrono::steady_clock::now() < coverDeadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(texture == 1);
    CHECK(fs::exists(fs::u8path(browser.cacheDir()) / "catalog.json"));
    CHECK(!fs::is_empty(fs::u8path(browser.cacheDir()) / "art"));   // covers are kept for offline starts
    const int managed = browser.games[0].entityType == "item" ? 0 : 1;
    browser.download(managed);
    if (!wait(browser) || !browser.launchReady) { std::fprintf(stderr, "FAIL download: %s\n", browser.message.c_str()); return 3; }
    const std::string managedLaunch = browser.readyPath;
    {
        const std::string image = bytes(fs::u8path(managedLaunch));
        CHECK(browser.games[size_t(managed)].crc == lib::crc32Update(0, image.data(), image.size()));   // identifies the tile
    }
    browser.download(1 - managed);
    if (!wait(browser) || !browser.launchReady) return 4;
    CHECK(bytes(fs::u8path(browser.readyPath)) == bytes(fs::u8path(managedLaunch)));
    CHECK(fs::u8path(browser.readyPath).stem() != fs::u8path(managedLaunch).stem());
    // Load in place off: two different games with the same title get a folder each.
    const fs::path shelf = root / "library";
    browser.download(managed, shelf.u8string());
    CHECK(wait(browser) && browser.launchReady && browser.copiedToLibrary);
    const fs::path firstCopy = fs::u8path(browser.readyPath);
    browser.download(1 - managed, shelf.u8string());
    CHECK(wait(browser) && browser.launchReady && browser.copiedToLibrary);
    const fs::path secondCopy = fs::u8path(browser.readyPath);
    CHECK(firstCopy.parent_path() != secondCopy.parent_path());
    CHECK(bytes(firstCopy) == bytes(fs::u8path(managedLaunch)) && bytes(secondCopy) == bytes(firstCopy));
    browser.download(managed, shelf.u8string());   // the same game again reuses its own folder
    CHECK(wait(browser) && fs::u8path(browser.readyPath).parent_path() == firstCopy.parent_path());
    // The owner marker names the server: another server's game with the same id gets its own folder.
    CHECK(bytes(firstCopy.parent_path() / ".vj-server-game").find(browser.credentialKey()) != std::string::npos);
    {   // A link in the library where the server's folder would go is refused, and nothing is written through it.
        const fs::path linked = root / "linked-library", outside = root / "outside";
        fs::create_directories(linked);
        fs::create_directories(outside);
        std::error_code error;
        fs::create_directory_symlink(outside, linked / firstCopy.parent_path().parent_path().filename(), error);
        if (!error) {
            browser.download(managed, linked.u8string());
            CHECK(wait(browser) && !browser.launchReady && browser.messageIsError && fs::is_empty(outside));
            CHECK(browser.message.find("link") != std::string::npos);
        }
    }
    browser.download(1 - managed);   // back to the cached copy the patch checks below compare against
    CHECK(wait(browser) && browser.launchReady && !browser.copiedToLibrary);
    browser.selectGame(1 - managed);
    browser.loadAddons();
    browser.selectGame(managed);   // another game selected while the list loads: its answer is not shown for this one
    CHECK(wait(browser) && !browser.addonsLoaded && browser.addons.empty());
    browser.selectGame(1 - managed);
    browser.loadAddons();
    CHECK(wait(browser) && browser.addonsLoaded && browser.addons.size() == 1);
    if (browser.addons.size() != 1) return 8;
    browser.downloadAddon(browser.addons[0], true);
    CHECK(wait(browser) && browser.patchReady.has_value());
    if (!browser.patchReady) return 9;
    CHECK(browser.patchReady->base == browser.readyPath);
    CHECK(bytes(fs::u8path(browser.patchReady->patch)) == "PATCHEOF");
    CHECK(bytes(fs::u8path(browser.patchReady->base)) == bytes(fs::u8path(managedLaunch)));
    std::printf("SERVER_PATCH %s\n", browser.patchReady->patch.c_str());
    const ecs::Client denied(origin, "deny-companion");
    bool authorizationReported = false;
    try {
        denied.downloadAddon(browser.addons.front(), root.u8string(), nullptr);
    } catch (const std::runtime_error& error) {
        authorizationReported = std::string(error.what()).find("This token cannot read") != std::string::npos;
    }
    CHECK(authorizationReported);

    CHECK(wait(offline) && offline.status == Status::Offline && !offline.message.empty() && offline.games.empty());
    // RomM: both cartridges (two pages) and the CD in one list.  RomM IDs overlap the ECS fixture's.
    CHECK(wait(romm) && romm.status == Status::Online && romm.games.size() == 3);
    if (romm.games.size() != 3) return 5;
    const auto rommCd = std::find_if(romm.games.begin(), romm.games.end(), [](const ecs::Game& g) { return ecs::isDisc(g); });
    CHECK(rommCd != romm.games.end() && std::count_if(romm.games.begin(), romm.games.end(), ecs::isDisc) == 1);
    const int cd = int(rommCd - romm.games.begin()), cart0 = cd == 0 ? 1 : 0, cart1 = cd == 2 ? 1 : 2;
    CHECK(romm.games[size_t(cart0)].id == "42" &&
          std::any_of(browser.games.begin(), browser.games.end(), [](const ecs::Game& g) { return g.id == "42"; }));
    CHECK(romm.games[size_t(cart0)].artwork.empty());
    const ecs::Client rommClient(rommOrigin, "romm-fixture-token", http::get, ecs::Protocol::RomM);
    CHECK(rommClient.artwork(romm.games[size_t(cart1)], nullptr).empty()); // missing advertised cover is harmless
    auto offOriginCover = romm.games[size_t(cart1)];
    offOriginCover.artwork = "https://untrusted.invalid/secret";
    CHECK(rommClient.artwork(offOriginCover, nullptr).empty());
    romm.download(cart0);
    if (!wait(romm) || !romm.launchReady) {
        std::fprintf(stderr, "FAIL RomM download: %s\n", romm.message.c_str());
        return 6;
    }
    const std::string rommLaunch = romm.readyPath;
    romm.selectGame(cart0);
    romm.loadAddons();
    CHECK(wait(romm) && romm.addonsLoaded && romm.addons.size() == 2);
    if (romm.addons.size() != 2) return 10;
    CHECK(romm.addons[0].canBoot(romm.games[size_t(cart0)]) && !romm.addons[1].canBoot(romm.games[size_t(cart0)]));
    romm.downloadAddon(romm.addons[1], false);
    CHECK(wait(romm) && !romm.patchReady && romm.message.rfind("Saved add-on to ", 0) == 0);
    CHECK(bytes(fs::u8path(romm.message.substr(16))) == "mod-data");

    CHECK(bytes(fs::u8path(rommLaunch)) == bytes(fs::u8path(managedLaunch)));
    CHECK(fs::u8path(rommLaunch).stem() != fs::u8path(managedLaunch).stem());
    CHECK(!rommClient.artwork(romm.games[size_t(cd)], nullptr).empty());
    romm.download(cd);
    CHECK(wait(romm) && romm.launchReady && !romm.copiedToLibrary);
    CHECK(bytes(fs::u8path(romm.readyPath)) == "FILE \"Track.bin\" BINARY\n  TRACK 01 MODE1/2352\n");
    CHECK(bytes(fs::u8path(romm.readyPath).parent_path() / "Track.bin") == "track");
    // Load in place off: the CD is copied, tracks and all, into a library folder under the server's name.
    const fs::path library = root / "library";
    romm.download(cd, library.u8string());
    CHECK(wait(romm) && romm.launchReady && romm.copiedToLibrary);
    const fs::path copied = fs::u8path(romm.readyPath);
    CHECK(copied.u8string().rfind((library / "RomM fixture" / "Fixture game").u8string(), 0) == 0);
    CHECK(bytes(copied) == "FILE \"Track.bin\" BINARY\n  TRACK 01 MODE1/2352\n");
    CHECK(bytes(copied.parent_path() / "Track.bin") == "track");
    romm.filter = 2;
    romm.loadInPlace = false;
    manager.select(1);
    manager.save();
    Config restoredConfig;
    restoredConfig.load((root / "config.ini").u8string());
    ContentServerBrowser restored;
    restored.init(restoredConfig, root.u8string() + "/", true);
    CHECK(restored.tabs.size() == 3);
    if (restored.tabs.size() != 3) return 7;
    // A restart shows every saved list before any request, and remembers the selected server.
    auto& restoredEcs = *restored.tabs[0];
    CHECK(restoredEcs.status == Status::Unchecked && restoredEcs.games.size() == 2 && restoredEcs.refreshed > 0);
    CHECK(std::count_if(restoredEcs.games.begin(), restoredEcs.games.end(), [](const ecs::Game& g) { return g.crc != 0; }) == 2);
    CHECK(restored.tabs[1]->games.size() == 3 && restored.tabs[2]->games.empty());
    CHECK(restored.active() == restored.tabs[1].get());
    CHECK(std::string(restoredEcs.token) == "fixture-token");
    CHECK(restored.tabs[1]->name == "RomM fixture" && std::string(restored.tabs[1]->token) == "romm-fixture-token");
    CHECK(restored.tabs[1]->filter == 2 && !restored.tabs[1]->loadInPlace);
    // A rejected token is reported as such, not as offline, and the saved list stays.
    std::snprintf(restoredEcs.token, sizeof restoredEcs.token, "%s", "wrong-token");
    restoredEcs.refresh();
    CHECK(wait(restoredEcs) && restoredEcs.status == Status::AuthFailed && restoredEcs.games.size() == 2);
    // A game downloaded before boots from disk while the server will not answer, without asking it.
    restoredEcs.download(0);
    CHECK(!restoredEcs.busy && restoredEcs.launchReady && fs::exists(fs::u8path(restoredEcs.readyPath)));
    restoredEcs.launchReady = false;
    // The saved list stays playable while a (slow) refresh runs.
    std::snprintf(restoredEcs.token, sizeof restoredEcs.token, "%s", "slow-fixture-token");
    restoredEcs.refresh();
    restoredEcs.download(0);
    CHECK(waitDownload(restoredEcs) && restoredEcs.launchReady && restoredEcs.refreshing());
    CHECK(wait(restoredEcs) && restoredEcs.status == Status::Online && restoredEcs.games.size() == 2);
    // Thought online, but the request fails: the earlier download plays instead of a dead click.
    restoredEcs.launchReady = false;
    std::snprintf(restoredEcs.token, sizeof restoredEcs.token, "%s", "wrong-token");
    restoredEcs.download(0);
    CHECK(wait(restoredEcs) && restoredEcs.launchReady && !restoredEcs.messageIsError &&
          restoredEcs.status == Status::AuthFailed && fs::exists(fs::u8path(restoredEcs.readyPath)));
    std::snprintf(restoredEcs.token, sizeof restoredEcs.token, "%s", "fixture-token");
    for (const auto& tab : restored.tabs)
        CHECK(bytes(fs::u8path(tab->cacheDir()) / "catalog.json").find("fixture-token") == std::string::npos);
    restored.stop();
    CHECK(bytes(root / "config.ini").find("fixture-token") == std::string::npos);
    http::Options options;
    options.bearerToken = "fixture-token";
    http::Response response;
    CHECK(http::get(origin + "/redirect", response, 1024, nullptr, options));
    CHECK(response.status == 302); // credentials never follow redirects, even with the default setting
    options.bearerToken.clear();
    CHECK(http::get(origin + "/redirect", response, 1024, nullptr, options));
    CHECK(response.status == 200 && std::string(response.body.begin(), response.body.end()) == "public");
    options.bearerToken = "invalid\r\nInjected: header";
    CHECK(!http::get(origin + "/public", response, 1024, nullptr, options));
    std::printf("LAUNCH %s\n", managedLaunch.c_str());
    std::printf("SOURCE_LAUNCH %s\n", browser.readyPath.c_str());
    std::printf("ROMM_LAUNCH %s\n", rommLaunch.c_str());
    const std::string forgottenCache = manager.tabs[0]->cacheDir();
    CHECK(manager.forget(0));
    CHECK(!fs::exists(fs::u8path(forgottenCache)));
    CHECK(manager.tabs.size() == 2 && manager.tabs[0]->origin == rommOrigin);
    CHECK(manager.tabs[0]->games.size() == 3);
    std::string saved;
    CHECK(secret::active().get("io.github.libretro.VirtualJaguar.ContentServer", origin, saved) == secret::Status::NotFound);
    return failures ? 1 : 0;
}

int main(int argc, char** argv) {
    const fs::path root = fs::temp_directory_path() / ("vj-ecs-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    int result = 1;
    try {
        if (argc == 5 && std::string(argv[1]) == "--servers") result = network(argv[2], argv[3], argv[4], root);
        else { tests(root); result = failures ? 1 : 0; std::printf("Content server checks: %d failures\n", failures); }
    } catch (const std::exception& error) { std::fprintf(stderr, "FAIL %s\n", error.what()); }
    // Integration driver owns the published game until its headless launch finishes.
    if (argc != 5) fs::remove_all(root);
    else std::printf("CACHE %s\n", root.u8string().c_str());
    return result;
}
