// Recording overlays (#1272): the pure parts.  Substitution, layout, the exact alpha blend, the watched file, the store, the images, the font
// checks, text drawing (bounds and coverage, never glyph hashes) and the engine.  No sleeps: the watcher is polled by hand.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "record/overlay_blend.h"
#include "record/overlay_editor.h"
#include "record/overlay_engine.h"
#include "record/overlay_font.h"
#include "record/overlay_image.h"
#include "record/overlay_layout.h"
#include "record/overlay_store.h"
#include "record/overlay_text.h"
#include "record/overlay_types.h"
#include "record/overlay_vars.h"
#include "record_test_dir.h"

namespace vj::rec {
extern const unsigned char kBundledFontData[];
extern const size_t kBundledFontSize;
}  // namespace vj::rec

using namespace vj::rec;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static void writeFile(const fs::path& p, const std::string& s)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(s.data(), std::streamsize(s.size()));
}

static VarLookup lookupOf(std::map<std::string, std::string> m)
{
    return [m](const std::string& n, std::string& v) {
        auto it = m.find(n);
        if (it == m.end()) return false;
        v = it->second;
        return true;
    };
}

// ---------------------------------------------------------------------------------------------------------------- substitution
static void substitution()
{
    const VarLookup L = lookupOf({{"a", "1"}, {"name", "Cybermorph"}, {"x.y-z_9", "ok"}, {"nest", "${a}"}, {"dollar", "$$"}});
    std::vector<std::string> unk;
    CHECK(substituteVars("plain", L) == "plain");
    CHECK(substituteVars("${a}${a}", L) == "11");
    CHECK(substituteVars("[${name}]", L) == "[Cybermorph]");
    CHECK(substituteVars("${x.y-z_9}", L) == "ok");
    CHECK(substituteVars("$$", L) == "$");
    CHECK(substituteVars("$$${a}", L) == "$1");
    CHECK(substituteVars("$${a}", L) == "${a}");   // an escaped dollar does not start a variable
    CHECK(substituteVars("cost: $5", L) == "cost: $5");
    CHECK(substituteVars("end$", L) == "end$");
    CHECK(substituteVars("${", L) == "${");
    CHECK(substituteVars("${}", L) == "${}");
    CHECK(substituteVars("${a", L) == "${a");
    CHECK(substituteVars("${a b}", L) == "${a b}");   // not a name
    CHECK(substituteVars("${nest}", L) == "${a}");    // a value is never scanned again
    CHECK(substituteVars("${dollar}", L) == "$$");
    CHECK(substituteVars("${missing}", L, &unk) == "${missing}" && unk.size() == 1 && unk[0] == "missing");
    unk.clear();
    substituteVars("${m1}${m2}${m1}${a}", L, &unk);
    CHECK(unk.size() == 2 && unk[0] == "m1" && unk[1] == "m2");
    // No environment, file or command expansion exists.
    CHECK(substituteVars("${HOME}", L) == "${HOME}");
    CHECK(substituteVars("${env:HOME}", L) == "${env:HOME}");
    CHECK(substituteVars("${file:/etc/passwd}", L) == "${file:/etc/passwd}");
    CHECK(substituteVars("$(whoami) `id` ${a+1}", L) == "$(whoami) `id` ${a+1}");
    // A name longer than 48 bytes is not a name.
    CHECK(!validVarName(std::string(49, 'a')) && validVarName(std::string(48, 'a')) && !validVarName("") && !validVarName("a b") && !validVarName("a$"));
    // The result is cut at the limit on a character boundary.
    std::string big;
    for (int i = 0; i < 3000; ++i) big += "\xC3\xA9";   // e-acute, 2 bytes each
    const std::string cut = substituteVars(big, L);
    CHECK(cut.size() <= kOverlayMaxTextBytes && cut.size() % 2 == 0 && validUtf8(cut) == cut);
    CHECK(substituteVars(std::string(10000, 'x'), L).size() == kOverlayMaxTextBytes);
    // The editor's warning list.
    const auto known = [](const std::string& n) { return n == "frame"; };
    const std::vector<std::string> u = unknownVarNames("${frame} ${bogus} $$ ${bogus2} ${bogus}", known);
    CHECK(u.size() == 2 && u[0] == "bogus" && u[1] == "bogus2");
    // cleanValue / validUtf8
    CHECK(cleanValue("a\tb\nc", 100, false) == "a b c");
    CHECK(cleanValue("a\tb\nc", 100, true) == "a b\nc");
    CHECK(cleanValue(std::string("\xC3\xA9\xC3\xA9"), 3, false) == "\xC3\xA9");
    CHECK(validUtf8("ok") == "ok");
    CHECK(validUtf8("a\xFF" "b") == "a\xEF\xBF\xBD" "b");
    CHECK(validUtf8("\xE2\x82") == "\xEF\xBF\xBD" || validUtf8("\xE2\x82") == "\xEF\xBF\xBD\xEF\xBF\xBD");
}

// ---------------------------------------------------------------------------------------------------------------- layout
static void layout()
{
    CHECK(percentPx(50, 200) == 100 && percentPx(0.4, 100) == 0 && percentPx(0.5, 100) == 1 && percentPx(0.1, 100, 3) == 3);
    CHECK(percentPx(NAN, 100, 2) == 2 && percentPx(1e30, 100) == (1 << 20));
    // 200 x 100 picture, 40 x 20 item, offsets 5% of the width (10 px) and 10% of the height (10 px).
    struct Case { Anchor a; Rect want; };
    const Case cases[] = {
        {Anchor::TopLeft, {10, 10, 40, 20}},      {Anchor::Top, {80 + 10, 10, 40, 20}},      {Anchor::TopRight, {200 - 40 - 10, 10, 40, 20}},
        {Anchor::Left, {10, 40 + 10, 40, 20}},    {Anchor::Center, {80 + 10, 40 + 10, 40, 20}}, {Anchor::Right, {200 - 40 - 10, 40 + 10, 40, 20}},
        {Anchor::BottomLeft, {10, 100 - 20 - 10, 40, 20}}, {Anchor::Bottom, {80 + 10, 100 - 20 - 10, 40, 20}},
        {Anchor::BottomRight, {200 - 40 - 10, 100 - 20 - 10, 40, 20}},
    };
    for (const Case& c : cases) {
        const Rect r = placeItem(c.a, 5, 10, 40, 20, 200, 100);
        if (!(r == c.want)) std::printf("anchor %d: got %d,%d,%d,%d\n", int(c.a), r.x, r.y, r.w, r.h);
        CHECK(r == c.want);
    }
    // No offset: corners touch the edges, the centre is centred.
    CHECK(placeItem(Anchor::BottomRight, 0, 0, 40, 20, 200, 100) == (Rect{160, 80, 40, 20}));
    CHECK(placeItem(Anchor::Center, 0, 0, 41, 21, 200, 100) == (Rect{79, 39, 41, 21}));
    // Larger than the picture: not clipped by placeItem, clipped by clipTo.
    const Rect big = placeItem(Anchor::TopLeft, 0, 0, 300, 150, 200, 100);
    CHECK(big == (Rect{0, 0, 300, 150}) && clipTo(big, 200, 100) == (Rect{0, 0, 200, 100}));
    CHECK(clipTo(Rect{-5, -5, 10, 10}, 100, 100) == (Rect{0, 0, 5, 5}));
    CHECK(clipTo(Rect{95, 95, 10, 10}, 100, 100) == (Rect{95, 95, 5, 5}));
    CHECK(clipTo(Rect{100, 0, 10, 10}, 100, 100).empty() && clipTo(Rect{-20, 0, 10, 10}, 100, 100).empty());
    // The same set at two output sizes lands on the same fractions.
    const Rect a = placeItem(Anchor::TopLeft, 5, 5, 0, 0, 400, 200), b = placeItem(Anchor::TopLeft, 5, 5, 0, 0, 1600, 800);
    CHECK(a.x * 4 == b.x && a.y * 4 == b.y);
}

// ---------------------------------------------------------------------------------------------------------------- blend
static uint32_t refDiv(uint32_t v) { return uint32_t(std::floor(double(v) / 255.0 + 0.5)); }   // the nearest integer, by floating point

static void blend()
{
    // div255 is the nearest integer to v/255 over the whole range it is used for.
    bool all = true;
    for (uint32_t v = 0; v <= 255u * 255u; ++v)
        if (div255(v) != refDiv(v)) all = false;
    CHECK(all);
    // A = 255 is the source, A = 0 leaves the frame alone, with the frame's high byte kept.
    CHECK(blendOntoFrame(0x00112233u, 0xFFAABBCCu, 255) == 0x00AABBCCu);
    CHECK(blendOntoFrame(0x7F112233u, 0xFFAABBCCu, 255) == 0x7FAABBCCu);
    CHECK(blendOntoFrame(0x00112233u, 0x00AABBCCu, 255) == 0x00112233u);
    CHECK(blendOntoFrame(0x00112233u, 0xFFAABBCCu, 0) == 0x00112233u);
    // Straight alpha: 50% (128/255) red over black is R = div255(255*128) = 128, NOT a premultiplied reading (which would not scale R again).
    CHECK(blendOntoFrame(0x00000000u, 0x80FF0000u, 255) == 0x00800000u);
    // And over white: R = 255, G = B = div255(255 * 127) = 127.
    CHECK(blendOntoFrame(0x00FFFFFFu, 0x80FF0000u, 255) == 0x00FF7F7Fu);
    // Opacity multiplies the alpha: an opaque source at opacity 128 is A = div255(255 * 128) = 128.
    CHECK(blendOntoFrame(0x00000000u, 0xFFFFFFFFu, 128) == 0x00808080u);
    CHECK(blendOntoFrame(0x00000000u, 0x80FFFFFFu, 128) == (0x00000000u | (div255(255u * div255(128u * 128u)) * 0x010101u)));
    // Exhaustive against the written formula for every alpha and a spread of channel values.
    bool exact = true;
    for (unsigned A = 0; A < 256; ++A)
        for (unsigned s : {0u, 1u, 77u, 128u, 254u, 255u})
            for (unsigned d : {0u, 3u, 100u, 200u, 255u}) {
                const uint32_t src = (A << 24) | (s << 16) | (s << 8) | s, dst = (d << 16) | (d << 8) | d;
                const uint32_t want = div255(s * A + d * (255 - A));
                const uint32_t got = blendOntoFrame(dst, src, 255);
                if (got != ((want << 16) | (want << 8) | want)) exact = false;
            }
    CHECK(exact);
    // The two-lane blend is the written formula for random pixels, through both entry points.
    {
        unsigned seed = 7;
        auto rnd = [&] {
            seed = seed * 1664525u + 1013904223u;
            return seed;
        };
        bool same = true;
        Bitmap rb;
        rb.reset(31, 17);
        std::vector<uint32_t> fr0(40 * 30), fr1;
        for (uint32_t& p : fr0) p = rnd() & 0xFFFFFFu;
        for (uint32_t& p : rb.px) p = rnd();
        for (unsigned op : {255u, 200u, 77u, 1u}) {
            fr1 = fr0;
            blitOntoFrame(fr1.data(), 40, 30, rb, 3, 5, op);
            for (int yy = 0; yy < 30; ++yy)
                for (int xx = 0; xx < 40; ++xx) {
                    uint32_t want = fr0[size_t(yy) * 40 + size_t(xx)];
                    if (xx >= 3 && xx < 34 && yy >= 5 && yy < 22) {
                        const uint32_t sp = rb.px[size_t(yy - 5) * 31 + size_t(xx - 3)];
                        const uint32_t A = div255((sp >> 24) * op);
                        uint32_t o = 0;
                        for (int sh = 0; sh <= 16; sh += 8) o |= div255(((sp >> sh) & 255u) * A + ((want >> sh) & 255u) * (255 - A)) << sh;
                        want = o;
                    }
                    if (fr1[size_t(yy) * 40 + size_t(xx)] != want) same = false;
                    if (xx >= 3 && xx < 34 && yy >= 5 && yy < 22 && blendOntoFrame(fr0[size_t(yy) * 40 + size_t(xx)], rb.px[size_t(yy - 5) * 31 + size_t(xx - 3)], op) != want) same = false;
                }
        }
        CHECK(same);
    }
    // overStraight: opaque over anything is the top; transparent over x is x; both clear is 0.
    CHECK(overStraight(0x80102030u, 0xFFAABBCCu) == 0xFFAABBCCu);
    CHECK(overStraight(0x80102030u, 0x00FFFFFFu) == 0x80102030u);
    CHECK(overStraight(0x00000000u, 0x00000000u) == 0);
    CHECK(overStraight(0x00000000u, 0x80FF0000u) == 0x80FF0000u);
    {
        const uint32_t r = overStraight(0xFF000000u, 0x80FFFFFFu);   // half white over opaque black: opaque, grey 128
        CHECK((r >> 24) == 255 && ((r >> 16) & 255) == 128);
    }
    // blit: clipping, exact placement, nothing outside.
    std::vector<uint32_t> fr(10 * 10, 0x00102030u);
    Bitmap b;
    b.reset(4, 4, 0xFFFFFFFFu);
    blitOntoFrame(fr.data(), 10, 10, b, 8, 8, 255);   // 2 x 2 inside
    int white = 0, other = 0;
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 10; ++x) {
            const uint32_t p = fr[size_t(y) * 10 + size_t(x)];
            if (p == 0x00FFFFFFu) {
                ++white;
                CHECK(x >= 8 && y >= 8);
            } else if (p == 0x00102030u) ++other;
        }
    CHECK(white == 4 && other == 96);
    blitOntoFrame(fr.data(), 10, 10, b, -4, 0, 255);   // wholly outside to the left: nothing
    blitOntoFrame(fr.data(), 10, 10, b, 0, 12, 255);
    blitOntoFrame(fr.data(), 10, 10, b, 1000000, 1000000, 255);
    blitOntoFrame(fr.data(), 10, 10, b, -1000000, -1000000, 255);
    CHECK(std::count(fr.begin(), fr.end(), 0x00FFFFFFu) == 4);
    // upscaleReplicate is a pixel replication.
    const uint32_t src[6] = {1, 2, 3, 4, 5, 6};   // 3 x 2
    std::vector<uint32_t> up(6 * 3 * 2 * 3);
    upscaleReplicate(src, 3, 2, up.data(), 3);
    bool rep = true;
    for (int y = 0; y < 6; ++y)
        for (int x = 0; x < 9; ++x)
            if (up[size_t(y) * 9 + size_t(x)] != src[(y / 3) * 3 + x / 3]) rep = false;
    CHECK(rep);
    // resizeBitmap: a constant stays constant at any size; a transparent edge does not bleed its colour.
    Bitmap c, o;
    c.reset(5, 3, 0xFF336699u);
    resizeBitmap(c, 17, 9, o);
    CHECK(o.w == 17 && o.h == 9 && std::all_of(o.px.begin(), o.px.end(), [](uint32_t p) { return p == 0xFF336699u; }));
    resizeBitmap(c, 2, 1, o);
    CHECK(o.w == 2 && o.h == 1 && std::all_of(o.px.begin(), o.px.end(), [](uint32_t p) { return p == 0xFF336699u; }));
    Bitmap e;
    e.reset(2, 1);
    e.px[0] = 0xFFFF0000u;   // opaque red | fully transparent (black)
    e.px[1] = 0x00000000u;
    resizeBitmap(e, 8, 1, o);
    bool bleed = true;
    for (uint32_t p : o.px)
        if ((p >> 24) != 0 && (((p >> 16) & 255u) < 0xFCu || (p & 0xFFFFu) != 0)) bleed = false;   // wherever there is any alpha, the colour is still red (to unpremultiply rounding)
    CHECK(bleed);
}

// ---------------------------------------------------------------------------------------------------------------- watched file
static void watchedFile()
{
    auto m = parseValueFile("a=1\n# comment\n\nb = two words \nc=x\\ny\\\\z\nbad name=1\n=empty\na=3\n", false);
    CHECK(m.size() == 3 && m["a"] == "3" && m["b"] == "two words" && m["c"] == "x\ny\\z");
    CHECK(parseValueFile("a=1\r\nb=2\r\n", false)["a"] == "1");
    CHECK(parseValueFile("a=1\nb=2", false).count("b") == 0);                 // the last line has no end: it may be half written
    CHECK(parseValueFile("a=1\nb=2", true).count("b") == 1);
    CHECK(parseValueFile(std::string("a=\xFF\n"), false)["a"] == "\xEF\xBF\xBD");
    std::string many;
    for (int i = 0; i < 1000; ++i) many += "k" + std::to_string(i) + "=v\n";
    CHECK(parseValueFile(many, false).size() == kWatchMaxEntries);
    CHECK(parseValueFile("a=" + std::string(5000, 'x') + "\n", false)["a"].size() == kOverlayMaxValueBytes);

    const fs::path dir = vj::rectest::makeTestDir("ovl_watch");
    const fs::path f = dir / "vals.txt";
    auto vals = std::make_shared<OverlayValues>();
    ValueWatcher w(f.string(), vals);
    std::string v;
    w.pollOnce();   // missing: no values, no crash
    CHECK(!vals->lookup("score", v));
    writeFile(f, "score=10\nlives=3\n");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "10");
    // Atomic replace (write a sibling, rename over): the new content, never a mix.
    writeFile(dir / "next.txt", "score=11\nlives=2\n");
    fs::rename(dir / "next.txt", f);
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "11" && vals->lookup("lives", v) && v == "2");
    // Truncated in place (the writer's open("w")): the last values are held for kHoldPolls polls, then cleared.
    writeFile(f, "");
    for (int i = 0; i < ValueWatcher::kHoldPolls - 1; ++i) w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "11");
    w.pollOnce();
    w.pollOnce();
    CHECK(!vals->lookup("score", v));
    writeFile(f, "score=12\n");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "12");
    // A half-written last line: not taken on the first read, taken once two reads in a row agree.
    writeFile(f, "score=12\nlives=");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "12" && !vals->lookup("lives", v));
    writeFile(f, "score=12\nlives=1");
    w.pollOnce();
    CHECK(!vals->lookup("lives", v));            // changed since the last read: still not trusted
    w.pollOnce();
    CHECK(vals->lookup("lives", v) && v == "1");   // the same twice: it is the whole line
    writeFile(f, "score=13\nlives=1\n");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "13");
    // Missing again (deleted): held, then cleared.
    fs::remove(f);
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "13");
    for (int i = 0; i < ValueWatcher::kHoldPolls + 1; ++i) w.pollOnce();
    CHECK(!vals->lookup("score", v));
    // Huge: ignored (the values stay), with a plain message.
    writeFile(f, "score=1\n");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "1");
    writeFile(f, "score=2\n" + std::string(kWatchMaxBytes + 10, '#') + "\n");
    w.pollOnce();
    CHECK(vals->lookup("score", v) && v == "1" && !w.status().empty());
    // A directory, not a file: no crash, no values.
    ValueWatcher wd(dir.string(), vals);
    wd.pollOnce();
    // Priority: app over external over statics.
    OverlayValues pv;
    pv.setStatics({{"x", "static"}, {"y", "static"}, {"z", "static"}});
    pv.setExternal({{"y", "ext"}, {"z", "ext"}});
    pv.setApp("z", "app");
    std::string o;
    CHECK(pv.lookup("x", o) && o == "static" && pv.lookup("y", o) && o == "ext" && pv.lookup("z", o) && o == "app" && !pv.lookup("w", o));
    // The thread: start and stop promptly, leaving nothing running.
    ValueWatcher wt(f.string(), vals, 10);
    wt.start();
    wt.stop();
    wt.stop();
}

// ---------------------------------------------------------------------------------------------------------------- store
static OverlaySet sampleSet()
{
    OverlaySet s;
    s.name = "Stream HUD";
    s.watchFile = "/tmp/some dir/values.txt";
    s.values = {{"team", "Red Rovers"}, {"note", "  padded \\ back\nslash  "}};
    OverlayItem a;
    a.name = "Score";
    a.text = "  Score: ${score}\n\\path\\n  line two = 100% \t  ";
    a.anchor = Anchor::TopRight;
    a.offsetX = 1.25;
    a.offsetY = -3.5;
    a.size = 7.125;
    a.color = 0xFF112233u;
    a.background = 0x40AABBCCu;
    a.padding = 1.5;
    a.opacity = 80;
    a.font = "/fonts/My Font.ttf";
    OverlayItem b;
    b.name = "Stats";
    b.kind = OverlayKind::Stats;
    b.stats = {"fps", "speed", "dropped"};
    b.enabled = false;
    b.anchor = Anchor::Center;
    OverlayItem c;
    c.name = "Logo";
    c.kind = OverlayKind::Image;
    c.image = "C:\\Users\\me\\logo.gif";
    c.size = 12;
    c.background = 0;
    s.items = {a, b, c};
    return s;
}

static bool sameItem(const OverlayItem& a, const OverlayItem& b)
{
    return a.name == b.name && a.kind == b.kind && a.enabled == b.enabled && a.anchor == b.anchor && a.offsetX == b.offsetX && a.offsetY == b.offsetY &&
           a.size == b.size && a.text == b.text && a.stats == b.stats && a.image == b.image && a.font == b.font && a.color == b.color &&
           a.background == b.background && a.padding == b.padding && a.opacity == b.opacity;
}

static void store()
{
    CHECK(unescapeOverlayText(escapeOverlayText(" a\\b\n\r\tc \\n ")) == " a\\b\n\r\tc \\n ");
    CHECK(escapeOverlayText("x\ny").find('\n') == std::string::npos);
    uint32_t c = 0;
    CHECK(parseHexColor("#11223344", c) && c == 0x44112233u && parseHexColor("#AABBCC", c) && c == 0xFFAABBCCu);
    CHECK(!parseHexColor("112233", c) && !parseHexColor("#12", c) && !parseHexColor("#GG0000", c) && !parseHexColor("#1234567", c));
    CHECK(colorToHex(0x44112233u) == "#11223344");
    CHECK(overlaySetNameProblem("OK name").empty() && !overlaySetNameProblem("").empty() && !overlaySetNameProblem("a.b").empty() &&
          !overlaySetNameProblem(" lead").empty() && !overlaySetNameProblem("a=b").empty() && !overlaySetNameProblem(std::string(49, 'x')).empty());

    const fs::path dir = vj::rectest::makeTestDir("ovl_store");
    const std::string file = (dir / "recording-overlays.ini").string();
    {
        OverlayStore st(file);
        CHECK(st.names().empty());
        std::string err;
        const OverlaySet in = sanitizedSet(sampleSet());
        CHECK(st.save(sampleSet(), err) && err.empty());
        OverlaySet other;
        other.name = "Another";
        CHECK(st.save(other, err));
        CHECK(st.names().size() == 2 && st.names()[0] == "Another");
    }
    {
        OverlayStore st(file);   // a fresh read of the file
        const OverlaySet* got = st.find("Stream HUD");
        const OverlaySet in = sanitizedSet(sampleSet());
        CHECK(got != nullptr && st.loadProblems().empty());
        if (got) {
            CHECK(got->name == in.name && got->watchFile == in.watchFile && got->values == in.values && got->items.size() == in.items.size());
            for (size_t i = 0; i < in.items.size() && i < got->items.size(); ++i) {
                const bool same = sameItem(got->items[i], in.items[i]);
                if (!same) std::printf("item %zu differs\n", i);
                CHECK(same);
            }
        }
        // duplicate / remove
        const std::string dup = st.duplicate("Stream HUD");
        CHECK(dup == "Stream HUD copy" && st.find(dup) != nullptr);
        CHECK(st.duplicate("Stream HUD") == "Stream HUD copy 2");
        CHECK(st.remove("Another") && !st.remove("Another") && st.find("Another") == nullptr);
        CHECK(st.duplicate("nope").empty());
        std::string err;
        OverlaySet bad;
        bad.name = "a.b";
        CHECK(!st.save(bad, err) && !err.empty());
    }
    {   // saving one set leaves the others' lines alone, and replaces its own wholly (a shorter set leaves no stale items)
        OverlayStore st(file);
        OverlaySet s = *st.find("Stream HUD");
        s.items.resize(1);
        s.values.clear();
        std::string err;
        CHECK(st.save(s, err));
        OverlayStore again(file);
        CHECK(again.find("Stream HUD")->items.size() == 1 && again.find("Stream HUD")->values.empty() && again.find("Stream HUD copy")->items.size() == 3);
    }
    // A bad file: every repair is reported, nothing is trusted.
    const std::string badFile = (dir / "bad.ini").string();
    writeFile(badFile,
              "overlay.Bad.items=9999\n"
              "overlay.Bad.item.0.kind=banana\n"
              "overlay.Bad.item.0.anchor=sideways\n"
              "overlay.Bad.item.0.size=nan\n"
              "overlay.Bad.item.0.x=1e999\n"
              "overlay.Bad.item.0.y=5x\n"
              "overlay.Bad.item.0.opacity=-50\n"
              "overlay.Bad.item.0.color=#GGGGGG\n"
              "overlay.Bad.item.0.stats=fps,evil,fps,frame\n"
              "overlay.Bad.item.1.size=500\n"
              "overlay.Bad.item.1.padding=-1\n"
              "overlay.Bad.var.frame=shadow\n"
              "overlay.Bad.var.ok=fine\n"
              "overlay.Bad.var.bad name=x\n"
              "overlay.Neg.items=-5\n"
              "overlay.bad name with = in.items=1\n"
              "overlay..items=1\n"
              "overlay.NoItemsKey.item.0.kind=text\n"
              "garbage line without equals\n");
    {
        OverlayStore st(badFile);
        const OverlaySet* b = st.find("Bad");
        CHECK(b != nullptr && !st.loadProblems().empty());
        if (b) {
            CHECK(b->items.size() == kOverlayMaxItems);
            const OverlayItem& i0 = b->items[0];
            CHECK(i0.kind == OverlayKind::Text && i0.anchor == OverlayItem().anchor);
            CHECK(std::isfinite(i0.size) && i0.size >= 0.5 && i0.size <= 100 && std::isfinite(i0.offsetX) && std::fabs(i0.offsetX) <= 100);
            CHECK(std::isfinite(i0.offsetY) && i0.opacity >= 0 && i0.opacity <= 100 && i0.color == OverlayItem().color);
            CHECK(b->items[1].size == 100 && b->items[1].padding == 0);
            CHECK(b->values.size() == 1 && b->values[0].first == "ok");
        }
        CHECK(st.find("Neg") != nullptr && st.find("Neg")->items.empty());
        CHECK(st.find("NoItemsKey") == nullptr);
        CHECK(st.names().size() == 2);
    }
    // A file over 1 MiB is not read at all.
    const std::string hugeFile = (dir / "huge.ini").string();
    writeFile(hugeFile, "overlay.Huge.items=0\n# " + std::string(kOverlayStoreMaxBytes + 10, 'x') + "\n");
    {
        OverlayStore st(hugeFile);
        CHECK(st.names().empty() && !st.loadProblems().empty());
    }
    // A missing file is simply empty; an unwritable place is an error, not a crash.
    {
        OverlayStore st((dir / "no" / "such" / "dir" / "x.ini").string());
        std::string err;
        OverlaySet s;
        s.name = "X";
        CHECK(st.names().empty() && !st.save(s, err) && !err.empty());
    }
    // sanitizedSet is idempotent.
    const OverlaySet once = sanitizedSet(sampleSet()), twice = sanitizedSet(once);
    CHECK(once.items.size() == twice.items.size() && once.values == twice.values && once.watchFile == twice.watchFile);
    // Warnings: a name that will stay literal, a missing image, an empty stats list.
    OverlaySet w;
    OverlayItem t;
    t.text = "${frame} ${nope}";
    OverlayItem im;
    im.kind = OverlayKind::Image;
    OverlayItem sts;
    sts.kind = OverlayKind::Stats;
    w.items = {t, im, sts};
    w.values = {{"nope2", "1"}};
    const std::vector<std::string> warn = overlayWarnings(w);
    CHECK(warn.size() == 3);
    w.values = {{"nope", "1"}};
    CHECK(overlayWarnings(w).size() == 2);
}

// ---------------------------------------------------------------------------------------------------------------- images
static uint32_t crcOf(const std::string& d)
{
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char ch : d) {
        c ^= ch;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
static void be32(std::string& s, uint32_t v)
{
    for (int i = 3; i >= 0; --i) s += char((v >> (8 * i)) & 255u);
}
static std::string chunk(const char* type, const std::string& data)
{
    std::string c;
    be32(c, uint32_t(data.size()));
    std::string td = std::string(type, 4) + data;
    c += td;
    be32(c, crcOf(td));
    return c;
}
// A PNG of w x h RGBA pixels (stored deflate blocks).
static std::string makePng(int w, int h, const std::vector<uint32_t>& argb)
{
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw += '\0';
        for (int x = 0; x < w; ++x) {
            const uint32_t p = argb[size_t(y) * size_t(w) + size_t(x)];
            raw += char((p >> 16) & 255u);
            raw += char((p >> 8) & 255u);
            raw += char(p & 255u);
            raw += char(p >> 24);
        }
    }
    std::string z = "\x78\x01";
    for (size_t i = 0; i < raw.size() || i == 0;) {
        const size_t n = std::min<size_t>(65535, raw.size() - i);
        const bool last = i + n >= raw.size();
        z += char(last ? 1 : 0);
        z += char(n & 255);
        z += char(n >> 8);
        z += char(~n & 255);
        z += char((~n >> 8) & 255);
        z += raw.substr(i, n);
        i += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;
    for (unsigned char ch : raw) {
        a = (a + ch) % 65521;
        b = (b + a) % 65521;
    }
    be32(z, (b << 16) | a);
    std::string ihdr;
    be32(ihdr, uint32_t(w));
    be32(ihdr, uint32_t(h));
    ihdr += std::string("\x08\x06\x00\x00\x00", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdr) + chunk("IDAT", z) + chunk("IEND", "");
}
// An animated GIF: a w x h picture of one palette index per frame, delays in 1/100 s, with the LZW codes the simplest way (a clear code
// before every pixel, so the code size never grows).
static std::string makeGif(int w, int h, const std::vector<int>& frameColor, const std::vector<int>& delayCs)
{
    std::string g = "GIF89a";
    auto le16 = [&](int v) {
        g += char(v & 255);
        g += char(v >> 8);
    };
    le16(w);
    le16(h);
    g += char(0x81);   // a global table of 4 colours
    g += '\0';
    g += '\0';
    const unsigned char pal[4][3] = {{255, 0, 0}, {0, 0, 255}, {0, 255, 0}, {255, 255, 255}};
    for (auto& c : pal) g += std::string(reinterpret_cast<const char*>(c), 3);
    for (size_t f = 0; f < frameColor.size(); ++f) {
        g += std::string("\x21\xF9\x04\x00", 4);
        le16(delayCs[f]);
        g += std::string("\x00\x00", 2);
        g += char(0x2C);
        le16(0);
        le16(0);
        le16(w);
        le16(h);
        g += '\0';
        g += char(2);
        std::string bits;
        uint32_t acc = 0;
        int n = 0;
        auto put = [&](uint32_t code) {
            acc |= code << n;
            n += 3;
            while (n >= 8) {
                bits += char(acc & 255u);
                acc >>= 8;
                n -= 8;
            }
        };
        for (int i = 0; i < w * h; ++i) {
            put(4);
            put(uint32_t(frameColor[f]));
        }
        put(5);
        if (n > 0) bits += char(acc & 255u);
        for (size_t i = 0; i < bits.size(); i += 255) {
            const size_t k = std::min<size_t>(255, bits.size() - i);
            g += char(k);
            g += bits.substr(i, k);
        }
        g += '\0';
    }
    g += char(0x3B);
    return g;
}

static void images()
{
    const std::vector<uint32_t> px = {0xFFFF0000u, 0x8000FF00u, 0x000000FFu, 0xFFFFFFFFu, 0xFF123456u, 0xFF654321u};   // 3 x 2
    const std::string png = makePng(3, 2, px);
    ImageAsset a;
    std::string err;
    CHECK(decodeImage(reinterpret_cast<const unsigned char*>(png.data()), png.size(), a, err));
    CHECK(a.w == 3 && a.h == 2 && a.frames.size() == 1 && !a.animated() && !a.isSvg());
    if (a.frames.size() == 1) {
        // stb gives straight alpha; fully transparent pixels carry whatever colour the file had.
        CHECK(a.frames[0].px[0] == 0xFFFF0000u && a.frames[0].px[1] == 0x8000FF00u && a.frames[0].px[3] == 0xFFFFFFFFu && (a.frames[0].px[2] >> 24) == 0);
    }
    // junk, empty, truncated, wrong signature
    CHECK(!decodeImage(nullptr, 0, a, err) && !err.empty());
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>("hello world, not an image"), 25, a, err) && !err.empty());
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>(png.data()), png.size() / 2, a, err));
    // a PNG that claims a huge picture is refused by size before any pixels are allocated
    std::string huge = png;
    huge.replace(16, 4, std::string("\x00\x01\x00\x00", 4));   // width 65536
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>(huge.data()), huge.size(), a, err));
    // Animated GIF: frames, delays, order.
    const std::string gif = makeGif(4, 4, {0, 1, 2}, {30, 20, 1});
    CHECK(decodeImage(reinterpret_cast<const unsigned char*>(gif.data()), gif.size(), a, err));
    CHECK(a.w == 4 && a.h == 4 && a.frames.size() == 3 && a.animated());
    if (a.frames.size() == 3) {
        CHECK(a.frames[0].px[0] == 0xFFFF0000u && a.frames[1].px[0] == 0xFF0000FFu && a.frames[2].px[0] == 0xFF00FF00u);
        CHECK(a.delayMs[0] == 300 && a.delayMs[1] == 200 && a.delayMs[2] == 100);   // a delay of 10 ms or less is read as 100 ms
        CHECK(a.totalMs == 600);
        // The frame shown depends only on the recording's own time.
        const int64_t ms = 1000000;
        CHECK(frameIndexAt(a, 0) == 0 && frameIndexAt(a, 299 * ms) == 0 && frameIndexAt(a, 300 * ms) == 1 && frameIndexAt(a, 499 * ms) == 1);
        CHECK(frameIndexAt(a, 500 * ms) == 2 && frameIndexAt(a, 599 * ms) == 2 && frameIndexAt(a, 600 * ms) == 0 && frameIndexAt(a, 900 * ms) == 1);
        CHECK(frameIndexAt(a, -5) == 0);
        CHECK(frameIndexAt(a, 6000LL * 1000 * ms + 450 * ms) == frameIndexAt(a, 450 * ms));   // loops
    }
    int w = 0, h = 0, n = 0;
    CHECK(scanGif(reinterpret_cast<const unsigned char*>(gif.data()), gif.size(), w, h, n) && w == 4 && h == 4 && n == 3);
    CHECK(!scanGif(reinterpret_cast<const unsigned char*>(gif.data()), gif.size() - 5, w, h, n));   // truncated
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>(gif.data()), gif.size() - 5, a, err));
    // A GIF with more frames than the limit is refused by the block walk, before decoding anything.
    const std::string many = makeGif(1, 1, std::vector<int>(kGifMaxFrames + 1, 0), std::vector<int>(kGifMaxFrames + 1, 10));
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>(many.data()), many.size(), a, err) && err.find("500") != std::string::npos);
    const std::string okMany = makeGif(1, 1, std::vector<int>(kGifMaxFrames, 3), std::vector<int>(kGifMaxFrames, 10));
    CHECK(decodeImage(reinterpret_cast<const unsigned char*>(okMany.data()), okMany.size(), a, err) && a.frames.size() == size_t(kGifMaxFrames));
    // A GIF whose canvas is too large (declared in the header; the file itself is tiny).
    std::string bigGif = gif;
    bigGif[6] = char(0xFF);
    bigGif[7] = char(0x7F);
    bigGif[8] = char(0xFF);
    bigGif[9] = char(0x7F);
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>(bigGif.data()), bigGif.size(), a, err));
    // A single still GIF image is a one-frame asset.
    const std::string one = makeGif(2, 2, {3}, {0});
    CHECK(decodeImage(reinterpret_cast<const unsigned char*>(one.data()), one.size(), a, err) && a.frames.size() == 1 && !a.animated());
    // SVG
    const std::string svg = "<?xml version=\"1.0\"?><svg xmlns=\"http://www.w3.org/2000/svg\" width=\"40\" height=\"20\" viewBox=\"0 0 40 20\">"
                            "<rect x=\"0\" y=\"0\" width=\"20\" height=\"20\" fill=\"#ff0000\"/></svg>";
    CHECK(decodeImage(reinterpret_cast<const unsigned char*>(svg.data()), svg.size(), a, err) && a.isSvg() && a.w == 40 && a.h == 20);
    Bitmap rb;
    CHECK(rasterizeSvg(a, 80, 40, rb) && rb.w == 80 && rb.h == 40);
    if (rb.w == 80 && rb.h == 40) {
        CHECK(rb.px[size_t(20) * 80 + 10] == 0xFFFF0000u);   // inside the red square
        CHECK((rb.px[size_t(20) * 80 + 70] >> 24) == 0);     // the right half is transparent
    }
    CHECK(!rasterizeSvg(a, 0, 5, rb) && !rasterizeSvg(a, 100000, 5, rb));
    CHECK(!decodeImage(reinterpret_cast<const unsigned char*>("<svg"), 4, a, err) || a.isSvg());   // garbage SVG: refused or an empty image, never a crash
    // Files: a missing one, and one past the size limit.
    const fs::path dir = vj::rectest::makeTestDir("ovl_img");
    CHECK(!loadImageFile((dir / "nope.png").string(), a, err) && !err.empty());
    writeFile(dir / "a.png", png);
    CHECK(loadImageFile((dir / "a.png").string(), a, err) && a.w == 3);
    writeFile(dir / "big.bin", std::string(kImageMaxFileBytes + 1, 'x'));
    CHECK(!loadImageFile((dir / "big.bin").string(), a, err) && err.find("16 MiB") != std::string::npos);
    CHECK(!loadImageFile(dir.string(), a, err));   // a directory
}

// ---------------------------------------------------------------------------------------------------------------- font and text
static std::vector<unsigned char> bundledBytes() { return std::vector<unsigned char>(kBundledFontData, kBundledFontData + kBundledFontSize); }

static void fontAndText()
{
    CHECK(kBundledFontSize > 10000 && validateFontBytes(kBundledFontData, kBundledFontSize).empty());
    auto f = FontFace::bundled();
    CHECK(f && f->hasGlyph('A') && f->hasGlyph(0xE9) && !f->hasGlyph(0x4E2D));
    const FontFace::VMetrics vm = f->metrics(20);
    CHECK(vm.ascent > 0 && vm.descent < 0 && vm.lineHeight() >= 20);
    const FontFace::Glyph& g = f->glyph('A', 20);
    CHECK(!g.box && g.advance > 0 && g.w > 0 && g.h > 0 && g.cov.size() == size_t(g.w) * size_t(g.h) && *std::max_element(g.cov.begin(), g.cov.end()) > 200);
    const FontFace::Glyph& miss = f->glyph(0x4E2D, 20);
    CHECK(miss.box && miss.advance > 0 && miss.w > 0);
    // Garbage and damaged fonts are refused or drawn without trouble; never a crash.  (A deterministic damage pattern, not a fuzz run.)
    const unsigned char junk[] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(!validateFontBytes(junk, sizeof junk).empty() && !validateFontBytes(nullptr, 0).empty());
    std::string err;
    CHECK(FontFace::fromBytes(std::vector<unsigned char>(junk, junk + sizeof junk), err) == nullptr && !err.empty());
    const std::vector<unsigned char> good = bundledBytes();
    std::vector<unsigned char> trunc(good.begin(), good.begin() + long(good.size() / 2));
    CHECK(FontFace::fromBytes(trunc, err) == nullptr);
    CHECK(FontFace::fromBytes(std::vector<unsigned char>(good.begin(), good.begin() + 11), err) == nullptr);
    std::vector<unsigned char> otto = good;
    std::memcpy(otto.data(), "OTTO", 4);   // PostScript outlines are not read
    CHECK(FontFace::fromBytes(otto, err) == nullptr);
    std::vector<unsigned char> ttc = good;
    std::memcpy(ttc.data(), "ttcf", 4);
    CHECK(FontFace::fromBytes(ttc, err) == nullptr);
    unsigned seed = 12345;
    auto rnd = [&] {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    int accepted = 0, refused = 0;
    for (int round = 0; round < 150; ++round) {
        std::vector<unsigned char> m = good;
        const int hits = 1 + int(rnd() % 6);
        for (int k = 0; k < hits; ++k) {
            // Half the hits go to the table directory and the head of the file, where the offsets are.
            const size_t at = (k & 1) ? rnd() % 512 : rnd() % m.size();
            m[at] = static_cast<unsigned char>(rnd());
        }
        auto face = FontFace::fromBytes(m, err);
        if (!face) {
            ++refused;
            continue;
        }
        ++accepted;
        for (uint32_t cp : {uint32_t('A'), uint32_t('g'), uint32_t(0xE9), uint32_t(0x4E2D), uint32_t(0x10FFFF)}) {
            const FontFace::Glyph& gl = face->glyph(cp, 24);
            if (gl.w < 0 || gl.h < 0 || gl.cov.size() != size_t(gl.w) * size_t(gl.h) || gl.w > 4096 || gl.h > 4096) {
                std::printf("round %d: bad glyph\n", round);
                CHECK(false);
            }
        }
        (void)face->metrics(24);
    }
    CHECK(accepted + refused == 150);
    std::printf("font damage: %d accepted and drawn, %d refused\n", accepted, refused);
    // A real file through fromFile, a missing one, a directory, and one that is too big.
    const fs::path dir = vj::rectest::makeTestDir("ovl_font");
    writeFile(dir / "f.ttf", std::string(good.begin(), good.end()));
    CHECK(FontFace::fromFile((dir / "f.ttf").string(), err) != nullptr);
    CHECK(FontFace::fromFile((dir / "none.ttf").string(), err) == nullptr && !err.empty());
    CHECK(FontFace::fromFile(dir.string(), err) == nullptr);

    // utf8
    const std::vector<uint32_t> cps = utf8ToCodepoints("A\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80", 100);
    CHECK(cps.size() == 4 && cps[0] == 'A' && cps[1] == 0xE9 && cps[2] == 0x20AC && cps[3] == 0x1F600);
    CHECK(utf8ToCodepoints("a\xFF" "b", 100) == (std::vector<uint32_t>{'a', 0xFFFD, 'b'}));
    CHECK(utf8ToCodepoints("\xC0\x80", 100).size() >= 1 && utf8ToCodepoints("\xED\xA0\x80", 100)[0] == 0xFFFD);   // overlong, surrogate
    CHECK(utf8ToCodepoints("abcdef", 3).size() == 3);

    // Text: bounds, coverage, the solid background.  No hashes of glyph pixels.
    TextStyle st;
    st.emPx = 20;
    st.padPx = 3;
    st.color = 0xFFFF0000u;
    st.background = 0xFF000000u;
    Bitmap one, two, empty, blank;
    renderText(*f, "Hello", st, one);
    CHECK(!one.empty() && one.w > 40 && one.h >= 20 + 6 && one.h < 60);
    renderText(*f, "Hello\nWorld", st, two);
    CHECK(two.w >= one.w - 5 && two.h > one.h + 10);
    renderText(*f, "", st, empty);
    renderText(*f, "   ", st, blank);
    CHECK(empty.empty() && blank.empty());
    // the padding is pure background; somewhere inside there is full-strength text colour; nothing but those two colours' blends
    bool padOk = true, red = false;
    for (int y = 0; y < one.h; ++y)
        for (int x = 0; x < one.w; ++x) {
            const uint32_t p = one.px[size_t(y) * size_t(one.w) + size_t(x)];
            if (x < 3 || y < 3 || x >= one.w - 3 || y >= one.h - 3) padOk = padOk && p == 0xFF000000u;
            if (p == 0xFFFF0000u) red = true;
            if ((p >> 24) != 255 || (p & 0xFFu) != 0 || ((p >> 8) & 0xFFu) != 0) padOk = false;   // only black..red blends
        }
    CHECK(padOk && red);
    // A transparent background keeps the text's own alpha; a half-transparent colour never exceeds its alpha.
    st.background = 0;
    st.color = 0x80FFFFFFu;
    Bitmap tr;
    renderText(*f, "Hi", st, tr);
    uint32_t maxA = 0;
    for (uint32_t p : tr.px) maxA = std::max(maxA, p >> 24);
    CHECK(!tr.empty() && maxA > 100 && maxA <= 0x80);
    // Limits: lines past the cap are dropped; a width cap cuts the text there; a long line never makes a huge bitmap.
    std::string lines;
    for (int i = 0; i < 200; ++i) lines += "x\n";
    st.maxW = 1 << 14;
    st.maxH = 1 << 14;
    Bitmap many;
    renderText(*f, lines, st, many);
    Bitmap sixty4;
    std::string l64;
    for (size_t i = 0; i < kOverlayMaxLines; ++i) l64 += "x\n";
    renderText(*f, l64, st, sixty4);
    CHECK(many.h == sixty4.h);
    TextStyle cap = st;
    cap.maxW = 50;
    cap.maxH = 30;
    Bitmap cut;
    renderText(*f, std::string(500, 'W') + "\nsecond\nthird\nfourth", cap, cut);
    CHECK(!cut.empty() && cut.w <= 50 && cut.h <= 30);
    Bitmap longText;
    renderText(*f, std::string(100000, 'W'), st, longText);
    CHECK(longText.w <= (1 << 14) && longText.h <= (1 << 14));
    // a missing glyph is a visible box, not nothing
    Bitmap cjk;
    renderText(*f, "\xE4\xB8\xAD", st, cjk);
    CHECK(!cjk.empty() && std::any_of(cjk.px.begin(), cjk.px.end(), [](uint32_t p) { return (p >> 24) > 0; }));
    // controls skipped, a tab is blank space
    Bitmap ctl, plain;
    renderText(*f, "a\x01\x02" "b", st, ctl);
    renderText(*f, "ab", st, plain);
    CHECK(ctl.w == plain.w && ctl.h == plain.h);
}

// ---------------------------------------------------------------------------------------------------------------- engine
static std::vector<uint32_t> gradient(unsigned w, unsigned h)
{
    std::vector<uint32_t> v(size_t(w) * h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) v[size_t(y) * w + x] = ((x * 255 / w) << 16) | ((y * 255 / h) << 8) | ((x ^ y) & 255u);
    return v;
}

static void engineBasics()
{
    const unsigned W = 200, H = 100;
    const std::vector<uint32_t> base = gradient(W, H);
    OverlaySet set;
    set.name = "t";
    OverlayItem t;
    t.name = "frame";
    t.text = "F${frame}";
    t.anchor = Anchor::TopLeft;
    t.offsetX = 0;
    t.offsetY = 0;
    t.size = 12;
    t.padding = 0;
    t.color = 0xFFFFFFFFu;
    t.background = 0xFF000000u;
    set.items = {t};
    EngineConfig cfg;
    cfg.set = set;
    cfg.clock = [] { return std::time_t(86400 * 365); };
    OverlayEngine eng(cfg);
    CHECK(eng.prepare().empty() && eng.problems().empty());
    std::vector<uint32_t> px = base;
    FrameInfo fi;
    fi.frame = 1;
    fi.ptsNs = 0;
    eng.compose(px.data(), base.data(), W, H, fi);
    CHECK(eng.lastRects().size() == 1);
    const Rect r1 = eng.lastRects()[0];
    CHECK(r1.x == 0 && r1.y == 0 && r1.w > 0 && r1.h > 0 && r1.w < int(W) && r1.h < int(H));
    auto outsideUntouched = [&](const std::vector<uint32_t>& p, const Rect& r) {
        for (unsigned y = 0; y < H; ++y)
            for (unsigned x = 0; x < W; ++x) {
                const bool in = int(x) >= r.x && int(x) < r.x + r.w && int(y) >= r.y && int(y) < r.y + r.h;
                if (!in && p[size_t(y) * W + x] != base[size_t(y) * W + x]) return false;
            }
        return true;
    };
    CHECK(outsideUntouched(px, r1));
    bool changed = false;
    for (int y = r1.y; y < r1.y + r1.h; ++y)
        for (int x = r1.x; x < r1.x + r1.w; ++x)
            if (px[size_t(y) * W + size_t(x)] != base[size_t(y) * W + size_t(x)]) changed = true;
    CHECK(changed);
    // The high byte of every pixel is untouched.
    std::vector<uint32_t> marked = base;
    for (uint32_t& p : marked) p |= 0xAB000000u;
    std::vector<uint32_t> mpx = marked;
    eng.compose(mpx.data(), marked.data(), W, H, fi);
    CHECK(std::all_of(mpx.begin(), mpx.end(), [](uint32_t p) { return (p >> 24) == 0xAB; }));
    // A frame number with more digits is a wider rectangle; the rectangle the first one covered is restored where the new one does not reach.
    fi.frame = 1000000;
    eng.compose(px.data(), base.data(), W, H, fi);
    const Rect r2 = eng.lastRects()[0];
    CHECK(r2.w > r1.w && outsideUntouched(px, r2));
    fi.frame = 1;
    eng.compose(px.data(), base.data(), W, H, fi);
    const Rect r3 = eng.lastRects()[0];
    CHECK(r3 == r1 && outsideUntouched(px, r3));
    std::vector<uint32_t> again = base;
    OverlayEngine eng2(cfg);
    eng2.prepare();
    eng2.compose(again.data(), base.data(), W, H, fi);
    CHECK(again == px);   // restoring left exactly what a fresh engine draws
    // Different picture size mid-session: no stale rectangles, no out-of-range write.
    const std::vector<uint32_t> small = gradient(50, 40);
    std::vector<uint32_t> spx = small;
    eng.compose(spx.data(), small.data(), 50, 40, fi);
    CHECK(eng.lastRects().size() <= 1 && (eng.lastRects().empty() || (eng.lastRects()[0].x + eng.lastRects()[0].w <= 50 && eng.lastRects()[0].y + eng.lastRects()[0].h <= 40)));
    // Disabled items and nothing at all leave the picture identical.
    OverlaySet off = set;
    off.items[0].enabled = false;
    EngineConfig c2;
    c2.set = off;
    OverlayEngine e3(c2);
    e3.prepare();
    std::vector<uint32_t> p3 = base;
    e3.compose(p3.data(), base.data(), W, H, fi);
    CHECK(p3 == base && e3.lastRects().empty());
    OverlayEngine e4((EngineConfig()));
    e4.prepare();
    p3 = base;
    e4.compose(p3.data(), base.data(), W, H, fi);
    CHECK(p3 == base);
    // Anchored at the bottom right with a margin: the rectangle is where placeItem puts it, inside the picture.
    OverlaySet br = set;
    br.items[0].anchor = Anchor::BottomRight;
    br.items[0].offsetX = 5;
    br.items[0].offsetY = 10;
    EngineConfig c5;
    c5.set = br;
    OverlayEngine e5(c5);
    e5.prepare();
    p3 = base;
    e5.compose(p3.data(), base.data(), W, H, fi);
    const Rect r5 = e5.lastRects()[0];
    CHECK(r5.x + r5.w == int(W) - 10 && r5.y + r5.h == int(H) - 10);
    CHECK(outsideUntouched(p3, r5));
    // Stats and the variable sources: built-ins from the engine, app values, statics, the watched file's, unknown literal.
    OverlaySet vs;
    vs.values = {{"team", "Red"}};
    OverlayItem v;
    v.text = "${team} ${fps} ${nope} ${frame}";
    v.size = 20;
    vs.items = {v};
    EngineConfig c6;
    c6.set = vs;
    c6.values = std::make_shared<OverlayValues>();
    c6.values->setApp("fps", "59.9");
    OverlayEngine e6(c6);
    e6.prepare();
    std::string val;
    CHECK(e6.values()->lookup("team", val) && val == "Red" && e6.values()->lookup("fps", val) && val == "59.9" && !e6.values()->lookup("frame", val));
    p3 = base;
    e6.compose(p3.data(), base.data(), W, H, fi);
    CHECK(e6.lastRects().size() == 1);
    // A set that names a missing image and a font that is not one: the item is left out, the others still draw, the problems are named.
    OverlaySet ps;
    OverlayItem bad;
    bad.kind = OverlayKind::Image;
    bad.image = "/definitely/not/here.png";
    OverlayItem badFont = t;
    badFont.font = "/definitely/not/here.ttf";
    ps.items = {bad, badFont};
    EngineConfig c7;
    c7.set = ps;
    OverlayEngine e7(c7);
    const std::vector<std::string> pr = e7.prepare();
    CHECK(pr.size() == 2);
    p3 = base;
    e7.compose(p3.data(), base.data(), W, H, fi);
    CHECK(e7.lastRects().size() == 1);   // the text still draws (in the bundled font); the image is skipped
    CHECK(e7.cost().frames == 1);
}

static void engineImages()
{
    const fs::path dir = vj::rectest::makeTestDir("ovl_eng_img");
    const std::string gif = makeGif(4, 4, {0, 1}, {30, 20});   // red 300 ms, blue 200 ms
    writeFile(dir / "a.gif", gif);
    const unsigned W = 100, H = 100;
    const std::vector<uint32_t> base(size_t(W) * H, 0x00202020u);
    OverlaySet set;
    OverlayItem im;
    im.kind = OverlayKind::Image;
    im.image = (dir / "a.gif").string();
    im.anchor = Anchor::TopLeft;
    im.offsetX = 10;
    im.offsetY = 10;
    im.size = 20;
    im.padding = 0;
    im.background = 0;
    set.items = {im};
    EngineConfig cfg;
    cfg.set = set;
    OverlayEngine eng(cfg);
    CHECK(eng.prepare().empty());
    const int64_t ms = 1000000;
    auto colorAt = [&](int64_t pts) {
        std::vector<uint32_t> px = base;
        FrameInfo fi;
        fi.frame = 1;
        fi.ptsNs = pts;
        eng.compose(px.data(), base.data(), W, H, fi);
        return px[size_t(20) * W + 20];   // inside the 20 x 20 image at (10, 10)
    };
    CHECK(colorAt(0) == 0x00FF0000u && colorAt(299 * ms) == 0x00FF0000u && colorAt(300 * ms) == 0x000000FFu && colorAt(499 * ms) == 0x000000FFu);
    CHECK(colorAt(500 * ms) == 0x00FF0000u);
    CHECK(colorAt(0) == colorAt(0));   // deterministic
    // The picture is 20 x 20 at (10, 10) and nothing else changes.
    std::vector<uint32_t> px = base;
    FrameInfo fi;
    eng.compose(px.data(), base.data(), W, H, fi);
    const Rect r = eng.lastRects()[0];
    CHECK(r == (Rect{10, 10, 20, 20}));
    int changed = 0;
    for (size_t i = 0; i < px.size(); ++i)
        if (px[i] != base[i]) ++changed;
    CHECK(changed == 400);
    // Opacity: half opacity over the grey is a blend, never the pure colour.
    OverlaySet half = set;
    half.items[0].opacity = 50;
    EngineConfig c2;
    c2.set = half;
    OverlayEngine e2(c2);
    e2.prepare();
    px = base;
    e2.compose(px.data(), base.data(), W, H, fi);
    CHECK(px[size_t(20) * W + 20] == blendOntoFrame(0x00202020u, 0xFFFF0000u, unsigned(std::lround(50 * 255 / 100.0))));
}

// ---------------------------------------------------------------------------------------------------------------- editor logic
static void editor()
{
    OverlayEditor ed;
    OverlaySet s;
    s.name = "Mine";
    ed.begin(s, true);
    CHECK(ed.open && ed.isNew && ed.original.empty() && ed.selected == -1);
    const uint64_t r0 = ed.rev;
    CHECK(ed.addItem(OverlayKind::Text) == 0 && ed.addItem(OverlayKind::Stats) == 1 && ed.addItem(OverlayKind::Image) == 2 && ed.addItem(OverlayKind::Text) == 3);
    CHECK(ed.set.items[0].name == "Text 1" && ed.set.items[3].name == "Text 2" && ed.set.items[1].stats.size() == 3 && ed.set.items[2].background == 0);
    CHECK(ed.rev > r0 && ed.selected == 3);
    CHECK(ed.moveItem(3, -1) && ed.set.items[2].name == "Text 2" && ed.selected == 2 && !ed.moveItem(0, -1) && !ed.moveItem(3, 1) && !ed.moveItem(9, -1));
    CHECK(ed.duplicateItem(0) == 1 && ed.set.items.size() == 5 && ed.set.items[1].name == "Text 1 copy" && ed.selected == 1);
    CHECK(ed.removeItem(1) && ed.set.items.size() == 4 && ed.selected == 1 && !ed.removeItem(7) && !ed.removeItem(-1));
    while (ed.set.items.size() < kOverlayMaxItems) CHECK(ed.addItem(OverlayKind::Text) >= 0);
    CHECK(ed.addItem(OverlayKind::Text) == -1 && ed.duplicateItem(0) == -1 && ed.set.items.size() == kOverlayMaxItems);
    ed.set.items.resize(2);
    // values
    CHECK(ed.setValue("score", "10") && ed.setValue("score", "11") && ed.set.values.size() == 1 && ed.set.values[0].second == "11");
    CHECK(!ed.setValue("frame", "x") && !ed.setValue("bad name", "x") && !ed.setValue("", "x"));
    CHECK(ed.removeValue(0) && !ed.removeValue(0));
    for (size_t i = 0; i < kOverlayMaxValues; ++i) CHECK(ed.setValue("v" + std::to_string(i), "1"));
    CHECK(!ed.setValue("one_more", "1"));
    // stats
    CHECK(ed.toggleStat(1, "crc") && ed.set.items[1].stats.back() == "crc" && ed.toggleStat(1, "crc") && ed.set.items[1].stats.size() == 3);
    CHECK(!ed.toggleStat(1, "nope") && !ed.toggleStat(5, "fps"));
    // problems
    ed.set.name = "a.b";
    ed.set.items[0].text = "${frame} ${missing}";
    const std::vector<std::string> pr = ed.problems();
    CHECK(pr.size() >= 2 && pr[0].find("dot") != std::string::npos);
    ed.set.name = "ok";
    ed.set.items.resize(1);
    CHECK(ed.problems().size() == 1);   // only the unknown ${missing}
    ed.close();
    CHECK(!ed.open && ed.set.items.empty());
}

static void preview()
{
    OverlaySet s;
    OverlayItem t;
    t.text = "${title} F${frame} ${fps}";
    t.anchor = Anchor::TopLeft;
    t.offsetX = 0;
    t.offsetY = 0;
    t.background = 0xFFFF00FFu;
    s.items = {t};
    std::vector<std::string> notes;
    const Bitmap a = renderOverlayPreview(s, 2, notes);
    CHECK(a.w == 652 && a.h == 480 && notes.empty());
    CHECK(a.px[0] == 0xFFFF00FFu);   // the corner is the item's background
    CHECK((a.px[size_t(a.h - 1) * size_t(a.w) + size_t(a.w - 1)] >> 24) == 255);
    OverlaySet none;
    const Bitmap b = renderOverlayPreview(none, 2, notes);
    CHECK(b.px[0] != 0xFFFF00FFu && b.w == 652);
    OverlayItem im;
    im.kind = OverlayKind::Image;
    im.image = "/definitely/not/here.png";
    s.items.push_back(im);
    renderOverlayPreview(s, 1, notes);
    CHECK(notes.size() == 1);
    // the same set, the same sample: the same picture
    std::vector<std::string> n2;
    CHECK(renderOverlayPreview(s, 2, n2).px == renderOverlayPreview(s, 2, n2).px);
}

int main()
{
    substitution();
    layout();
    blend();
    watchedFile();
    store();
    images();
    fontAndText();
    engineBasics();
    engineImages();
    editor();
    preview();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_overlay_unit: all checks passed\n");
    return 0;
}
