// Reading the files an overlay names (#1272): a regular file only, and never more than a stated number of bytes.  A named pipe, a device or a
// directory is refused BEFORE it is opened (opening a FIFO with no writer blocks for ever), and a file that grows while it is read is cut at
// the limit.  Used for images and fonts.
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace vj::rec {

// `what` is "image" or "font" (for the message).  false + a plain sentence in `err`.
bool readRegularFile(const std::string& utf8Path, size_t maxBytes, const char* what, std::vector<unsigned char>& out, std::string& err);

}  // namespace vj::rec
