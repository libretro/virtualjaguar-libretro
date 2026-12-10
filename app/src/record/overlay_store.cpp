#include "record/overlay_store.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <system_error>

#include "config.h"
#include "record/overlay_vars.h"
#include "record/path_utf8.h"

namespace vj::rec {

namespace {

const char* const kPrefix = "overlay.";

std::string num(double v)
{
    std::ostringstream o;
    o.imbue(std::locale::classic());
    o.setf(std::ios::fixed);
    o.precision(3);
    o << v;
    return o.str();
}

bool parseNum(const std::string& s, double& out)
{
    std::istringstream in(s);
    in.imbue(std::locale::classic());
    double v = 0;
    if (!(in >> v) || !std::isfinite(v)) return false;
    char rest;
    if (in >> rest) return false;   // "5x" is not a number
    out = v;
    return true;
}

bool storableNamePiece(const std::string& n)
{
    for (unsigned char c : n)
        if (c < 0x20 || c == 0x7f) return false;
    return true;
}

std::string join(const std::vector<std::string>& v)
{
    std::string s;
    for (const std::string& x : v) s += (s.empty() ? "" : ",") + x;
    return s;
}

std::vector<std::string> splitCommas(const std::string& s)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

}  // namespace

std::string escapeOverlayText(const std::string& s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c == ' ' && (i == 0 || i + 1 == s.size())) o += "\\s";
        else o += c;
    }
    return o;
}

std::string unescapeOverlayText(const std::string& s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == '\\') { o += '\\'; ++i; continue; }
            if (n == 'n') { o += '\n'; ++i; continue; }
            if (n == 'r') { o += '\r'; ++i; continue; }
            if (n == 't') { o += '\t'; ++i; continue; }
            if (n == 's') { o += ' '; ++i; continue; }
        }
        o += s[i];
    }
    return o;
}

std::string colorToHex(uint32_t argb)
{
    char b[16];
    std::snprintf(b, sizeof b, "#%02X%02X%02X%02X", (argb >> 16) & 255u, (argb >> 8) & 255u, argb & 255u, argb >> 24);
    return b;
}

bool parseHexColor(const std::string& s, uint32_t& argb)
{
    if ((s.size() != 7 && s.size() != 9) || s[0] != '#') return false;
    uint32_t v = 0;
    for (size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = uint32_t(c - '0');
        else if (c >= 'a' && c <= 'f') d = uint32_t(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = uint32_t(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    argb = s.size() == 7 ? (0xFF000000u | v) : (((v & 255u) << 24) | (v >> 8));
    return true;
}

std::string overlaySetNameProblem(const std::string& n)
{
    if (n.empty()) return "The overlay set needs a name.";
    if (n.size() > kOverlayMaxNameBytes) return "The overlay set's name is too long (48 bytes at most).";
    if (n.front() == ' ' || n.back() == ' ') return "The overlay set's name cannot start or end with a space.";
    if (n.find('.') != std::string::npos) return "The overlay set's name cannot contain a dot.";
    if (n == "none") return "The overlay set's name cannot be \"none\": --record-overlay uses that word for no overlay.";
    if (n.find('=') != std::string::npos || !storableNamePiece(n)) return "The overlay set's name cannot contain '=' or control characters.";
    return std::string();
}

OverlayStore::OverlayStore(const std::string& file) : file_(file) { reload(); }

void OverlayStore::reload()
{
    sets_.clear();
    problems_.clear();
    refused_ = false;
    std::error_code ec;
    const auto size = std::filesystem::file_size(pathFromUtf8(file_), ec);
    if (!ec && size > kOverlayStoreMaxBytes) {
        problems_.push_back("recording-overlays.ini is bigger than 1 MiB, so it is not read and not changed.");
        refused_ = true;
        return;
    }
    vj::Config c;
    c.load(file_);
    // The sets: every "overlay.<set>.items" key.
    std::set<std::string> setNames;
    for (const auto& kv : c.withPrefix(kPrefix)) {
        const size_t dot = kv.first.find('.');
        if (dot == std::string::npos || dot == 0) continue;
        if (kv.first.compare(dot + 1, std::string::npos, "items") == 0) setNames.insert(kv.first.substr(0, dot));
    }
    for (const std::string& name : setNames) {
        if (sets_.size() >= kOverlayMaxSets) {
            problems_.push_back("More than 64 overlay sets: the rest are ignored.");
            break;
        }
        if (!overlaySetNameProblem(name).empty()) {
            problems_.push_back("An overlay set with an unusable name was skipped.");
            continue;
        }
        const std::string p = std::string(kPrefix) + name + ".";
        OverlaySet s;
        s.name = name;
        s.watchFile = unescapeOverlayText(c.get(p + "watch"));
        long count = 0;
        {
            double n = 0;
            if (parseNum(c.get(p + "items", "0"), n) && n >= 0 && n == std::floor(n) && n < 1e9) count = long(n);
            else problems_.push_back("Overlay set \"" + name + "\": the number of items was not valid; the set has no items.");
        }
        if (size_t(count) > kOverlayMaxItems) {
            problems_.push_back("Overlay set \"" + name + "\" lists more than 32 items: the rest are ignored.");
            count = long(kOverlayMaxItems);
        }
        const OverlayItem d;
        for (long i = 0; i < count; ++i) {
            const std::string q = p + "item." + std::to_string(i) + ".";
            OverlayItem it;
            it.name = unescapeOverlayText(c.get(q + "name"));
            if (!parseKind(c.get(q + "kind", "text"), it.kind)) {
                problems_.push_back("Overlay set \"" + name + "\": an unknown item type was reset to text.");
                it.kind = d.kind;
            }
            it.enabled = c.getBool(q + "enabled", true);
            if (!parseAnchor(c.get(q + "anchor", anchorKey(d.anchor)), it.anchor)) {
                problems_.push_back("Overlay set \"" + name + "\": an unknown anchor was reset.");
                it.anchor = d.anchor;
            }
            auto number = [&](const char* f, double def) {
                const std::string raw = c.get(q + f);
                if (raw.empty()) return def;
                double v;
                if (parseNum(raw, v)) return v;
                problems_.push_back("Overlay set \"" + name + "\": a number was not valid and was reset.");
                return def;
            };
            it.offsetX = number("x", d.offsetX);
            it.offsetY = number("y", d.offsetY);
            it.size = number("size", d.size);
            it.padding = number("padding", d.padding);
            it.opacity = number("opacity", d.opacity);
            it.text = c.has(q + "text") ? unescapeOverlayText(c.get(q + "text")) : d.text;
            it.stats = splitCommas(c.get(q + "stats"));
            it.image = unescapeOverlayText(c.get(q + "image"));
            it.font = unescapeOverlayText(c.get(q + "font"));
            auto colour = [&](const char* f, uint32_t def) {
                const std::string raw = c.get(q + f);
                uint32_t v;
                if (raw.empty()) return def;
                if (parseHexColor(raw, v)) return v;
                problems_.push_back("Overlay set \"" + name + "\": a colour was not valid and was reset.");
                return def;
            };
            it.color = colour("color", d.color);
            it.background = colour("background", d.background);
            s.items.push_back(std::move(it));
        }
        const std::string vp = p + "var.";
        std::map<std::string, std::string> byName;
        for (const auto& kv : c.withPrefix(vp)) byName[kv.first] = unescapeOverlayText(kv.second);
        for (const std::string& n : splitCommas(c.get(p + "varorder")))   // the order the editor lists them in; the rest follow by name
            if (byName.count(n) && s.values.size() < kOverlayMaxValues) {
                s.values.emplace_back(n, byName[n]);
                byName.erase(n);
            }
        for (const auto& kv : byName) {
            if (s.values.size() >= kOverlayMaxValues) break;
            s.values.emplace_back(kv.first, kv.second);
        }
        sets_.push_back(sanitizedSet(std::move(s)));
    }
}

std::vector<std::string> OverlayStore::names() const
{
    std::vector<std::string> n;
    for (const OverlaySet& s : sets_) n.push_back(s.name);
    std::sort(n.begin(), n.end());
    return n;
}

const OverlaySet* OverlayStore::find(const std::string& name) const
{
    for (const OverlaySet& s : sets_)
        if (s.name == name) return &s;
    return nullptr;
}

namespace {

void eraseSet(vj::Config& c, const std::string& name)
{
    const std::string p = std::string(kPrefix) + name + ".";
    for (const auto& kv : c.withPrefix(p)) c.erase(p + kv.first);
}

}  // namespace

bool OverlayStore::save(const OverlaySet& in, std::string& err)
{
    err.clear();
    err = overlaySetNameProblem(in.name);
    if (!err.empty()) return false;
    if (refused_) {   // reload() did not read the file (too big): writing the sets we know (none) over it would destroy it
        err = file_ + " is bigger than 1 MiB and was not read; it is left as it is. Make it smaller or move it away first.";
        return false;
    }
    const OverlaySet s = sanitizedSet(in);
    if (!find(s.name) && sets_.size() >= kOverlayMaxSets) {
        err = "There are already 64 overlay sets.";
        return false;
    }
    vj::Config c;
    c.load(file_);
    eraseSet(c, s.name);
    const std::string p = std::string(kPrefix) + s.name + ".";
    c.set(p + "items", std::to_string(s.items.size()));
    if (!s.watchFile.empty()) c.set(p + "watch", escapeOverlayText(s.watchFile));
    for (const auto& kv : s.values) c.set(p + "var." + kv.first, escapeOverlayText(kv.second));
    if (!s.values.empty()) {
        std::vector<std::string> order;
        for (const auto& kv : s.values) order.push_back(kv.first);
        c.set(p + "varorder", join(order));
    }
    for (size_t i = 0; i < s.items.size(); ++i) {
        const OverlayItem& it = s.items[i];
        const std::string q = p + "item." + std::to_string(i) + ".";
        c.set(q + "name", escapeOverlayText(it.name));
        c.set(q + "kind", kindKey(it.kind));
        c.set(q + "enabled", it.enabled ? "1" : "0");
        c.set(q + "anchor", anchorKey(it.anchor));
        c.set(q + "x", num(it.offsetX));
        c.set(q + "y", num(it.offsetY));
        c.set(q + "size", num(it.size));
        c.set(q + "padding", num(it.padding));
        c.set(q + "opacity", num(it.opacity));
        c.set(q + "text", escapeOverlayText(it.text));
        c.set(q + "stats", join(it.stats));
        c.set(q + "image", escapeOverlayText(it.image));
        c.set(q + "font", escapeOverlayText(it.font));
        c.set(q + "color", colorToHex(it.color));
        c.set(q + "background", colorToHex(it.background));
    }
    if (c.serializedBytes() > kOverlayStoreMaxBytes) {   // reload() would refuse a file this big and the sets would all vanish: write nothing
        err = "These overlay sets would make recording-overlays.ini bigger than 1 MiB, which is more than can be read back. Nothing was saved; make the set smaller or delete another set first.";
        return false;
    }
    if (!c.save()) {
        err = "Could not write " + file_ + ".";
        return false;
    }
    reload();
    return true;
}

bool OverlayStore::remove(const std::string& name)
{
    if (!find(name) || refused_) return false;
    vj::Config c;
    c.load(file_);
    eraseSet(c, name);
    if (!c.save()) return false;
    reload();
    return true;
}

std::string OverlayStore::duplicate(const std::string& name)
{
    const OverlaySet* src = find(name);
    if (!src) return "";
    OverlaySet copy = *src;
    std::string candidate = name + " copy";
    for (int n = 2; find(candidate); ++n) candidate = name + " copy " + std::to_string(n);
    copy.name = candidate;
    std::string err;
    return save(copy, err) ? candidate : std::string();
}

}  // namespace vj::rec
