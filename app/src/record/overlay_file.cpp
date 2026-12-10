#include "record/overlay_file.h"

#include <filesystem>
#include <fstream>

#include "record/path_utf8.h"

namespace vj::rec {

bool readRegularFile(const std::string& utf8Path, size_t maxBytes, const char* what, std::vector<unsigned char>& out, std::string& err)
{
    out.clear();
    err.clear();
    const std::string w = what;
    std::error_code ec;
    const std::filesystem::path p = pathFromUtf8(utf8Path);
    const std::filesystem::file_status st = std::filesystem::status(p, ec);   // follows links: a link to a FIFO is a FIFO
    if (ec || !std::filesystem::exists(st)) {
        err = "The " + w + " file cannot be opened.";
        return false;
    }
    if (!std::filesystem::is_regular_file(st)) {
        err = "The " + w + " path is not a regular file (a folder, pipe or device cannot be used).";
        return false;
    }
    const std::uintmax_t size = std::filesystem::file_size(p, ec);
    const char* big = w == "font" ? "That font file is bigger than " : "The image file is bigger than ";
    auto tooBig = [&]() {
        const size_t mib = maxBytes >> 20;
        err = std::string(big) + std::to_string(mib) + " MiB.";
    };
    if (!ec && size > maxBytes) {
        tooBig();
        return false;
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        err = "The " + w + " file cannot be opened.";
        return false;
    }
    char buf[1 << 14];
    while (f.read(buf, sizeof buf) || f.gcount() > 0) {
        out.insert(out.end(), buf, buf + f.gcount());
        if (out.size() > maxBytes) {
            out.clear();
            tooBig();
            return false;
        }
    }
    return true;
}

}  // namespace vj::rec
