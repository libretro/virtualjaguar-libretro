#include "record/overlay_layout.h"

#include <algorithm>
#include <cmath>

namespace vj::rec {

int percentPx(double pct, int of, int minPx)
{
    if (!std::isfinite(pct)) return minPx;
    const double v = std::floor(pct * double(of) / 100.0 + 0.5);
    return int(std::max<double>(minPx, std::min<double>(v, double(1 << 20))));
}

// Like percentPx but keeps the sign: a negative offset moves the item the other way (out of the picture at an edge).
static int signedPercentPx(double pct, int of)
{
    if (!std::isfinite(pct)) return 0;
    const double v = std::floor(pct * double(of) / 100.0 + 0.5);
    return int(std::max<double>(-double(1 << 20), std::min<double>(v, double(1 << 20))));
}

Rect placeItem(Anchor a, double offsetXPct, double offsetYPct, int itemW, int itemH, int outW, int outH)
{
    const int col = int(a) % 3, row = int(a) / 3;
    const int mx = signedPercentPx(offsetXPct, outW), my = signedPercentPx(offsetYPct, outH);
    Rect r;
    r.w = itemW;
    r.h = itemH;
    r.x = col == 0 ? mx : col == 1 ? (outW - itemW) / 2 + mx : outW - itemW - mx;
    r.y = row == 0 ? my : row == 1 ? (outH - itemH) / 2 + my : outH - itemH - my;
    return r;
}

Rect clipTo(const Rect& r, int w, int h)
{
    const long long x0 = std::max<long long>(r.x, 0), y0 = std::max<long long>(r.y, 0);
    const long long x1 = std::min<long long>((long long)r.x + r.w, w), y1 = std::min<long long>((long long)r.y + r.h, h);
    if (x1 <= x0 || y1 <= y0) return Rect();
    Rect o;
    o.x = int(x0);
    o.y = int(y0);
    o.w = int(x1 - x0);
    o.h = int(y1 - y0);
    return o;
}

}  // namespace vj::rec
