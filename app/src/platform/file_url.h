// The file: URL for a folder, for SDL_OpenURL (no SDL here, so a test can build it).
#pragma once

#include <string>

namespace vj::platform {

// "file:///home/me/My Clips" -> "file:///home/me/My%20Clips".  Every byte that is not an unreserved URL character, "/" or the ":" of a
// Windows drive is percent-encoded (UTF-8 bytes as they are), so "#", "%", "?" and spaces stay part of the path.  `windows`: backslashes
// become slashes and the URL is "file:///C:/...".  A plain absolute path with no special characters comes out as "file://" + the path.
// A relative path has no meaning in a URL: the caller makes it absolute first.
std::string folderFileUrl(const std::string& dir, bool windows);

}  // namespace vj::platform
