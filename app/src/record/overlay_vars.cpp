#include "record/overlay_vars.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <system_error>

#include "record/path_utf8.h"

namespace vj::rec {

namespace {

bool nameChar(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// The length of the UTF-8 sequence starting at s[i], or 0 when it is not well formed (overlong forms, surrogates and > U+10FFFF included).
size_t utf8Len(const std::string& s, size_t i)
{
    const unsigned char c = (unsigned char)s[i];
    auto cont = [&](size_t k) { return i + k < s.size() && ((unsigned char)s[i + k] & 0xC0) == 0x80; };
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) return cont(1) ? 2 : 0;
    if (c >= 0xE0 && c <= 0xEF) {
        if (!cont(1) || !cont(2)) return 0;
        const unsigned char c1 = (unsigned char)s[i + 1];
        if (c == 0xE0 && c1 < 0xA0) return 0;
        if (c == 0xED && c1 >= 0xA0) return 0;   // surrogates
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (!cont(1) || !cont(2) || !cont(3)) return 0;
        const unsigned char c1 = (unsigned char)s[i + 1];
        if (c == 0xF0 && c1 < 0x90) return 0;
        if (c == 0xF4 && c1 >= 0x90) return 0;
        return 4;
    }
    return 0;
}

void appendCapped(std::string& out, const std::string& piece, size_t cap)
{
    if (out.size() >= cap) return;
    size_t room = cap - out.size();
    if (piece.size() <= room) {
        out += piece;
        return;
    }
    size_t cut = room;
    while (cut > 0 && ((unsigned char)piece[cut] & 0xC0) == 0x80) --cut;   // never split a character
    out.append(piece, 0, cut);
}

}  // namespace

bool validVarName(const std::string& n)
{
    if (n.empty() || n.size() > kOverlayMaxNameBytes) return false;
    for (unsigned char c : n)
        if (!nameChar(c)) return false;
    return true;
}

std::string validUtf8(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t n = utf8Len(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            ++i;
        } else {
            out.append(s, i, n);
            i += n;
        }
    }
    return out;
}

std::string cleanValue(const std::string& v, size_t maxBytes, bool keepNewline)
{
    std::string t = validUtf8(v);
    for (char& c : t) {
        const unsigned char u = (unsigned char)c;
        if ((u < 0x20 && !(keepNewline && u == '\n')) || u == 0x7f) c = ' ';
    }
    std::string out;
    appendCapped(out, t, maxBytes);
    return out;
}

std::string substituteVars(const std::string& text, const VarLookup& lookup, std::vector<std::string>* unknown)
{
    std::string out;
    const size_t cap = kOverlayMaxTextBytes;
    for (size_t i = 0; i < text.size() && out.size() < cap;) {
        const char c = text[i];
        if (c != '$') {
            // copy the run up to the next $ in one go
            size_t j = text.find('$', i);
            if (j == std::string::npos) j = text.size();
            appendCapped(out, text.substr(i, j - i), cap);
            i = j;
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '$') {
            out += '$';
            i += 2;
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '{') {
            size_t j = i + 2;
            while (j < text.size() && j - (i + 2) <= kOverlayMaxNameBytes && nameChar((unsigned char)text[j])) ++j;
            if (j < text.size() && text[j] == '}' && j > i + 2 && j - (i + 2) <= kOverlayMaxNameBytes) {
                const std::string name = text.substr(i + 2, j - (i + 2));
                std::string value;
                if (lookup && lookup(name, value)) {
                    appendCapped(out, value, cap);
                } else {
                    appendCapped(out, text.substr(i, j + 1 - i), cap);
                    if (unknown && std::find(unknown->begin(), unknown->end(), name) == unknown->end()) unknown->push_back(name);
                }
                i = j + 1;
                continue;
            }
        }
        out += '$';
        ++i;
    }
    return out;
}

std::vector<std::string> unknownVarNames(const std::string& text, const std::function<bool(const std::string&)>& known)
{
    std::vector<std::string> unknown;
    substituteVars(text, [&](const std::string& n, std::string& v) {
        v.clear();
        return known && known(n);
    }, &unknown);
    return unknown;
}

std::map<std::string, std::string> parseValueFile(const std::string& text, bool acceptPartial)
{
    std::map<std::string, std::string> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        const bool complete = nl != std::string::npos;
        if (!complete && !acceptPartial) break;
        std::string line = text.substr(pos, complete ? nl - pos : std::string::npos);
        pos = complete ? nl + 1 : text.size();
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos || line[a] == '#') continue;
        const size_t eq = line.find('=', a);
        if (eq == std::string::npos) continue;
        std::string key = line.substr(a, eq - a);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        if (!validVarName(key)) continue;
        std::string raw = line.substr(eq + 1);
        const size_t b = raw.find_first_not_of(" \t");
        raw = b == std::string::npos ? std::string() : raw.substr(b);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();
        std::string value;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == 'n') {
                value += '\n';
                ++i;
            } else if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') {
                value += '\\';
                ++i;
            } else {
                value += raw[i];
            }
        }
        if (out.size() >= kWatchMaxEntries && !out.count(key)) continue;
        out[key] = cleanValue(value, kOverlayMaxValueBytes, true);
    }
    return out;
}

// ---- OverlayValues -------------------------------------------------------------------------------------------------------------------

void OverlayValues::setApp(const std::string& name, const std::string& value)
{
    if (!validVarName(name)) return;
    std::lock_guard<std::mutex> lk(m_);
    app_[name] = cleanValue(value, kOverlayMaxValueBytes, false);
}

void OverlayValues::setStatics(const std::vector<std::pair<std::string, std::string>>& v)
{
    std::map<std::string, std::string> m;
    for (const auto& kv : v)
        if (validVarName(kv.first) && m.size() < kOverlayMaxValues) m[kv.first] = cleanValue(kv.second, kOverlayMaxValueBytes, true);
    std::lock_guard<std::mutex> lk(m_);
    statics_ = std::move(m);
}

void OverlayValues::setExternal(std::map<std::string, std::string> v)
{
    std::lock_guard<std::mutex> lk(m_);
    external_ = std::move(v);
}

bool OverlayValues::lookup(const std::string& name, std::string& out) const
{
    std::lock_guard<std::mutex> lk(m_);
    for (const std::map<std::string, std::string>* m : {&app_, &external_, &statics_}) {
        auto it = m->find(name);
        if (it != m->end()) {
            out = it->second;
            return true;
        }
    }
    return false;
}

bool OverlayValues::known(const std::string& name) const
{
    std::string ignored;
    return lookup(name, ignored);
}

// ---- ValueWatcher --------------------------------------------------------------------------------------------------------------------

ValueWatcher::ValueWatcher(std::string path, std::shared_ptr<OverlayValues> out, int intervalMs)
    : path_(std::move(path)), out_(std::move(out)), intervalMs_(std::max(10, intervalMs))
{
}

ValueWatcher::~ValueWatcher() { stop(); }

void ValueWatcher::start()
{
    if (th_.joinable() || path_.empty()) return;
    stop_.store(false);
    th_ = std::thread([this] { run(); });
}

void ValueWatcher::stop()
{
    {
        std::lock_guard<std::mutex> lk(wm_);
        stop_.store(true);
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
}

void ValueWatcher::run()
{
    while (!stop_.load()) {
        pollOnce();
        std::unique_lock<std::mutex> lk(wm_);
        cv_.wait_for(lk, std::chrono::milliseconds(intervalMs_), [&] { return stop_.load(); });
    }
}

std::string ValueWatcher::status() const
{
    std::lock_guard<std::mutex> lk(sm_);
    return status_;
}

void ValueWatcher::pollOnce()
{
    namespace fs = std::filesystem;
    auto setStatus = [&](const std::string& s) {
        std::lock_guard<std::mutex> lk(sm_);
        status_ = s;
    };
    if (path_.empty() || !out_) return;
    const fs::path p = pathFromUtf8(path_);
    std::error_code ec;
    const fs::file_status st = fs::status(p, ec);   // follows a link: a link to the file is the file
    if (ec || !fs::is_regular_file(st)) {
        // Nothing there (yet, or any more): the values go after the hold, so a writer that replaces the file the slow way is not seen as a gap.
        haveLast_ = false;
        if (++emptyPolls_ > kHoldPolls) out_->setExternal({});
        setStatus(ec || !fs::exists(st) ? "The file does not exist" : "That is not a file");
        return;
    }
    const uintmax_t size = fs::file_size(p, ec);
    const fs::file_time_type mt = ec ? fs::file_time_type() : fs::last_write_time(p, ec);
    if (ec) return;
    if (size > kWatchMaxBytes) {
        setStatus("The file is bigger than 64 KiB, so it is ignored");
        return;   // the values stay as they were
    }
    std::string text;
    {
        std::ifstream f(p, std::ios::binary);
        if (!f) {
            setStatus("The file cannot be read");
            return;
        }
        text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (text.size() > kWatchMaxBytes) {   // grew while it was read
            setStatus("The file is bigger than 64 KiB, so it is ignored");
            return;
        }
    }
    // A writer that rewrites the file in place can be caught in the middle: when the size or time moved while it was read, try again next time.
    std::error_code ec2;
    const uintmax_t size2 = fs::file_size(p, ec2);
    const fs::file_time_type mt2 = ec2 ? fs::file_time_type() : fs::last_write_time(p, ec2);
    if (ec2 || size2 != size || mt2 != mt || text.size() != size) return;
    if (text.empty()) {   // being rewritten, or really empty
        if (++emptyPolls_ > kHoldPolls) out_->setExternal({});
        haveLast_ = false;
        setStatus("");
        return;
    }
    const unsigned char c0 = static_cast<unsigned char>(text[0]), c1 = text.size() > 1 ? static_cast<unsigned char>(text[1]) : 1;
    if ((c0 == 0xFF && c1 == 0xFE) || (c0 == 0xFE && c1 == 0xFF) || c0 == 0 || c1 == 0) {   // UTF-16 text: every other byte is a NUL
        setStatus("The file looks like UTF-16 text; save it as UTF-8");
        return;   // the values stay as they were
    }
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);   // a UTF-8 byte order mark (Notepad writes one) is not part of the first name
    emptyPolls_ = 0;
    const bool stable = haveLast_ && text == lastText_;
    lastText_ = text;
    haveLast_ = true;
    out_->setExternal(parseValueFile(text, stable));
    setStatus("");
}

}  // namespace vj::rec
