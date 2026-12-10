#include "record/record_presets.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <locale>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "config.h"
#include "record/path_utf8.h"

namespace vj::rec {

namespace {

Preset makeBuiltin(const char* name, const char* container, const char* encoder, int quality, const char* pixFmt,
                   int minLines, const char* speed, const char* audio, int audioKbps)
{
    Preset p;
    p.name = name;
    p.builtin = true;
    p.container = container;
    p.videoEncoder = encoder;
    p.quality = quality;
    p.pixFmt = pixFmt;
    p.minLines = minLines;
    p.speed = speed;
    p.audioCodec = audio;
    p.audioKbps = audioKbps;
    return p;
}

const char* const kPrefix = "preset.";

// The stored fields.  remove() erases exactly these.
const char* const kFields[] = {"container", "videoEncoder", "quality",       "bitrateKbps", "speed",
                               "pixFmt",    "scaleMultiple", "minLines",     "scaleSmooth", "fps",
                               "audioCodec", "audioKbps",    "imageFormat",  "extraArgs"};

std::string keyFor(const std::string& name, const char* field) { return kPrefix + name + "." + field; }

std::string oneLine(std::string s)
{
    for (char& c : s)
        if (c == '\n' || c == '\r') c = ' ';
    return s;
}

bool isBuiltinName(const std::string& n)
{
    for (const Preset& b : builtinPresets())
        if (b.name == n) return true;
    return false;
}

// A name must survive a round trip through "key=value" lines.
bool nameStorable(const std::string& n, std::string& err)
{
    if (n.empty()) { err = "The preset needs a name."; return false; }
    if (n.front() == ' ' || n.back() == ' ' || n.front() == '\t' || n.back() == '\t') {
        err = "The preset name cannot start or end with a space.";
        return false;
    }
    for (unsigned char c : n)
        if (c < 0x20 || c == 0x7f || c == '=') {
            err = "The preset name cannot contain '=' or control characters.";
            return false;
        }
    return true;
}

Preset readPreset(const vj::Config& c, const std::string& name)
{
    const Preset d;   // defaults for any field the file lacks
    Preset p;
    p.name = name;
    p.container = c.get(keyFor(name, "container"));
    p.videoEncoder = c.get(keyFor(name, "videoEncoder"));
    p.quality = c.getInt(keyFor(name, "quality"), d.quality);
    p.bitrateKbps = c.getInt(keyFor(name, "bitrateKbps"), d.bitrateKbps);
    p.speed = c.get(keyFor(name, "speed"));
    p.pixFmt = c.get(keyFor(name, "pixFmt"));
    p.scaleMultiple = c.getInt(keyFor(name, "scaleMultiple"), 0);
    p.minLines = c.getInt(keyFor(name, "minLines"), 0);
    p.scaleSmooth = c.getBool(keyFor(name, "scaleSmooth"), false);
    std::istringstream fpsIn(c.get(keyFor(name, "fps"), "0"));
    fpsIn.imbue(std::locale::classic());
    if (!(fpsIn >> p.fps)) p.fps = 0;
    p.audioCodec = c.get(keyFor(name, "audioCodec"), d.audioCodec);
    p.audioKbps = c.getInt(keyFor(name, "audioKbps"), d.audioKbps);
    p.imageFormat = c.get(keyFor(name, "imageFormat"), d.imageFormat);
    p.extraArgs = c.get(keyFor(name, "extraArgs"));
    return p;
}

vj::Config loadConfig(const std::string& file)
{
    vj::Config c;
    c.load(file);
    return c;
}

}  // namespace

const std::vector<Preset>& builtinPresets()
{
    static const std::vector<Preset> presets = {
        // "veryfast" for the two software-capable H.264 / HEVC presets: the encode runs live, next to the emulation, and must not
        // compete with it.  (ffmpeg_args.cpp passes it only to the encoders that take such a word.)
        makeBuiltin("Share (H.264 MP4)", "mp4", "auto-h264", 20, "yuv420p", 1080, "veryfast", "aac", 192),
        makeBuiltin("High quality (HEVC MP4)", "mp4", "auto-hevc", 18, "yuv420p", 1080, "veryfast", "aac", 256),
        makeBuiltin("Lossless (FFV1 + FLAC, MKV)", "mkv", "ffv1", 20, "bgr0", 0, "", "flac", 0),
        makeBuiltin("Editing (ProRes 422 HQ, MOV)", "mov", "prores_ks", 20, "yuv422p10le", 1080, "", "pcm_s16le", 0),
        makeBuiltin("Small (AV1 + Opus, MKV)", "mkv", "libsvtav1", 30, "yuv420p", 1080, "", "libopus", 128),
        makeBuiltin("Image sequence (PNG + FLAC)", "images", "png", 20, "rgb24", 0, "", "flac", 0),
    };
    return presets;
}

PresetStore::PresetStore(const std::string& file) : file_(file) { reload(); }

void PresetStore::reload()
{
    cache_ = builtinPresets();
    vj::Config c = loadConfig(file_);
    std::set<std::string> names;
    for (const auto& kv : c.withPrefix(kPrefix)) {
        size_t dot = kv.first.rfind('.');
        if (dot == std::string::npos || dot == 0) continue;
        if (kv.first.compare(dot + 1, std::string::npos, "container") == 0) names.insert(kv.first.substr(0, dot));
    }
    for (const std::string& n : names)
        if (!isBuiltinName(n)) cache_.push_back(readPreset(c, n));
}

std::vector<Preset> PresetStore::all() const { return cache_; }

const Preset* PresetStore::find(const std::string& name) const
{
    for (const Preset& p : cache_)
        if (p.name == name) return &p;
    return nullptr;
}

bool PresetStore::save(const Preset& p, std::string& err)
{
    err.clear();
    if (isBuiltinName(p.name)) {
        err = "\"" + p.name + "\" is a built-in preset; duplicate it to change it.";
        return false;
    }
    if (!nameStorable(p.name, err)) return false;
    vj::Config c = loadConfig(file_);
    std::ostringstream fps;   // classic locale: the file always holds a dot
    fps.imbue(std::locale::classic());
    fps.setf(std::ios::fixed);
    fps.precision(6);
    fps << p.fps;
    c.set(keyFor(p.name, "container"), p.container);
    c.set(keyFor(p.name, "videoEncoder"), p.videoEncoder);
    c.setInt(keyFor(p.name, "quality"), p.quality);
    c.setInt(keyFor(p.name, "bitrateKbps"), p.bitrateKbps);
    c.set(keyFor(p.name, "speed"), p.speed);
    c.set(keyFor(p.name, "pixFmt"), p.pixFmt);
    c.setInt(keyFor(p.name, "scaleMultiple"), p.scaleMultiple);
    c.setInt(keyFor(p.name, "minLines"), p.minLines);
    c.setBool(keyFor(p.name, "scaleSmooth"), p.scaleSmooth);
    c.set(keyFor(p.name, "fps"), fps.str());
    c.set(keyFor(p.name, "audioCodec"), p.audioCodec);
    c.setInt(keyFor(p.name, "audioKbps"), p.audioKbps);
    c.set(keyFor(p.name, "imageFormat"), p.imageFormat);
    c.set(keyFor(p.name, "extraArgs"), oneLine(p.extraArgs));
    if (!c.save()) {
        err = "Could not write " + file_ + ".";
        return false;
    }
    reload();
    return true;
}

bool PresetStore::remove(const std::string& name)
{
    if (isBuiltinName(name) || !find(name)) return false;
    vj::Config c = loadConfig(file_);
    for (const char* f : kFields) c.erase(keyFor(name, f));
    if (!c.save()) return false;
    reload();
    return true;
}

std::string PresetStore::duplicate(const std::string& name)
{
    const Preset* src = find(name);
    if (!src) return "";
    Preset copy = *src;
    std::string candidate = name + " copy";
    for (int n = 2; find(candidate); ++n) candidate = name + " copy " + std::to_string(n);
    copy.name = candidate;
    copy.builtin = false;
    std::string err;
    return save(copy, err) ? candidate : std::string();
}

bool isWindowsReservedName(const std::string& fileName)
{
    // Windows opens a device for these however the name goes on: "NUL.txt" is NUL, and trailing spaces and dots are dropped first.
    std::string base = fileName.substr(0, fileName.find('.'));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    std::string u;
    for (char c : base) u += (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c;
    if (u == "CON" || u == "PRN" || u == "AUX" || u == "NUL" || u == "CONIN$" || u == "CONOUT$") return true;
    if (u.size() == 4 && (u.compare(0, 3, "COM") == 0 || u.compare(0, 3, "LPT") == 0) && u[3] >= '1' && u[3] <= '9') return true;
    // COM¹ COM² COM³ (and LPT): the superscript digits, UTF-8 C2 B9 / C2 B2 / C2 B3.
    if (u.size() == 5 && (u.compare(0, 3, "COM") == 0 || u.compare(0, 3, "LPT") == 0) && (unsigned char)u[3] == 0xC2 &&
        ((unsigned char)u[4] == 0xB9 || (unsigned char)u[4] == 0xB2 || (unsigned char)u[4] == 0xB3))
        return true;
    return false;
}

std::string safeFileStem(const std::string& gameName)
{
    std::string s;
    for (unsigned char c : gameName) {
        if (c < 0x20 || c == 0x7f) continue;
        if (std::string("/\\:*?\"<>|").find(char(c)) != std::string::npos) continue;
        s += char(c);
    }
    auto trim = [](std::string& t) {
        size_t a = t.find_first_not_of(" .");
        if (a == std::string::npos) { t.clear(); return; }
        t.erase(0, a);
        t.erase(t.find_last_not_of(" .") + 1);
    };
    trim(s);
    const size_t kMax = 120;
    if (s.size() > kMax) {
        size_t cut = kMax;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;   // never split a character
        s.resize(cut);
        trim(s);
    }
    if (s.empty()) return "Virtual Jaguar";
    return s;
}

bool applyContainerExtension(std::string& file, const Preset& p, std::string& err, bool windowsNames)
{
    if (file.empty()) return true;
    if (windowsNames) {   // the file's own name (or an image sequence's folder name), not the folders on the way to it
        std::string last = file;
        while (!last.empty() && (last.back() == '/' || last.back() == '\\')) last.pop_back();
        const size_t cut = last.find_last_of("/\\");
        if (cut != std::string::npos) last = last.substr(cut + 1);
        // "C:NUL.mp4" (a drive-relative name, no separator) is NUL on drive C: the drive letter is not part of the name.
        if (last.size() >= 2 && last[1] == ':' && std::isalpha((unsigned char)last[0])) last = last.substr(2);
        if (isWindowsReservedName(last)) {
            err = "--record: " + last + " is a reserved file name on Windows; pick another name";
            return false;
        }
    }
    if (p.container == "images") return true;
    if (file.back() == '/' || file.back() == '\\') {   // a folder: the file's name comes from FILE, nothing is made up
        err = "--record: " + file + " names a folder; give a file name";
        return false;
    }
    const std::string want = p.container;
    std::string name = file;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) {   // none (or a trailing dot): the preset's
        file += (dot == std::string::npos ? "." : "") + want;
        return true;
    }
    std::string have = name.substr(dot + 1);
    for (char& c : have) c = (char)std::tolower((unsigned char)c);
    if (have == want) return true;
    err = "--record: " + file + " ends in ." + name.substr(dot + 1) + " but the preset writes ." + want;
    return false;
}

std::string outputPath(const std::string& folder, const std::string& gameName, const Preset& p, std::time_t now)
{
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H.%M.%S", &tmv);
    std::string base = folder;
    if (!base.empty() && base.back() != '/' && base.back() != '\\') base += '/';
    base += safeFileStem(gameName) + " " + stamp;
    const std::string ext = p.container == "images" ? "" : "." + p.container;
    std::string path = base + ext;
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(pathFromUtf8(path), ec); ++n) path = base + " (" + std::to_string(n) + ")" + ext;
    return path;
}

}  // namespace vj::rec
