// Where an overlay item goes (#1272): pure integer geometry on the output picture.  Sizes are percentages of the OUTPUT, so a set looks the
// same at any scale.
#pragma once

#include "record/overlay_types.h"

namespace vj::rec {

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool empty() const { return w <= 0 || h <= 0; }
    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
};

// pct percent of `of` pixels, rounded to the nearest, at least `minPx` (and never more than 1 << 20).
int percentPx(double pct, int of, int minPx = 0);

// The rectangle of an item that is itemW x itemH, on an outW x outH picture.  The offsets are percentages of the output's width / height
// (see OverlayItem): at an edge anchor a positive offset is a margin from that edge, on a centre line it moves right / down.  The result is
// NOT clipped: it may stick out of the picture (a negative offset moves the item the other way, partly or wholly off it) (clipTo does that).
Rect placeItem(Anchor a, double offsetXPct, double offsetYPct, int itemW, int itemH, int outW, int outH);

// The part of `r` inside 0, 0, w, h (empty when none).
Rect clipTo(const Rect& r, int w, int h);

}  // namespace vj::rec
