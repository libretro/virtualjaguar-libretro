// UTF-8 strings and std::filesystem (#1261).  The app keeps every path as UTF-8; a narrow std::filesystem::path built from one
// is read in the ANSI code page on Windows ("C:\Users\Müller" breaks), so every path made from a string goes through here.
#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace vj::rec {

inline std::filesystem::path pathFromUtf8(const std::string& s) { return std::filesystem::u8path(s); }

inline std::string pathToUtf8(const std::filesystem::path& p)
{
    const auto s = p.u8string();   // std::string in C++17, std::u8string from C++20
    return std::string(s.begin(), s.end());
}

// A path as an ffmpeg command-line operand: absolute, so a name that starts with '-' is not an option and one with a ':' in its
// first part ("clip:1.mp4") is not a protocol.  Drive letters and UNC names are absolute already.  Unchanged if the working
// directory cannot be read.
inline std::string absoluteOperand(const std::string& s)
{
    std::error_code ec;
    const std::filesystem::path a = std::filesystem::absolute(pathFromUtf8(s), ec);
    return ec ? s : pathToUtf8(a);
}

}  // namespace vj::rec
