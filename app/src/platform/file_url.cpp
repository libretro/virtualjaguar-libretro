#include "platform/file_url.h"

namespace vj::platform {

std::string folderFileUrl(const std::string& dir, bool windows)
{
    std::string path = dir;
    if (windows)
        for (char& c : path)
            if (c == '\\') c = '/';
    static const char* const kHex = "0123456789ABCDEF";
    std::string out = windows ? "file:///" : "file://";
    for (size_t i = 0; i < path.size(); ++i) {
        const unsigned char c = (unsigned char)path[i];
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                           c == '~' || c == '/' || (windows && c == ':' && i == 1);
        if (plain) {
            out += (char)c;
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 15];
        }
    }
    return out;
}

}  // namespace vj::platform
