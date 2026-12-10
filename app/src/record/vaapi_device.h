// Which VAAPI render node the encoder opens (#1277).  A machine with two GPUs (an integrated and a discrete one) has
// /dev/dri/renderD128 and renderD129; the first is not always the one with an encoder, nor the one the user can open.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace vj::rec {

// The render nodes among a directory's entry names ("renderD128", "renderD129" ...), ordered by their number.  "card0",
// "controlD64" and the like are not render nodes.
std::vector<std::string> renderNodeNames(const std::vector<std::string>& entries);

// The first render node (as "<dir>/<name>", `dir` without a trailing slash) that `usable` accepts; "" when none does.
std::string pickRenderNode(const std::vector<std::string>& entries, const std::string& dir,
                           const std::function<bool(const std::string& path)>& usable);

// Lists /dev/dri and picks the first node this user can open for reading and writing.  "" on Windows, with no /dev/dri, or when
// no node can be opened.
std::string detectRenderNode();

// Every render node this user can open for reading and writing, by number.  Empty on Windows or with no /dev/dri.
std::vector<std::string> usableRenderNodes();

// The device to hand to ffmpeg: `configured` (Settings > Recording, blanks around it ignored) when it is not empty, else the detected
// one, else kDefaultVaapiDevice.
std::string vaapiDeviceFor(const std::string& configured);

struct FfmpegInfo;
// Sets info.vaapiDevice from the setting and, when the setting is empty, info.vaapiAlternatives to every node found: the hardware
// test then tries them in turn (testHardwareEncoder) and keeps the one that works.  A configured device is never second-guessed.
void chooseVaapiDevice(FfmpegInfo& info, const std::string& configured);

// The nodes to try for a VAAPI hardware test, in order: `current` (the node a recording would use) first, then the other
// `candidates` in their order, no node twice.
inline std::vector<std::string> vaapiTryOrder(const std::string& current, const std::vector<std::string>& candidates)
{
    std::vector<std::string> out;
    if (!current.empty()) out.push_back(current);
    for (const std::string& c : candidates) {
        bool seen = false;
        for (const std::string& o : out) seen = seen || o == c;
        if (!seen) out.push_back(c);
    }
    return out;
}

// The first node of `order` that `works` accepts, "" when none does (or there is none).  `works` is called once per node, in order,
// and not after one has been accepted.
// `stop` (optional) is read after each call: once it is true the loop ends at once, with no more nodes asked (a cancelled test).
inline std::string firstWorkingNode(const std::vector<std::string>& order, const std::function<bool(const std::string&)>& works,
                                    const bool* stop = nullptr)
{
    for (const std::string& n : order) {
        if (stop && *stop) return {};
        if (works(n)) return n;
        if (stop && *stop) return {};
    }
    return {};
}

}  // namespace vj::rec
