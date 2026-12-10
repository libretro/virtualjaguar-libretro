// The overlay engine (#1272): draws an OverlaySet onto each picture the Recorder writes, on the Recorder's writer thread.
//
//   prepare()   UI thread, before the session: reads the fonts and image files (bounded), starts the watched-file thread.  Whatever fails
//               is left out and named in the returned sentences; the session still runs.
//   compose()   writer thread: restores the rectangles it drew last time, then for each item draws its picture, re-making the item's bitmap
//               only when what it shows changed (its resolved text; an animated image's frame) and blitting only the item's rectangle.
// Everything it shows is a function of the picture's number and time, the set, the app's values and the watched file; the wall clock appears
// only in ${date} and ${clock}.  An animated image follows the recording's timeline.
#pragma once

#include <atomic>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "record/overlay_blend.h"
#include "record/overlay_font.h"
#include "record/overlay_hook.h"
#include "record/overlay_image.h"
#include "record/overlay_layout.h"
#include "record/overlay_types.h"
#include "record/overlay_vars.h"

namespace vj::rec {

struct EngineConfig {
    OverlaySet set;                                          // made safe by sanitizedSet()
    std::function<unsigned(unsigned, unsigned)> scaleRule;   // the encoder's whole-step upscale for a w x h game picture; null = 1
    std::shared_ptr<OverlayValues> values;                   // the app's values (null: a private, empty store)
    uint64_t assetBudget = kOverlaySetAssetBudget;           // tests make these small
    uint64_t scaledCacheBudget = kOverlayScaledCacheBudget;
    uint64_t renderedBudget = kOverlayRenderedBudget;
    std::function<std::time_t()> clock;                      // for ${date} and ${clock}; null = the system's
};

class OverlayEngine : public FrameOverlay {
public:
    explicit OverlayEngine(EngineConfig cfg);
    ~OverlayEngine() override;

    std::vector<std::string> prepare();
    // Makes every item's picture for an output of w x h (the first picture's text, an image's first frame resized, an animated image's frames while
    // the cache has room) so the writer thread's first compose() at that size has nothing left to build.  Optional; a different size is built when it arrives.
    void warm(unsigned w, unsigned h);
    // Bytes held by the loaded images and fonts (what the set's budget counts).
    uint64_t assetBytes() const { return assetBytes_; }
    unsigned scaleFor(unsigned w, unsigned h) override;
    void compose(uint32_t* px, const uint32_t* base, unsigned w, unsigned h, const FrameInfo& info) override;

    std::shared_ptr<OverlayValues> values() const { return values_; }
    std::vector<std::string> problems() const;   // what prepare() said, plus what failed while drawing
    std::string watcherStatus() const { return watcher_ ? watcher_->status() : std::string(); }   // "" or why the watched file is not used
    const OverlaySet& set() const { return cfg_.set; }

    struct Cost {
        uint64_t frames = 0;
        double avgUs = 0, maxUs = 0;   // compose() wall time
    };
    Cost cost() const;
    // The rectangles the last compose() drew into (clipped to the picture), for tests and the preview.
    std::vector<Rect> lastRects() const { return prev_; }

private:
    struct Item {
        OverlayItem it;
        std::shared_ptr<FontFace> font;      // shared between items that name the same file
        std::shared_ptr<ImageAsset> image;
        bool usable = true;
        std::string key;     // what `bmp` shows
        Bitmap bmp;
        std::string cacheSig;               // the size the cached frames are for
        std::map<size_t, Bitmap> frameCache; // an animated image's finished frames at that size (within the engine's cache budget)
    };

    bool lookup(const std::string& name, const FrameInfo& fi, std::string& out) const;
    void note(const std::string& problem);
    void refresh(Item& m, int w, int h, const FrameInfo& fi);   // makes m.bmp for this picture when what it shows changed
    // Puts `b` in as m.bmp if every item's finished picture still fits the budget; otherwise leaves the item out (with a note) and returns false.
    bool setRendered(Item& m, Bitmap&& b);
    bool drawItem(Item& m, uint32_t* px, int w, int h, const FrameInfo& fi);

    EngineConfig cfg_;
    std::shared_ptr<OverlayValues> values_;
    std::unique_ptr<ValueWatcher> watcher_;
    std::vector<Item> items_;
    std::vector<Rect> prev_;
    unsigned lastW_ = 0, lastH_ = 0;
    uint64_t assetBytes_ = 0, cacheBytes_ = 0, renderedBytes_ = 0;   // renderedBytes_: the finished picture of every item (Item::bmp)
    mutable std::mutex pm_;
    std::vector<std::string> problems_;
    std::atomic<uint64_t> frames_{0};
    std::atomic<uint64_t> totalNs_{0}, maxNs_{0};
};

}  // namespace vj::rec
