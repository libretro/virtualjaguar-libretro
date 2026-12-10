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

// The device to hand to ffmpeg: `configured` (Settings > Recording) when it is not empty, else the detected one, else
// kDefaultVaapiDevice.
std::string vaapiDeviceFor(const std::string& configured);

}  // namespace vj::rec
