// The overlay editor's logic (#1272), apart from any window: the working copy of a set, the edits the buttons make, the plain-language
// problems, and the preview picture.  overlay_ui.cpp draws it; the unit tests drive it.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "record/overlay_blend.h"
#include "record/overlay_types.h"

namespace vj::rec {

struct OverlayEditor {
    bool open = false;
    bool isNew = false;
    std::string original;        // the stored set being edited ("" for a new one)
    OverlaySet set;              // the working copy
    int selected = -1;           // the item the right-hand fields show
    std::vector<std::string> errors;   // what the store said when it refused a save
    uint64_t rev = 1;            // bumped by every change (the preview redraws when it moved)

    void begin(const OverlaySet& s, bool isNewSet);
    void close();
    void touch() { ++rev; }

    // Edits.  Each returns false (and changes nothing) when it cannot be done.
    int addItem(OverlayKind kind);           // appended and selected; the new index, or -1 at the limit
    bool removeItem(int i);
    bool moveItem(int i, int delta);         // -1 up, +1 down
    int duplicateItem(int i);
    bool setValue(const std::string& name, const std::string& value);   // adds or changes a static variable
    bool removeValue(size_t i);
    bool toggleStat(int item, const std::string& name);                  // a Stats item's list

    // Everything wrong or doubtful, one sentence each: the name, then overlayWarnings().
    std::vector<std::string> problems() const;
    // What stops a save (sanitizedSet would otherwise change the set silently): a value name used by two rows, a name that cannot be used.
    std::vector<std::string> saveBlockers() const;
    // The set made safe, as it would be saved.
    OverlaySet cleaned() const { return sanitizedSet(set); }
};

// Whether the preview must be drawn again: when there is no picture at all (a reopened editor starts with none, whatever the revisions say),
// or the set changed and the last draw is at least a tenth of a second old.
inline bool previewNeedsRender(uint64_t shownRev, uint64_t rev, bool haveTexture, double secondsSinceLast)
{
    return !haveTexture || (shownRev != rev && secondsSinceLast > 0.1);
}

// A sample of what the set looks like: a test picture the size of a Jaguar frame, scaled by `scale`, with the set drawn on it using
// plausible values (frame 1234, 59.9 fps...).  `notes` gets what could not be drawn (a missing image).
Bitmap renderOverlayPreview(const OverlaySet& s, unsigned scale, std::vector<std::string>& notes);

}  // namespace vj::rec
