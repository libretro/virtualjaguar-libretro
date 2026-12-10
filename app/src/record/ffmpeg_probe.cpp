#include "record/ffmpeg_probe.h"
#include "record/vaapi_device.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <set>
#include <sstream>
#include <system_error>
#include <string>
#include <utility>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/path_utf8.h"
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

std::vector<std::string> wingetFfmpegDirs(const std::string& wingetRoot)
{
    std::vector<std::string> out;
    if (wingetRoot.empty()) return out;
    std::error_code ec;
    auto isDir = [&](const fs::path& p) { return fs::is_directory(p, ec); };
    const fs::path root = pathFromUtf8(wingetRoot);
    if (isDir(root / "Links")) out.push_back(pathToUtf8(root / "Links"));
    auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    // Names in natural order: a run of digits compares as a number, so ffmpeg-10.0 comes after ffmpeg-8.0 and ffmpeg-9.1.
    auto naturalLess = [](const fs::path& pa, const fs::path& pb) {
        const std::string a = pathToUtf8(pa.filename()), b = pathToUtf8(pb.filename());
        size_t i = 0, j = 0;
        while (i < a.size() && j < b.size()) {
            if (std::isdigit((unsigned char)a[i]) && std::isdigit((unsigned char)b[j])) {
                size_t ie = i, je = j;
                while (ie < a.size() && std::isdigit((unsigned char)a[ie])) ++ie;
                while (je < b.size() && std::isdigit((unsigned char)b[je])) ++je;
                std::string x = a.substr(i, ie - i), y = b.substr(j, je - j);
                x.erase(0, std::min(x.find_first_not_of('0'), x.size()));
                y.erase(0, std::min(y.find_first_not_of('0'), y.size()));
                if (x.size() != y.size()) return x.size() < y.size();
                if (x != y) return x < y;
                i = ie;
                j = je;
            } else {
                if (a[i] != b[j]) return a[i] < b[j];
                ++i;
                ++j;
            }
        }
        return a.size() - i < b.size() - j;
    };
    // Every directory of `dir`, by name in natural order, newest last (names carry the version) -- walked backwards by the callers.
    auto subdirs = [&](const fs::path& dir) {
        std::vector<fs::path> v;
        fs::directory_iterator it(dir, ec), end;
        for (; !ec && it != end; it.increment(ec))
            if (fs::is_directory(it->path(), ec)) v.push_back(it->path());
        std::sort(v.begin(), v.end(), naturalLess);
        return v;
    };
    // Every candidate bin folder across all the FFmpeg packages, then ordered by release, newest first: a release in a lexically later
    // package must not beat a newer one in an earlier package.  The release is the number after "ffmpeg-" in the folder's name
    // (ffmpeg-8.0-full_build); a build with none (ffmpeg-master-latest-win64-gpl, a package's own bin) is unversioned and comes after
    // every numbered one, by package name, last first, so the order is the same on every run.
    struct Cand {
        std::string dir;
        std::string package;
        std::vector<long> version;   // empty = unversioned
    };
    auto releaseOf = [](const std::string& name) {
        std::vector<long> v;
        const size_t at = name.find("ffmpeg-");
        size_t i = at == std::string::npos ? name.size() : at + 7;
        while (i < name.size() && std::isdigit((unsigned char)name[i])) {
            size_t e = i;
            long n = 0;
            while (e < name.size() && std::isdigit((unsigned char)name[e])) n = n * 10 + (name[e++] - '0');
            v.push_back(n);
            if (e + 1 < name.size() && name[e] == '.' && std::isdigit((unsigned char)name[e + 1])) i = e + 1;
            else break;
        }
        return v;
    };
    std::vector<Cand> cands;
    for (const fs::path& p : subdirs(root / "Packages")) {
        const std::string pkg = pathToUtf8(p.filename());
        if (lower(pkg).find("ffmpeg") == std::string::npos) continue;
        for (const fs::path& q : subdirs(p))   // <package>\ffmpeg-<version>-full_build\bin
            if (isDir(q / "bin")) cands.push_back({pathToUtf8(q / "bin"), pkg, releaseOf(pathToUtf8(q.filename()))});
        if (isDir(p / "bin")) cands.push_back({pathToUtf8(p / "bin"), pkg, {}});   // a package with ffmpeg.exe in its own bin
    }
    std::stable_sort(cands.begin(), cands.end(), [&](const Cand& a, const Cand& b) {
        if (a.version.empty() != b.version.empty()) return !a.version.empty();   // numbered first
        if (a.version != b.version) return a.version > b.version;
        return naturalLess(fs::path(b.package), fs::path(a.package));              // then the later package name first
    });
    for (const Cand& c : cands) out.push_back(c.dir);
    return out;
}

std::vector<std::string> ffmpegSearchDirs()
{
#if defined(__APPLE__)
    return {"/opt/homebrew/bin", "/usr/local/bin", "/opt/local/bin"};
#elif defined(_WIN32)
    std::vector<std::string> d;
    const std::string local = envUtf8("LOCALAPPDATA"), profile = envUtf8("USERPROFILE"), choco = envUtf8("ChocolateyInstall");
    auto join = [](const std::string& base, std::initializer_list<const char*> parts) {
        fs::path p = pathFromUtf8(base);
        for (const char* part : parts) p /= part;
        return pathToUtf8(p);
    };
    // WinGet: the Links alias, and the packages' own bin folders when the alias is missing (user install, then machine-wide).
    if (!local.empty())
        for (std::string& w : wingetFfmpegDirs(join(local, {"Microsoft", "WinGet"}))) d.push_back(std::move(w));
    const std::string programFiles = envUtf8("ProgramFiles");
    for (std::string& w : wingetFfmpegDirs(join(programFiles.empty() ? "C:\\Program Files" : programFiles, {"WinGet"}))) d.push_back(std::move(w));
    const std::string scoop = envUtf8("SCOOP");
    if (!scoop.empty()) d.push_back(join(scoop, {"shims"}));
    if (!profile.empty()) d.push_back(join(profile, {"scoop", "shims"}));
    d.push_back(choco.empty() ? "C:\\ProgramData\\chocolatey\\bin" : join(choco, {"bin"}));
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
        const std::vector<std::string> near = {exeDir, pathToUtf8((pathFromUtf8(exeDir) / ".." / "Resources").lexically_normal())};
        const std::string hit = findExecutable("ffmpeg", near);
        if (!hit.empty()) return hit;
    }
    const std::string onPath = findExecutable("ffmpeg", pathDirs());
    if (!onPath.empty()) return onPath;
    return findExecutable("ffmpeg", dirs);
}

std::set<std::string> parseOutputProtocols(const std::string& text)
{
    std::set<std::string> out;
    std::istringstream in(text);
    std::string line;
    bool outputs = false;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || std::isspace((unsigned char)line.back()))) line.pop_back();
        size_t b = 0;
        while (b < line.size() && std::isspace((unsigned char)line[b])) ++b;
        const std::string t = line.substr(b);
        if (t.empty()) continue;
        if (t == "Output:") {
            outputs = true;
            continue;
        }
        if (t == "Input:" || t == "Supported file protocols:") {
            outputs = false;
            continue;
        }
        if (outputs && t.find(' ') == std::string::npos) out.insert(t);
    }
    return out;
}

std::set<std::string> parseMuxers(const std::string& text)
{
    // " E  flv             FLV (Flash Video)": a space, the flags D and E in their columns, a space, the name, then the description.
    std::set<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() < 5 || line[0] != ' ' || (line[1] != 'D' && line[1] != ' ') || line[2] != 'E' || line[3] != ' ') continue;
        size_t i = 4;
        while (i < line.size() && line[i] == ' ') ++i;
        size_t e = i;
        while (e < line.size() && !std::isspace((unsigned char)line[e])) ++e;
        if (e > i) out.insert(line.substr(i, e - i));
    }
    return out;
}

bool probeStreamCaps(FfmpegInfo& info, const std::atomic<bool>* cancel)
{
    info.streamCapsKnown = false;
    const ProcResult pr = runCapture({info.path, "-hide_banner", "-protocols"}, 15000, cancel);
    if (!pr.started || pr.timedOut || pr.cancelled || pr.exitCode != 0) return false;
    const ProcResult mx = runCapture({info.path, "-hide_banner", "-muxers"}, 15000, cancel);
    if (!mx.started || mx.timedOut || mx.cancelled || mx.exitCode != 0) return false;
    info.outputProtocols = parseOutputProtocols(pr.out);
    info.muxers = parseMuxers(mx.out);
    // VideoToolbox's constant bit rate mode is a macOS 13 option that older systems refuse at start, so a stream only asks for it where one
    // second of the same flags worked: the encode of a single small frame is the test.
    info.constantBitRate.clear();
    for (const std::string& e : info.encoders) {
        if (e.size() < 13 || e.compare(e.size() - 13, 13, "_videotoolbox") != 0) continue;
        if (e != "h264_videotoolbox") continue;   // (streams use H.264 over RTMP / WHIP; HEVC only goes to SRT and keeps the average)
        const ProcResult t = runCapture({info.path, "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=black:s=320x240:r=30,format=bgr0", "-frames:v", "1",
                                         "-c:v", e, "-b:v", "1500k", "-constant_bit_rate", "1", "-f", "null", "-"},
                                        15000, cancel);
        if (t.started && !t.timedOut && !t.cancelled && t.exitCode == 0) info.constantBitRate.insert(e);
    }
    info.streamCapsKnown = !info.outputProtocols.empty() && !info.muxers.empty();
    return info.streamCapsKnown;
}

bool probeFfmpeg(const std::string& path, FfmpegInfo& out, const std::atomic<bool>* cancel)
{
    const ProcResult ver = runCapture({path, "-version"}, 8000, cancel);
    if (!ver.started || ver.timedOut || ver.exitCode != 0) return false;
    // A user-chosen program that is not ffmpeg must not probe as OK.
    {
        size_t b = 0;
        while (b < ver.out.size() && std::isspace(static_cast<unsigned char>(ver.out[b]))) ++b;
        if (ver.out.compare(b, 14, "ffmpeg version") != 0) return false;
    }
    const ProcResult enc = runCapture({path, "-hide_banner", "-encoders"}, 15000, cancel);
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

void testHardwareEncoder(FfmpegInfo& info, const std::string& encoder, const std::atomic<bool>* cancel)
{
    if (!info.encoders.count(encoder)) {
        info.hw[encoder] = {HwState::Unusable, "not built into this ffmpeg"};
        return;
    }
    // The arguments a recording will pass (quality, pixel format, VAAPI device and filters ...), on a one-frame input: an encoder
    // that rejects them (an x86 VideoToolbox without -q:v, a speed word it does not know) is Unusable here, not in the middle of a take.
    // Returns whether the encoder works on `device`; `why` is the reason when not.  `stop` is set by a cancel.
    bool stop = false;
    auto attempt = [&](const std::string& device, std::string& why) {
        if (cancel && cancel->load()) {   // cancelled already: no process for this node (or any after it)
            stop = true;
            return false;
        }
        std::vector<std::string> argv = {info.path};
        for (std::string& a : buildProbeArgs(encoder, device)) argv.push_back(std::move(a));
        const ProcResult r = runCapture(argv, 10000, cancel);
        if (r.cancelled) {
            stop = true;
            return false;
        }
        if (!r.started) why = "could not run ffmpeg";
        else if (r.timedOut) why = "timed out";
        else if (r.exitCode != 0) {
            why = lastNonEmptyLine(r.err);
            if (why.empty()) why = "ffmpeg exited with status " + std::to_string(r.exitCode);
        } else {
            return true;
        }
        return false;
    };

    // VAAPI with no configured device: the first node found may not be the one with an encoder (an integrated and a discrete GPU), so
    // the others are tried in turn and the one that works is kept for the recording.  A configured device is tried alone.
    std::string firstWhy;
    if (encoder.size() >= 6 && encoder.compare(encoder.size() - 6, 6, "_vaapi") == 0 && !info.vaapiAlternatives.empty()) {
        const std::vector<std::string> order = vaapiTryOrder(info.vaapiDevice, info.vaapiAlternatives);
        bool first = true;
        const std::string good = firstWorkingNode(order, [&](const std::string& node) {
            std::string why;
            const bool ok = attempt(node, why);
            if (!ok && first) firstWhy = why;
            first = false;
            return ok && !stop;
        }, &stop);
        if (stop) return;   // not a verdict on the encoder
        if (!good.empty()) {
            info.vaapiNodes[encoder] = good;   // this encoder's own node: another VAAPI encoder may pass on a different one
            info.hw[encoder] = {HwState::Usable, std::string()};
        } else {
            info.hw[encoder] = {HwState::Unusable, firstWhy};
        }
        return;
    }
    std::string why;
    if (attempt(info.vaapiDevice, why)) {
        info.hw[encoder] = {HwState::Usable, std::string()};
        if (encoder.size() >= 6 && encoder.compare(encoder.size() - 6, 6, "_vaapi") == 0) info.vaapiNodes[encoder] = info.vaapiDevice;
    }
    else if (!stop) info.hw[encoder] = {HwState::Unusable, why};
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
