#include "record/overlay_text.h"

#include <algorithm>

namespace vj::rec {

std::vector<uint32_t> utf8ToCodepoints(const std::string& s, size_t maxCps)
{
    std::vector<uint32_t> out;
    const size_t n = s.size();
    for (size_t i = 0; i < n && out.size() < maxCps;) {
        const unsigned char c = (unsigned char)s[i];
        auto cont = [&](size_t k) { return i + k < n && ((unsigned char)s[i + k] & 0xC0) == 0x80; };
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if (c >= 0xC2 && c <= 0xDF && cont(1)) {
            cp = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu);
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF && cont(1) && cont(2)) {
            const uint32_t v = ((c & 0x0Fu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu);
            if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) {
                cp = v;
                len = 3;
            }
        } else if (c >= 0xF0 && c <= 0xF4 && cont(1) && cont(2) && cont(3)) {
            const uint32_t v = ((c & 0x07u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu);
            if (v >= 0x10000 && v <= 0x10FFFF) {
                cp = v;
                len = 4;
            }
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

namespace {

struct Line {
    std::vector<uint32_t> cps;
    int width = 0;
};

}  // namespace

void renderText(FontFace& font, const std::string& text, const TextStyle& st, Bitmap& out)
{
    out = Bitmap();
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return;
    const int em = std::max(1, std::min(st.emPx, kFontMaxEm));
    const FontFace::VMetrics vm = font.metrics(em);
    const int lineH = std::max(1, vm.lineHeight());

    std::vector<Line> lines(1);
    for (uint32_t cp : utf8ToCodepoints(text, kOverlayMaxTextBytes)) {
        if (cp == '\n') {
            if (lines.size() >= kOverlayMaxLines) break;
            lines.emplace_back();
        } else if (cp == '\t') {
            for (int i = 0; i < 4; ++i) lines.back().cps.push_back(' ');
        } else if (cp >= 0x20 && cp != 0x7f && !(cp >= 0x80 && cp < 0xA0)) {
            lines.back().cps.push_back(cp);
        }
    }
    int maxLine = 0;
    for (Line& l : lines) {
        long long w = 0;
        for (uint32_t cp : l.cps) w += font.advance(cp, em);   // metrics only: nothing is drawn to measure
        l.width = int(std::min<long long>(w, 1 << 20));
        maxLine = std::max(maxLine, l.width);
    }
    const int pad = std::max(0, std::min(st.padPx, 1 << 12));
    const long long fullW = (long long)maxLine + 2LL * pad, fullH = (long long)lineH * (long long)lines.size() + 2LL * pad;
    const int bw = int(std::min<long long>(fullW, std::max(st.maxW, 1))), bh = int(std::min<long long>(fullH, std::max(st.maxH, 1)));
    out.reset(bw, bh, st.background);
    const uint32_t rgb = st.color & 0x00FFFFFFu, colA = st.color >> 24;
    if (colA == 0) return;
    for (size_t li = 0; li < lines.size(); ++li) {
        const int base = pad + int(li) * lineH + vm.ascent;
        if (pad + (long long)li * lineH >= bh) break;   // this line and the rest are cut off: draw none of them
        long long pen = pad;
        for (uint32_t cp : lines[li].cps) {
            if (pen >= bw) break;                       // the rest of the line is cut off
            const FontFace::Glyph& g = font.glyph(cp, em);
            const long long gx = pen + g.x0, gy = (long long)base + g.y0;
            pen += g.advance;
            if (g.cov.empty() || gx >= bw || gy >= bh || gx + g.w <= 0 || gy + g.h <= 0) continue;
            for (int y = 0; y < g.h; ++y) {
                const long long py = gy + y;
                if (py < 0 || py >= bh) continue;
                for (int x = 0; x < g.w; ++x) {
                    const long long px = gx + x;
                    if (px < 0 || px >= bw) continue;
                    const uint32_t cov = g.cov[size_t(y) * size_t(g.w) + size_t(x)];
                    if (cov == 0) continue;
                    const uint32_t a = div255(cov * colA);
                    if (a == 0) continue;
                    uint32_t& d = out.px[size_t(py) * size_t(bw) + size_t(px)];
                    d = overStraight(d, (a << 24) | rgb);
                }
            }
        }
    }
}

}  // namespace vj::rec
