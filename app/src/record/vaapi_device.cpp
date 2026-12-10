#include "record/vaapi_device.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/ffmpeg_probe.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace vj::rec {

namespace {

// "renderD" followed by digits only; the number, or -1.
long renderNumber(const std::string& name)
{
    static const std::string kPrefix = "renderD";
    if (name.size() <= kPrefix.size() || name.compare(0, kPrefix.size(), kPrefix) != 0) return -1;
    const std::string digits = name.substr(kPrefix.size());
    if (digits.size() > 6 || digits.find_first_not_of("0123456789") != std::string::npos) return -1;
    return std::strtol(digits.c_str(), nullptr, 10);
}

}  // namespace

std::vector<std::string> renderNodeNames(const std::vector<std::string>& entries)
{
    std::vector<std::pair<long, std::string>> nodes;
    for (const std::string& e : entries) {
        const long n = renderNumber(e);
        if (n >= 0) nodes.emplace_back(n, e);
    }
    std::sort(nodes.begin(), nodes.end());
    std::vector<std::string> out;
    for (auto& n : nodes) out.push_back(std::move(n.second));
    return out;
}

std::string pickRenderNode(const std::vector<std::string>& entries, const std::string& dir,
                           const std::function<bool(const std::string& path)>& usable)
{
    for (const std::string& name : renderNodeNames(entries)) {
        const std::string path = dir + "/" + name;
        if (!usable || usable(path)) return path;
    }
    return {};
}

std::vector<std::string> usableRenderNodes()
{
#if defined(_WIN32)
    return {};
#else
    const std::string dir = "/dev/dri";
    std::vector<std::string> entries, out;
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec)) entries.push_back(it->path().filename().string());
    for (const std::string& name : renderNodeNames(entries)) {
        const std::string path = dir + "/" + name;
        if (::access(path.c_str(), R_OK | W_OK) == 0) out.push_back(path);
    }
    return out;
#endif
}

std::string detectRenderNode()
{
    const std::vector<std::string> all = usableRenderNodes();
    return all.empty() ? std::string() : all.front();
}

namespace {
std::string trimmed(const std::string& s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}
}  // namespace

std::string vaapiDeviceFor(const std::string& configured)
{
    const std::string c = trimmed(configured);
    if (!c.empty()) return c;
    const std::string found = detectRenderNode();
    return found.empty() ? std::string(kDefaultVaapiDevice) : found;
}

void chooseVaapiDevice(FfmpegInfo& info, const std::string& configured)
{
    const std::string key = trimmed(configured);
    if (info.vaapiKeyKnown && info.vaapiKey != key) {   // the device setting changed: what was learned under the old one no longer holds
        for (auto it = info.hw.begin(); it != info.hw.end();) {
            const std::string& e = it->first;
            if (e.size() >= 6 && e.compare(e.size() - 6, 6, "_vaapi") == 0) it = info.hw.erase(it);
            else ++it;
        }
        info.vaapiNodes.clear();
    }
    info.vaapiKey = key;
    info.vaapiKeyKnown = true;
    info.vaapiAlternatives.clear();
    if (!key.empty()) {
        info.vaapiDevice = key;
        return;
    }
    info.vaapiAlternatives = usableRenderNodes();
    info.vaapiDevice = info.vaapiAlternatives.empty() ? std::string(kDefaultVaapiDevice) : info.vaapiAlternatives.front();
}

}  // namespace vj::rec
