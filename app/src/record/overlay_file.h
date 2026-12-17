// Reading the files an overlay names (#1272): a regular file only, and never more than a stated number of bytes.  The file is opened ONCE and
// every check is made on that open handle (a path checked and then opened again can be swapped for a named pipe in between, and opening a
// pipe with no writer blocks for ever); on POSIX it is opened non-blocking, so even a pipe swapped in at the last moment returns at once and
// is then refused.  At most limit + 1 bytes are read, so a file that grows or an endless one is cut.  Used for images, fonts and the watched
// file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vj::rec {

enum class FileRead { Ok, Missing, NotRegular, TooBig, Unreadable };

// What the handle said about the file, before and after the read: a writer that rewrites it in place moves one of these.
struct FileStamp {
    uint64_t size = 0;
    int64_t mtime = 0;   // nanoseconds on POSIX, 100 ns ticks on Windows
    bool operator==(const FileStamp& o) const { return size == o.size && mtime == o.mtime; }
};

// `stamp` (optional) receives the stamp from after the read; `changedWhileRead` (optional) is true when it differs from the one before.
FileRead readRegularFileEx(const std::string& utf8Path, size_t maxBytes, std::vector<unsigned char>& out, FileStamp* stamp = nullptr, bool* changedWhileRead = nullptr);

// `what` is "image" or "font" (for the message).  false + a plain sentence in `err`.
bool readRegularFile(const std::string& utf8Path, size_t maxBytes, const char* what, std::vector<unsigned char>& out, std::string& err);

}  // namespace vj::rec
