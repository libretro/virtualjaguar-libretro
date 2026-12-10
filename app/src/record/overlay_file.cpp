#include "record/overlay_file.h"

#include <algorithm>
#include <cerrno>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "record/path_utf8.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vj::rec {

#ifdef _WIN32

FileRead readRegularFileEx(const std::string& utf8Path, size_t maxBytes, std::vector<unsigned char>& out, FileStamp* stampOut, bool* changed)
{
    out.clear();
    if (changed) *changed = false;
    const std::wstring w = pathFromUtf8(utf8Path).wstring();
    const DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return FileRead::Missing;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) return FileRead::NotRegular;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return FileRead::Unreadable;
    struct Closer {
        HANDLE h;
        ~Closer() { CloseHandle(h); }
    } closer{h};
    if (GetFileType(h) != FILE_TYPE_DISK) return FileRead::NotRegular;   // a pipe, a console or a device
    auto stamp = [&](FileStamp& s) {
        BY_HANDLE_FILE_INFORMATION bi;
        if (!GetFileInformationByHandle(h, &bi)) return false;
        s.size = (uint64_t(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
        s.mtime = int64_t((uint64_t(bi.ftLastWriteTime.dwHighDateTime) << 32) | bi.ftLastWriteTime.dwLowDateTime);
        return true;
    };
    FileStamp before, after;
    if (!stamp(before)) return FileRead::Unreadable;
    if (before.size > maxBytes) return FileRead::TooBig;
    unsigned char buf[1 << 14];
    for (;;) {
        const size_t want = std::min<size_t>(sizeof buf, maxBytes + 1 - out.size());
        DWORD got = 0;
        if (!ReadFile(h, buf, DWORD(want), &got, nullptr)) return FileRead::Unreadable;
        if (got == 0) break;
        out.insert(out.end(), buf, buf + got);
        if (out.size() > maxBytes) {
            out.clear();
            return FileRead::TooBig;
        }
    }
    if (!stamp(after)) after = before;
    if (stampOut) *stampOut = after;
    if (changed) *changed = !(before == after);
    return FileRead::Ok;
}

#else

FileRead readRegularFileEx(const std::string& utf8Path, size_t maxBytes, std::vector<unsigned char>& out, FileStamp* stampOut, bool* changed)
{
    out.clear();
    if (changed) *changed = false;
    int fd;
    do fd = ::open(utf8Path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return (errno == ENOENT || errno == ENOTDIR) ? FileRead::Missing : FileRead::Unreadable;
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    auto stamp = [&](FileStamp& s, bool& regular) {
        struct stat st;
        if (::fstat(fd, &st) != 0) return false;
        regular = S_ISREG(st.st_mode);
        s.size = uint64_t(st.st_size);
#ifdef __APPLE__
        s.mtime = int64_t(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
        s.mtime = int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
        return true;
    };
    FileStamp before, after;
    bool regular = false;
    if (!stamp(before, regular)) return FileRead::Unreadable;
    if (!regular) return FileRead::NotRegular;   // a pipe, a device, a folder: judged on the handle, not on the name
    if (before.size > maxBytes) return FileRead::TooBig;
    unsigned char buf[1 << 14];
    for (;;) {
        const size_t want = std::min<size_t>(sizeof buf, maxBytes + 1 - out.size());
        const ssize_t got = ::read(fd, buf, want);
        if (got < 0) {
            if (errno == EINTR) continue;
            out.clear();
            return FileRead::Unreadable;
        }
        if (got == 0) break;
        out.insert(out.end(), buf, buf + got);
        if (out.size() > maxBytes) {
            out.clear();
            return FileRead::TooBig;
        }
    }
    bool r2 = false;
    if (!stamp(after, r2)) after = before;
    if (stampOut) *stampOut = after;
    if (changed) *changed = !(before == after);
    return FileRead::Ok;
}

#endif

bool readRegularFile(const std::string& utf8Path, size_t maxBytes, const char* what, std::vector<unsigned char>& out, std::string& err)
{
    err.clear();
    const std::string w = what;
    switch (readRegularFileEx(utf8Path, maxBytes, out)) {
    case FileRead::Ok: return true;
    case FileRead::NotRegular: err = "The " + w + " path is not a regular file (a folder, pipe or device cannot be used)."; return false;
    case FileRead::TooBig:
        err = std::string(w == "font" ? "That font file is bigger than " : "The image file is bigger than ") + std::to_string(maxBytes >> 20) + " MiB.";
        return false;
    case FileRead::Missing:
    case FileRead::Unreadable: break;
    }
    err = "The " + w + " file cannot be opened.";
    return false;
}

}  // namespace vj::rec
