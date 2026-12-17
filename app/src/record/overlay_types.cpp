#include "record/overlay_types.h"

#include <algorithm>
#include <cmath>
#include <set>

#include "record/overlay_vars.h"

namespace vj::rec {

namespace {

const char* const kAnchorKeys[] = {"top-left", "top", "top-right", "left", "center", "right", "bottom-left", "bottom", "bottom-right"};

double clampNum(double v, double lo, double hi, double def)
{
    if (!std::isfinite(v)) return def;
    return std::min(hi, std::max(lo, v));
}

std::string cleanPath(const std::string& p)
{
    std::string out;
    for (unsigned char c : p) {
        if (c < 0x20 || c == 0x7f) continue;
        out += char(c);
    }
    if (out.size() > kOverlayMaxPathBytes) out.resize(kOverlayMaxPathBytes);
    return validUtf8(out);
}

}  // namespace

const char* anchorKey(Anchor a) { return kAnchorKeys[size_t(a) < 9 ? size_t(a) : 6]; }

bool parseAnchor(const std::string& s, Anchor& out)
{
    for (size_t i = 0; i < 9; ++i)
        if (s == kAnchorKeys[i]) {
            out = Anchor(i);
            return true;
        }
    return false;
}

const char* kindKey(OverlayKind k) { return k == OverlayKind::Stats ? "stats" : k == OverlayKind::Image ? "image" : "text"; }

bool parseKind(const std::string& s, OverlayKind& out)
{
    if (s == "text") out = OverlayKind::Text;
    else if (s == "stats") out = OverlayKind::Stats;
    else if (s == "image") out = OverlayKind::Image;
    else return false;
    return true;
}

const std::vector<OverlayVarInfo>& overlayBuiltinVars()
{
    static const std::vector<OverlayVarInfo> v = {
        {"frame", "the recorded frame number, from 1"},
        {"time", "the time recorded so far, H:MM:SS (the game's time, not the clock's)"},
        {"time.ms", "the time recorded so far with milliseconds, H:MM:SS.mmm"},
        {"fps", "the app's measured frame rate"},
        {"speed", "how fast the game runs, in percent of real time"},
        {"dropped", "pictures the recording had to drop so far"},
        {"title", "the game's name"},
        {"crc", "the game's CRC-32"},
        {"date", "today's date, YYYY-MM-DD"},
        {"clock", "the time of day, HH:MM:SS"},
        {"debug.state", "running or halted (the debugger)"},
        {"debug.target", "the processor the debugger halted"},
        {"debug.pc", "that processor's program counter"},
    };
    return v;
}

bool isBuiltinVar(const std::string& name)
{
    for (const OverlayVarInfo& i : overlayBuiltinVars())
        if (name == i.name) return true;
    return false;
}

std::string statsTemplate(const std::vector<std::string>& names)
{
    std::string t;
    for (const std::string& n : names) {
        if (!t.empty()) t += '\n';
        t += n + ": ${" + n + "}";
    }
    return t;
}

OverlaySet sanitizedSet(OverlaySet s)
{
    s.name = cleanValue(s.name, kOverlayMaxNameBytes, false);
    s.watchFile = cleanPath(s.watchFile);
    if (s.items.size() > kOverlayMaxItems) s.items.resize(kOverlayMaxItems);
    const OverlayItem d;
    for (OverlayItem& it : s.items) {
        if (size_t(it.anchor) > 8) it.anchor = d.anchor;
        if (it.kind != OverlayKind::Text && it.kind != OverlayKind::Stats && it.kind != OverlayKind::Image) it.kind = d.kind;
        it.name = cleanValue(it.name, kOverlayMaxNameBytes, false);
        it.offsetX = clampNum(it.offsetX, -100, 100, d.offsetX);
        it.offsetY = clampNum(it.offsetY, -100, 100, d.offsetY);
        it.size = clampNum(it.size, 0.5, 100, d.size);
        it.padding = clampNum(it.padding, 0, 50, d.padding);
        it.opacity = clampNum(it.opacity, 0, 100, d.opacity);
        it.text = cleanValue(it.text, kOverlayMaxTemplateBytes, true);
        it.image = cleanPath(it.image);
        it.font = cleanPath(it.font);
        std::vector<std::string> st;
        for (const std::string& n : it.stats)
            if (isBuiltinVar(n) && std::find(st.begin(), st.end(), n) == st.end()) st.push_back(n);
        it.stats = st;
    }
    std::vector<std::pair<std::string, std::string>> vals;
    std::set<std::string> seen;
    for (const auto& kv : s.values) {
        if (vals.size() >= kOverlayMaxValues) break;
        if (!validVarName(kv.first) || isBuiltinVar(kv.first) || !seen.insert(kv.first).second) continue;
        vals.emplace_back(kv.first, cleanValue(kv.second, kOverlayMaxValueBytes, true));
    }
    s.values = vals;
    return s;
}

std::string overlaySmoothNote(const std::string& presetName)
{
    return "The preset \"" + presetName + "\" scales smoothly, but while an overlay is on the picture is enlarged in whole steps without smoothing, so the overlay is drawn at the final size.";
}

std::string overlayToastText(const std::vector<std::string>& notes)
{
    if (notes.empty()) return std::string();
    std::string first = notes.front();
    if (first.size() > 160) {   // (cut on a character boundary)
        size_t n = 157;
        while (n > 0 && (static_cast<unsigned char>(first[n]) & 0xC0) == 0x80) --n;
        first = first.substr(0, n) + "...";
    }
    std::string t = "Overlay: " + first;
    if (notes.size() > 1) t += " (and " + std::to_string(notes.size() - 1) + " more; see Settings > Recording > Overlays)";
    return t;
}

std::vector<std::string> overlayWarnings(const OverlaySet& s)
{
    std::vector<std::string> w;
    std::set<std::string> mine;
    for (const auto& kv : s.values) mine.insert(kv.first);
    for (const auto& kv : s.values)
        if (isBuiltinVar(kv.first)) w.push_back("The value \"" + kv.first + "\" is a built-in name; the built-in one is shown instead.");
    for (size_t i = 0; i < s.items.size(); ++i) {
        const OverlayItem& it = s.items[i];
        const std::string who = "Item " + std::to_string(i + 1) + (it.name.empty() ? "" : " (" + it.name + ")");
        if (it.kind == OverlayKind::Image) {
            if (it.image.empty()) w.push_back(who + ": no image file chosen.");
            continue;
        }
        const std::string text = it.kind == OverlayKind::Stats ? statsTemplate(it.stats) : it.text;
        if (it.kind == OverlayKind::Stats && it.stats.empty()) w.push_back(who + ": no values chosen.");
        for (const std::string& n : unknownVarNames(text, [&](const std::string& v) { return isBuiltinVar(v) || mine.count(v) != 0; }))
            w.push_back(who + ": \"${" + n + "}\" is not a built-in or set value" +
                        (s.watchFile.empty() ? ", so it shows as written." : ", so it shows as written until the watched file sets it."));
    }
    return w;
}

}  // namespace vj::rec
