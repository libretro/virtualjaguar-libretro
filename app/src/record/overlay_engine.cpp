#include "record/overlay_engine.h"

#include "record/overlay_text.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

namespace vj::rec {

namespace {

std::string hms(int64_t ns, bool millis)
{
    const int64_t ms = std::max<int64_t>(ns, 0) / 1000000;
    const int64_t s = ms / 1000;
    char buf[48];
    if (millis) std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld.%03lld", (long long)(s / 3600), (long long)(s / 60 % 60), (long long)(s % 60), (long long)(ms % 1000));
    else std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", (long long)(s / 3600), (long long)(s / 60 % 60), (long long)(s % 60));
    return buf;
}

std::string wall(std::time_t t, const char* fmt)
{
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[48];
    return std::strftime(buf, sizeof buf, fmt, &tmv) ? std::string(buf) : std::string();
}

}  // namespace

OverlayEngine::OverlayEngine(EngineConfig cfg) : cfg_(std::move(cfg))
{
    cfg_.set = sanitizedSet(std::move(cfg_.set));
    values_ = cfg_.values ? cfg_.values : std::make_shared<OverlayValues>();
}

OverlayEngine::~OverlayEngine()
{
    if (watcher_) watcher_->stop();
}

void OverlayEngine::note(const std::string& problem)
{
    std::lock_guard<std::mutex> lk(pm_);
    if (std::find(problems_.begin(), problems_.end(), problem) == problems_.end() && problems_.size() < 64) problems_.push_back(problem);
}

std::vector<std::string> OverlayEngine::problems() const
{
    std::lock_guard<std::mutex> lk(pm_);
    return problems_;
}

namespace {

std::string budgetText(uint64_t b) { return b >= (1u << 20) ? std::to_string(b >> 20) + " MiB" : std::to_string(b >> 10) + " KiB"; }

uint64_t imageBytes(const ImageAsset& a)
{
    uint64_t n = a.isSvg() ? a.svgBytes : 0;
    for (const Bitmap& f : a.frames) n += uint64_t(f.px.size()) * 4;
    return n;
}

}  // namespace

std::vector<std::string> OverlayEngine::prepare()
{
    values_->setStatics(cfg_.set.values);
    items_.clear();
    assetBytes_ = 0;
    // Identical files are loaded once and shared: items naming the same image or font cost one copy.
    std::map<std::string, std::shared_ptr<ImageAsset>> images;
    std::map<std::string, std::shared_ptr<FontFace>> fonts;
    std::string bundledErr;
    for (size_t i = 0; i < cfg_.set.items.size(); ++i) {
        Item m;
        m.it = cfg_.set.items[i];
        const std::string who = "Item " + std::to_string(i + 1) + (m.it.name.empty() ? "" : " (" + m.it.name + ")") + ": ";
        if (m.it.enabled) {
            if (m.it.kind == OverlayKind::Image) {
                if (m.it.image.empty()) {
                    m.usable = false;
                    note(who + "no image file chosen.");
                } else if (images.count(m.it.image)) {
                    m.image = images[m.it.image];
                } else {
                    auto a = std::make_shared<ImageAsset>();
                    std::string err;
                    if (!loadImageFile(m.it.image, *a, err)) {
                        m.usable = false;
                        note(who + err);
                    } else if (assetBytes_ + imageBytes(*a) > cfg_.assetBudget) {
                        m.usable = false;
                        note(who + "left out: the images and fonts of this set would need more than " + budgetText(cfg_.assetBudget) + " of memory.");
                    } else {
                        assetBytes_ += imageBytes(*a);
                        images[m.it.image] = a;
                        m.image = a;
                    }
                }
            } else {
                const std::string key = m.it.font;   // "" = the bundled font
                auto f = fonts.find(key);
                if (f != fonts.end()) {
                    m.font = f->second;
                } else {
                    std::shared_ptr<FontFace> face;
                    if (!key.empty()) {
                        std::string err;
                        std::unique_ptr<FontFace> u = FontFace::fromFile(key, err);
                        if (!u) note(who + err + " The bundled font is used instead.");
                        else if (assetBytes_ + u->retainedBytes() > cfg_.assetBudget) note(who + "the font was left out (memory budget). The bundled font is used instead.");
                        else {
                            if (u->unsafeGlyphCount()) note(who + std::to_string(u->unsafeGlyphCount()) + " glyph(s) of this font are not usable and are drawn as boxes.");
                            assetBytes_ += u->retainedBytes();   // the whole padded copy the face keeps, not only the padding
                            face = std::move(u);
                        }
                    }
                    if (!face) {
                        auto bf = fonts.find("");
                        if (bf != fonts.end()) face = bf->second;
                        else face = FontFace::bundled();
                        fonts[""] = face;
                    }
                    fonts[key] = face;
                    m.font = face;
                }
                if (!m.font) m.usable = false;
            }
        }
        items_.push_back(std::move(m));
    }
    if (!cfg_.set.watchFile.empty()) {
        watcher_.reset(new ValueWatcher(cfg_.set.watchFile, values_));
        watcher_->pollOnce();   // the first pictures already have the file's values
        watcher_->start();
    }
    return problems();
}

void OverlayEngine::warm(unsigned w, unsigned h)
{
    if (w == 0 || h == 0 || w > kOverlayMaxOutputSide || h > kOverlayMaxOutputSide || uint64_t(w) * h > kOverlayMaxOutputPixels) return;
    FrameInfo fi;
    fi.frame = 1;
    fi.ptsNs = 0;
    lastW_ = w;
    lastH_ = h;
    prev_.clear();
    for (Item& m : items_) {
        m.key.clear();
        m.bmp = Bitmap();
        m.frameCache.clear();
        m.cacheSig.clear();
    }
    cacheBytes_ = 0;
    renderedBytes_ = 0;
    for (Item& m : items_) {
        if (!m.it.enabled || !m.usable) continue;
        try {
            refresh(m, int(w), int(h), fi);
            if (m.it.kind == OverlayKind::Image && m.image && m.image->animated()) {   // the rest of the loop, while the cache has room
                int64_t t = 0;
                for (size_t f = 0; f + 1 < m.image->frames.size(); ++f) {
                    t += m.image->delayMs[f];
                    FrameInfo g = fi;
                    g.ptsNs = t * 1000000;
                    refresh(m, int(w), int(h), g);
                }
                m.key.clear();   // the first compose() starts at the first frame again (from the cache when it fitted)
            }
        } catch (const std::bad_alloc&) {
            note("Item \"" + m.it.name + "\": not enough memory to prepare it.");
            m.usable = false;
        }
    }
}

unsigned OverlayEngine::scaleFor(unsigned w, unsigned h)
{
    const unsigned k = cfg_.scaleRule ? cfg_.scaleRule(w, h) : 1;
    return std::max(1u, k);
}

bool OverlayEngine::lookup(const std::string& name, const FrameInfo& fi, std::string& out) const
{
    if (name == "frame") out = std::to_string(fi.frame);
    else if (name == "time") out = hms(fi.ptsNs, false);
    else if (name == "time.ms") out = hms(fi.ptsNs, true);
    else if (name == "dropped") out = std::to_string(fi.dropped);
    else if (name == "date" || name == "clock") out = wall(cfg_.clock ? cfg_.clock() : std::time(nullptr), name == "date" ? "%Y-%m-%d" : "%H:%M:%S");
    else return values_->lookup(name, out);
    return true;
}

void OverlayEngine::refresh(Item& m, int w, int h, const FrameInfo& fi)
{
    const OverlayItem& it = m.it;
    const int pad = percentPx(it.padding, h);
    if (it.kind != OverlayKind::Image) {
        const std::string text = it.kind == OverlayKind::Stats ? statsTemplate(it.stats) : it.text;
        const std::string resolved = substituteVars(text, [&](const std::string& n, std::string& v) { return lookup(n, fi, v); });
        // An em taller than the picture cannot be shown: the size is capped at the output's height (and the font's own limit).
        const int em = std::max(1, std::min({percentPx(it.size, h, 4), h, kFontMaxEm}));
        const std::string key = resolved + '\0' + std::to_string(em) + ':' + std::to_string(pad);
        if (key != m.key) {
            TextStyle st;
            st.emPx = em;
            st.padPx = pad;
            st.color = it.color;
            st.background = it.background;
            st.maxW = w;
            st.maxH = h;
            Bitmap b;
            renderText(*m.font, resolved, st, b);
            if (!setRendered(m, std::move(b))) return;
            m.key = key;
        }
        return;
    }
    const ImageAsset& a = *m.image;
    const size_t fr = frameIndexAt(a, fi.ptsNs);
    const int dh = std::max(1, std::min(percentPx(it.size, h, 1), kImageMaxSide));
    const int dw = std::max(1, std::min<int>(int(std::lround(double(dh) * double(a.w) / double(std::max(a.h, 1)))), kImageMaxSide));
    const std::string sig = std::to_string(dw) + 'x' + std::to_string(dh) + '|' + std::to_string(pad);
    const std::string key = std::to_string(fr) + '|' + sig;
    if (key == m.key) return;
    if (sig != m.cacheSig) {   // another size: the cached frames are no use
        for (auto& kv : m.frameCache) cacheBytes_ -= uint64_t(kv.second.px.size()) * 4;
        m.frameCache.clear();
        m.cacheSig = sig;
    }
    m.key = key;
    auto cached = m.frameCache.find(fr);
    if (cached != m.frameCache.end()) {
        Bitmap b = cached->second;
        setRendered(m, std::move(b));
        return;
    }
    renderedBytes_ -= uint64_t(m.bmp.px.size()) * 4;
    m.bmp = Bitmap();
    const long long bw = (long long)dw + 2LL * pad, bh = (long long)dh + 2LL * pad;
    if (uint64_t(bw) * uint64_t(bh) > kOverlayMaxOutputPixels) {
        note("Item \"" + it.name + "\": the image would be too big at this size.");
        return;
    }
    Bitmap pic;
    bool ok = true;
    if (a.isSvg()) ok = rasterizeSvg(a, dw, dh, pic);
    else resizeBitmap(a.frames[fr], dw, dh, pic);
    if (!ok) {
        note("Item \"" + it.name + "\": the SVG could not be drawn at this size (too detailed, or its numbers are out of range).");
        return;
    }
    if (renderedBytes_ + uint64_t(bw) * uint64_t(bh) * 4 > cfg_.renderedBudget) {   // refuse before allocating it
        m.usable = false;
        m.key.clear();
        note("Item \"" + it.name + "\" was left out: the pictures of all the items together would need more than " + budgetText(cfg_.renderedBudget) + " of memory at this size.");
        return;
    }
    Bitmap fin;
    fin.reset(int(bw), int(bh), it.background);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            uint32_t& d = fin.px[size_t(y + pad) * size_t(bw) + size_t(x + pad)];
            d = overStraight(d, pic.px[size_t(y) * size_t(dw) + size_t(x)]);
        }
    const uint64_t bytes = uint64_t(fin.px.size()) * 4;
    if (a.animated() && cacheBytes_ + bytes <= cfg_.scaledCacheBudget) {
        m.frameCache[fr] = fin;
        cacheBytes_ += bytes;
    }
    setRendered(m, std::move(fin));
}

bool OverlayEngine::setRendered(Item& m, Bitmap&& b)
{
    const uint64_t old = uint64_t(m.bmp.px.size()) * 4, now = uint64_t(b.px.size()) * 4;
    if (renderedBytes_ - old + now > cfg_.renderedBudget) {
        renderedBytes_ -= old;
        m.bmp = Bitmap();
        m.usable = false;
        m.key.clear();
        note("Item \"" + m.it.name + "\" was left out: the pictures of all the items together would need more than " + budgetText(cfg_.renderedBudget) + " of memory at this size.");
        return false;
    }
    renderedBytes_ = renderedBytes_ - old + now;
    m.bmp = std::move(b);
    return true;
}

bool OverlayEngine::drawItem(Item& m, uint32_t* px, int w, int h, const FrameInfo& fi)
{
    const OverlayItem& it = m.it;
    refresh(m, w, h, fi);
    if (m.bmp.empty()) return false;
    const Rect r = placeItem(it.anchor, it.offsetX, it.offsetY, m.bmp.w, m.bmp.h, w, h);
    const Rect c = clipTo(r, w, h);
    if (c.empty()) return false;
    blitOntoFrame(px, w, h, m.bmp, r.x, r.y, unsigned(std::lround(it.opacity * 255.0 / 100.0)));
    prev_.push_back(c);
    return true;
}

void OverlayEngine::compose(uint32_t* px, const uint32_t* base, unsigned w, unsigned h, const FrameInfo& fi)
{
    if (!px || !base || w == 0 || h == 0) return;
    const auto t0 = std::chrono::steady_clock::now();
    if (w != lastW_ || h != lastH_) {   // a different picture size: nothing drawn before applies
        prev_.clear();
        for (Item& m : items_) {
            m.key.clear();
            m.bmp = Bitmap();
            m.frameCache.clear();
            m.cacheSig.clear();
        }
        cacheBytes_ = 0;
        renderedBytes_ = 0;
        lastW_ = w;
        lastH_ = h;
    }
    for (const Rect& r : prev_)   // back to the clean picture
        for (int y = r.y; y < r.y + r.h; ++y) {
            const size_t o = size_t(y) * w + size_t(r.x);
            std::memcpy(px + o, base + o, size_t(r.w) * sizeof(uint32_t));
        }
    prev_.clear();
    for (Item& m : items_)
        if (m.it.enabled && m.usable) drawItem(m, px, int(w), int(h), fi);
    const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    frames_.fetch_add(1, std::memory_order_relaxed);
    totalNs_.fetch_add(ns, std::memory_order_relaxed);
    uint64_t mx = maxNs_.load(std::memory_order_relaxed);
    while (ns > mx && !maxNs_.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {
    }
}

OverlayEngine::Cost OverlayEngine::cost() const
{
    Cost c;
    c.frames = frames_.load(std::memory_order_relaxed);
    if (c.frames) c.avgUs = double(totalNs_.load(std::memory_order_relaxed)) / double(c.frames) / 1000.0;
    c.maxUs = double(maxNs_.load(std::memory_order_relaxed)) / 1000.0;
    return c;
}

}  // namespace vj::rec
