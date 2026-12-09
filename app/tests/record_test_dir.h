// A scratch directory per call for the recording tests (#1261): the name carries the process id, a clock reading and a counter, so
// parallel ctest runs and a shared temp folder never meet, and every directory made is removed when the process exits normally.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace vj::rectest {

inline std::vector<std::filesystem::path>& madeDirs()
{
    static std::vector<std::filesystem::path> v;
    return v;
}

struct DirCleaner {
    DirCleaner() { (void)madeDirs(); }   // build the list first, so it is destroyed after this object
    ~DirCleaner()
    {
        for (const std::filesystem::path& d : madeDirs()) {
            std::error_code ec;
            std::filesystem::remove_all(d, ec);
        }
    }
};
inline DirCleaner g_dirCleaner;

// A new, empty directory "<temp>/<prefix>_<pid>_<clock>_<n>[_<leaf>]".
inline std::filesystem::path makeTestDir(const std::string& prefix, const std::string& leaf = std::string())
{
    static unsigned counter = 0;
#if defined(_WIN32)
    const long pid = long(_getpid());
#else
    const long pid = long(getpid());
#endif
    const long long clock = (long long)std::chrono::steady_clock::now().time_since_epoch().count();
    std::string name = prefix + "_" + std::to_string(pid) + "_" + std::to_string(clock) + "_" + std::to_string(counter++);
    if (!leaf.empty()) name += "_" + leaf;
    std::filesystem::path d = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(d, ec);
    std::filesystem::create_directories(d);
    madeDirs().push_back(d);
    return d;
}

}  // namespace vj::rectest
