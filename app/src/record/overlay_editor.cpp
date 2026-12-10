#include "record/overlay_editor.h"

#include <algorithm>
#include <set>

#include "record/overlay_engine.h"
#include "record/overlay_store.h"

namespace vj::rec {

void OverlayEditor::begin(const OverlaySet& s, bool isNewSet)
{
    open = true;
    isNew = isNewSet;
    original = isNewSet ? std::string() : s.name;
    set = s;
    selected = set.items.empty() ? -1 : 0;
    errors.clear();
    ++rev;
}

void OverlayEditor::close()
{
    *this = OverlayEditor();
}

int OverlayEditor::addItem(OverlayKind kind)
{
    if (set.items.size() >= kOverlayMaxItems) return -1;
    OverlayItem it;
    it.kind = kind;
    const char* nm = kind == OverlayKind::Text ? "Text" : kind == OverlayKind::Stats ? "Stats" : "Image";
    int n = 1;
    for (const OverlayItem& o : set.items)
        if (o.kind == kind) ++n;
    it.name = std::string(nm) + " " + std::to_string(n);
    if (kind == OverlayKind::Stats) it.stats = {"fps", "speed", "dropped"};
    if (kind == OverlayKind::Text) it.text = "${title}";
    if (kind == OverlayKind::Image) it.background = 0;
    set.items.push_back(it);
    selected = int(set.items.size()) - 1;
    ++rev;
    return selected;
}

bool OverlayEditor::removeItem(int i)
{
    if (i < 0 || size_t(i) >= set.items.size()) return false;
    set.items.erase(set.items.begin() + i);
    selected = set.items.empty() ? -1 : std::min(i, int(set.items.size()) - 1);
    ++rev;
    return true;
}

bool OverlayEditor::moveItem(int i, int delta)
{
    const int j = i + delta;
    if (i < 0 || j < 0 || size_t(i) >= set.items.size() || size_t(j) >= set.items.size() || delta == 0) return false;
    std::swap(set.items[size_t(i)], set.items[size_t(j)]);
    if (selected == i) selected = j;
    else if (selected == j) selected = i;
    ++rev;
    return true;
}

int OverlayEditor::duplicateItem(int i)
{
    if (i < 0 || size_t(i) >= set.items.size() || set.items.size() >= kOverlayMaxItems) return -1;
    OverlayItem c = set.items[size_t(i)];
    c.name += " copy";
    set.items.insert(set.items.begin() + i + 1, c);
    selected = i + 1;
    ++rev;
    return selected;
}

bool OverlayEditor::setValue(const std::string& name, const std::string& value)
{
    if (!validVarName(name) || isBuiltinVar(name)) return false;
    for (auto& kv : set.values)
        if (kv.first == name) {
            kv.second = value;
            ++rev;
            return true;
        }
    if (set.values.size() >= kOverlayMaxValues) return false;
    set.values.emplace_back(name, value);
    ++rev;
    return true;
}

bool OverlayEditor::removeValue(size_t i)
{
    if (i >= set.values.size()) return false;
    set.values.erase(set.values.begin() + long(i));
    ++rev;
    return true;
}

bool OverlayEditor::toggleStat(int item, const std::string& name)
{
    if (item < 0 || size_t(item) >= set.items.size() || !isBuiltinVar(name)) return false;
    std::vector<std::string>& v = set.items[size_t(item)].stats;
    auto it = std::find(v.begin(), v.end(), name);
    if (it != v.end()) v.erase(it);
    else v.push_back(name);
    ++rev;
    return true;
}

std::vector<std::string> OverlayEditor::problems() const
{
    std::vector<std::string> p;
    const std::string n = overlaySetNameProblem(set.name);
    if (!n.empty()) p.push_back(n);
    for (const std::string& w : overlayWarnings(set)) p.push_back(w);
    return p;
}

std::vector<std::string> OverlayEditor::saveBlockers() const
{
    std::vector<std::string> b;
    std::set<std::string> seen, reported;
    for (const auto& kv : set.values) {
        if (!validVarName(kv.first) || isBuiltinVar(kv.first)) {
            if (reported.insert("bad:" + kv.first).second) b.push_back("The value name \"" + kv.first + "\" cannot be used (letters, digits, _ . - only, and not a built-in name).");
        } else if (!seen.insert(kv.first).second && reported.insert(kv.first).second) {
            b.push_back("Two values are named \"" + kv.first + "\". Rename or remove one.");
        }
    }
    return b;
}

Bitmap renderOverlayPreview(const OverlaySet& s, unsigned scale, std::vector<std::string>& notes)
{
    const unsigned W = 326, H = 240, k = std::max(1u, std::min(scale, 4u));
    std::vector<uint32_t> base(size_t(W) * k * H * k);
    for (unsigned y = 0; y < H * k; ++y)
        for (unsigned x = 0; x < W * k; ++x) {
            const unsigned gx = x / k, gy = y / k;
            const bool check = ((gx / 16) + (gy / 16)) & 1u;
            const uint32_t r = 40 + gx * 120 / W, g = 50 + gy * 100 / H, b = check ? 110u : 80u;
            base[size_t(y) * W * k + x] = (r << 16) | (g << 8) | b;
        }
    EngineConfig cfg;
    cfg.set = s;
    cfg.scaleRule = [](unsigned, unsigned) { return 1u; };   // the picture is already at the preview's size
    cfg.clock = [] { return std::time_t(1700000000); };
    cfg.values = std::make_shared<OverlayValues>();
    const std::pair<const char*, const char*> sample[] = {{"fps", "59.9"},     {"speed", "100"},      {"title", "Tempest 2000"},
                                                          {"crc", "C3E0DC11"}, {"debug.state", "running"}, {"debug.target", "68000"},
                                                          {"debug.pc", "$802F18"}};
    for (const auto& kv : sample) cfg.values->setApp(kv.first, kv.second);
    OverlayEngine eng(cfg);
    notes = eng.prepare();
    std::vector<uint32_t> px = base;
    FrameInfo fi;
    fi.frame = 1234;
    fi.ptsNs = 20500000000ll;
    fi.dropped = 0;
    eng.compose(px.data(), base.data(), W * k, H * k, fi);
    for (const std::string& pr : eng.problems())
        if (std::find(notes.begin(), notes.end(), pr) == notes.end()) notes.push_back(pr);
    Bitmap out;
    out.reset(int(W * k), int(H * k));
    for (size_t i = 0; i < px.size(); ++i) out.px[i] = 0xFF000000u | (px[i] & 0x00FFFFFFu);
    return out;
}

}  // namespace vj::rec
