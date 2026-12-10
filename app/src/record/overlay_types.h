// Recording overlays (#1272): the data model.  An overlay SET is a list of items (text, stats, images) drawn over the recorded or
// streamed picture, plus the set's own variables.  Nothing here touches a file or a thread; the store (overlay_store.h) keeps sets in
// <data folder>/recording-overlays.ini, the engine (overlay_engine.h) draws them on the Recorder's writer thread.
//
// Pixels: XRGB8888 frames are uint32_t 0x00RRGGBB (the high byte is never touched).  Overlay bitmaps are STRAIGHT (not premultiplied)
// alpha, 0xAARRGGBB, and colours in a set are the same: 0xAARRGGBB.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace vj::rec {

// Every limit is here, so the store, the editor, the engine and the tests agree.
constexpr size_t kOverlayMaxSets = 64;
constexpr size_t kOverlayMaxItems = 32;
constexpr size_t kOverlayMaxValues = 128;          // static variables per set; the watched file has its own cap below
constexpr size_t kOverlayMaxNameBytes = 48;        // set names, variable names
constexpr size_t kOverlayMaxValueBytes = 512;      // one variable's value
constexpr size_t kOverlayMaxTemplateBytes = 2048;  // an item's text before substitution
constexpr size_t kOverlayMaxTextBytes = 4096;      // an item's text after substitution
constexpr size_t kOverlayMaxLines = 64;
constexpr size_t kOverlayMaxPathBytes = 1024;
constexpr size_t kOverlayStoreMaxBytes = 1u << 20; // recording-overlays.ini larger than this is not read
constexpr size_t kWatchMaxBytes = 64u << 10;       // the watched file: larger is ignored
constexpr size_t kWatchMaxEntries = 256;
// What the images and fonts of ONE set may hold in memory together (decoded pixels, font bytes with their padding).  Items that would go over
// are left out with a plain message; identical files are shared between items, and count once.
constexpr uint64_t kOverlaySetAssetBudget = 192ull << 20;
// Resized frames of animated images kept so a loop does not resize again (the writer thread); over this, frames are resized when shown.
constexpr uint64_t kOverlayScaledCacheBudget = 48ull << 20;
constexpr uint64_t kOverlayRenderedBudget = 128ull << 20;   // every item's finished picture together (each is at most the output's size)
constexpr unsigned kOverlayMaxOutputSide = 8192;   // the recorded picture, after the overlay's upscale
constexpr uint64_t kOverlayMaxOutputPixels = 16ull << 20;

enum class OverlayKind { Text, Stats, Image };

// 3x3 grid, row by row.
enum class Anchor { TopLeft, Top, TopRight, Left, Center, Right, BottomLeft, Bottom, BottomRight };

struct OverlayItem {
    std::string name;                    // what the editor lists it as
    OverlayKind kind = OverlayKind::Text;
    bool enabled = true;
    Anchor anchor = Anchor::BottomLeft;
    // Offset from the anchor, in percent of the output's width (x) and height (y).  At an edge anchor a positive offset moves the item
    // INTO the picture (a margin); on the centre line it moves right / down.
    double offsetX = 2.0, offsetY = 2.0;
    double size = 5.0;                   // percent of the output's height: a text item's font size (em), an image's height
    std::string text = "${frame}";       // Text: with ${name} variables
    std::vector<std::string> stats;      // Stats: variable names, one line each (overlayStatNames())
    std::string image;                   // Image: a PNG, JPEG, GIF or SVG file
    std::string font;                    // "" = the bundled font, else a TrueType file
    uint32_t color = 0xFFFFFFFFu;        // text colour (AARRGGBB)
    uint32_t background = 0x80000000u;   // background behind the text or image (AARRGGBB; alpha 0 = none)
    double padding = 0.6;                // percent of the output's height, around the content
    double opacity = 100.0;              // percent: the whole item
};

struct OverlaySet {
    std::string name;
    std::vector<OverlayItem> items;
    std::vector<std::pair<std::string, std::string>> values;   // the set's static variables, in order
    std::string watchFile;                                     // "" = none: key=value lines the item text can read (overlay_vars.h)
};

const char* anchorKey(Anchor a);                         // "top-left" ...
bool parseAnchor(const std::string& s, Anchor& out);
const char* kindKey(OverlayKind k);                      // "text" "stats" "image"
bool parseKind(const std::string& s, OverlayKind& out);

// The built-in variables (overlay_vars.h): name, what it is.  The Stats item picks from this list.
struct OverlayVarInfo {
    const char* name;
    const char* what;
};
const std::vector<OverlayVarInfo>& overlayBuiltinVars();
bool isBuiltinVar(const std::string& name);

// The text a Stats item draws: "name: ${name}" per selected value.
std::string statsTemplate(const std::vector<std::string>& names);

// The set as the engine will use it: every number in range and finite, strings within their limits and valid UTF-8, counts capped,
// a Stats item's names known, names that shadow a built-in dropped from the values.  Idempotent.
OverlaySet sanitizedSet(OverlaySet s);

// Plain sentences for the editor, one per problem; "" entries never.  Warnings (a name that will stay literal) and errors (a file the
// engine cannot use) are mixed: the editor lists them all.  Reads nothing from disk: `fileProblems` is the engine's answer.
// The sentence shown when a preset that scales smoothly meets an overlay (the overlay's picture is enlarged without smoothing instead).
std::string overlaySmoothNote(const std::string& presetName);

// One line for a toast: the first of `notes` ("Overlay: ...") and how many more there are; "" for none.
std::string overlayToastText(const std::vector<std::string>& notes);

std::vector<std::string> overlayWarnings(const OverlaySet& s);

}  // namespace vj::rec
