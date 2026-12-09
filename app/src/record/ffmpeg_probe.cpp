#include "record/ffmpeg_probe.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>

#include "record/proc.h"

namespace vj::rec {

namespace {

namespace fs = std::filesystem;

bool isDigit(char c) { return c >= '0' && c <= '9'; }

std::string firstLine(const std::string& s)
{
    const size_t e = s.find_first_of("\r\n");
    return e == std::string::npos ? s : s.substr(0, e);
}

std::string lastNonEmptyLine(const std::string& s)
{
    size_t end = s.size();
    while (end > 0) {
        size_t start = end;
        while (start > 0 && s[start - 1] != '\n' && s[start - 1] != '\r') --start;
        std::string line = s.substr(start, end - start);
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
        size_t lead = 0;
        while (lead < line.size() && std::isspace(static_cast<unsigned char>(line[lead]))) ++lead;
        if (lead < line.size()) return line.substr(lead);
        end = start > 0 ? start - 1 : 0;
    }
    return {};
}

bool endsWith(const std::string& s, const char* suffix)
{
    const std::string x = suffix;
    return s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0;
}

const char* const kH264Order[] = {"h264_videotoolbox", "h264_nvenc", "h264_qsv", "h264_amf", "h264_vaapi", "libx264", "libopenh264", "h264_mf"};
const char* const kHevcOrder[] = {"hevc_videotoolbox", "hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_vaapi", "libx265"};

bool usable(const FfmpegInfo& info, const std::string& enc)
{
    if (!info.encoders.count(enc)) return false;
    const auto it = info.hw.find(enc);
    return it == info.hw.end() || it->second.first != HwState::Unusable;
}

}  // namespace

Version parseVersion(const std::string& versionOutput)
{
    Version v;
    const std::string line = firstLine(versionOutput);
    const std::string key = "version ";
    const size_t at = line.find(key);
    if (at == std::string::npos) return v;
    size_t b = at + key.size();
    size_t e = b;
    while (e < line.size() && !std::isspace(static_cast<unsigned char>(line[e]))) ++e;
    v.text = line.substr(b, e - b);
    if (v.text.empty()) return v;

    size_t i = 0;
    // Release builds are tagged "n6.1.1"; a git build "N-109542-g..." has no digit right after the N.
    if ((v.text[0] == 'n') && v.text.size() > 1 && isDigit(v.text[1])) i = 1;
    size_t j = i;
    while (j < v.text.size() && isDigit(v.text[j])) ++j;
    if (j == i || j - i > 6 || j >= v.text.size() || v.text[j] != '.') return v;   // needs "major.minor"
    size_t k = j + 1;
    size_t m = k;
    while (m < v.text.size() && isDigit(v.text[m])) ++m;
    if (m == k || m - k > 6) return v;
    v.major = std::atoi(v.text.substr(i, j - i).c_str());
    v.minor = std::atoi(v.text.substr(k, m - k).c_str());
    v.known = true;
    return v;
}

std::set<std::string> parseEncoders(const std::string& encodersOutput)
{
    // The list follows a "------" line; before it come the "Encoders:" header and the flag legend.
    std::set<std::string> out;
    size_t pos = 0;
    bool listing = false;
    const bool hasRule = encodersOutput.find("\n ------") != std::string::npos || encodersOutput.compare(0, 7, " ------") == 0;
    listing = !hasRule;   // without the rule line, accept any line that has the shape of an entry
    while (pos <= encodersOutput.size()) {
        size_t nl = encodersOutput.find('\n', pos);
        if (nl == std::string::npos) nl = encodersOutput.size();
        std::string line = encodersOutput.substr(pos, nl - pos);
        pos = nl + 1;
        while (!line.empty() && (line.back() == '\r' || std::isspace(static_cast<unsigned char>(line.back())))) line.pop_back();
        if (line.empty()) continue;
        if (!listing) {
            if (line.find("------") != std::string::npos) listing = true;
            continue;
        }
        // " V....D name   description": a 6-character flag field, then the name.
        size_t i = 0;
        while (i < line.size() && line[i] == ' ') ++i;
        if (line.size() < i + 8) continue;
        const std::string flags = line.substr(i, 6);
        if (flags[0] != 'V' && flags[0] != 'A' && flags[0] != 'S') continue;
        bool shape = line[i + 6] == ' ';
        for (size_t f = 1; f < 6 && shape; ++f) shape = flags[f] == '.' || std::isupper(static_cast<unsigned char>(flags[f]));
        if (!shape) continue;
        size_t b = i + 7;
        while (b < line.size() && line[b] == ' ') ++b;
        size_t e = b;
        while (e < line.size() && line[e] != ' ') ++e;
        if (e == b) continue;
        const std::string name = line.substr(b, e - b);
        if (name == "=") continue;   // a legend line ("V..... = Video")
        out.insert(name);
    }
    return out;
}

std::vector<std::string> ffmpegSearchDirs()
{
#if defined(__APPLE__)
    return {"/opt/homebrew/bin", "/usr/local/bin", "/opt/local/bin"};
#elif defined(_WIN32)
    std::vector<std::string> d;
    auto env = [](const char* n) { const char* v = std::getenv(n); return v ? std::string(v) : std::string(); };
    const std::string local = env("LOCALAPPDATA"), profile = env("USERPROFILE"), choco = env("ChocolateyInstall");
    if (!local.empty()) d.push_back((fs::path(local) / "Microsoft" / "WinGet" / "Links").string());
    d.push_back("C:\\Program Files\\WinGet\\Links");
    const std::string scoop = env("SCOOP");
    if (!scoop.empty()) d.push_back((fs::path(scoop) / "shims").string());
    if (!profile.empty()) d.push_back((fs::path(profile) / "scoop" / "shims").string());
    d.push_back(choco.empty() ? "C:\\ProgramData\\chocolatey\\bin" : (fs::path(choco) / "bin").string());
    return d;
#else
    return {"/usr/bin", "/usr/local/bin", "/snap/bin"};
#endif
}

std::string findFfmpeg(const std::string& userPath, const std::string& exeDir, const std::vector<std::string>& dirs)
{
    if (!userPath.empty() && isExecutableFile(userPath)) return userPath;
    if (!exeDir.empty()) {
        // Next to the executable, and a macOS bundle's Resources folder (the executable is in Contents/MacOS).
        const std::vector<std::string> near = {exeDir, (fs::path(exeDir) / ".." / "Resources").lexically_normal().string()};
        const std::string hit = findExecutable("ffmpeg", near);
        if (!hit.empty()) return hit;
    }
    const std::string onPath = findExecutable("ffmpeg", pathDirs());
    if (!onPath.empty()) return onPath;
    return findExecutable("ffmpeg", dirs);
}

bool probeFfmpeg(const std::string& path, FfmpegInfo& out)
{
    const ProcResult ver = runCapture({path, "-version"}, 8000);
    if (!ver.started || ver.timedOut || ver.exitCode != 0) return false;
    // A user-chosen program that is not ffmpeg must not probe as OK.
    {
        size_t b = 0;
        while (b < ver.out.size() && std::isspace(static_cast<unsigned char>(ver.out[b]))) ++b;
        if (ver.out.compare(b, 14, "ffmpeg version") != 0) return false;
    }
    const ProcResult enc = runCapture({path, "-hide_banner", "-encoders"}, 15000);
    if (!enc.started || enc.timedOut || enc.exitCode != 0) return false;

    FfmpegInfo info;
    info.path = path;
    info.encoders = parseEncoders(enc.out);
    if (info.encoders.empty()) return false;
    info.version = parseVersion(ver.out);
    info.tooOld = info.version.known && (info.version.major < 5 || (info.version.major == 5 && info.version.minor < 1));
    out = std::move(info);
    return true;
}

void testHardwareEncoder(FfmpegInfo& info, const std::string& encoder)
{
    if (!info.encoders.count(encoder)) {
        info.hw[encoder] = {HwState::Unusable, "not built into this ffmpeg"};
        return;
    }
    std::vector<std::string> argv = {info.path, "-hide_banner", "-v", "error"};
    const bool vaapi = endsWith(encoder, "_vaapi");
    if (vaapi) {
        argv.push_back("-vaapi_device");
        argv.push_back("/dev/dri/renderD128");
    }
    for (const char* a : {"-f", "lavfi", "-i", "color=c=black:s=320x240:r=30"}) argv.push_back(a);
    if (vaapi) {
        argv.push_back("-vf");
        argv.push_back("format=nv12,hwupload");
    }
    for (const char* a : {"-frames:v", "1", "-c:v"}) argv.push_back(a);
    argv.push_back(encoder);
    for (const char* a : {"-f", "null", "-"}) argv.push_back(a);

    const ProcResult r = runCapture(argv, 10000);
    if (!r.started) {
        info.hw[encoder] = {HwState::Unusable, "could not run ffmpeg"};
    } else if (r.timedOut) {
        info.hw[encoder] = {HwState::Unusable, "timed out"};
    } else if (r.exitCode != 0) {
        std::string why = lastNonEmptyLine(r.err);
        if (why.empty()) why = "ffmpeg exited with status " + std::to_string(r.exitCode);
        info.hw[encoder] = {HwState::Unusable, why};
    } else {
        info.hw[encoder] = {HwState::Usable, std::string()};
    }
}

std::string resolveEncoder(const std::string& wanted, const FfmpegInfo& info)
{
    if (wanted == "auto-h264") {
        for (const char* e : kH264Order)
            if (usable(info, e)) return e;
        return {};
    }
    if (wanted == "auto-hevc") {
        for (const char* e : kHevcOrder)
            if (usable(info, e)) return e;
        return {};
    }
    return usable(info, wanted) ? wanted : std::string();
}

}  // namespace vj::rec
