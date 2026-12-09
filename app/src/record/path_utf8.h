// UTF-8 strings and std::filesystem (#1261).  The app keeps every path as UTF-8; a narrow std::filesystem::path built from one
// is read in the ANSI code page on Windows ("C:\Users\Müller" breaks), so every path made from a string goes through here.
#pragma once

#include <filesystem>
#include <string>

namespace vj::rec {

inline std::filesystem::path pathFromUtf8(const std::string& s) { return std::filesystem::u8path(s); }

inline std::string pathToUtf8(const std::filesystem::path& p)
{
    const auto s = p.u8string();   // std::string in C++17, std::u8string from C++20
    return std::string(s.begin(), s.end());
}

}  // namespace vj::rec
