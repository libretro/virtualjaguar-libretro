#include "record/stream_pacer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vj::rec {

namespace {
constexpr size_t kMaxPending = 240;   // pictures kept while the audio they wait for is unplayed: bounds memory when audio never comes
}

StreamPacer::StreamPacer(const PacerConfig& c) : cfg_(c)
{
    if (cfg_.fps <= 0) cfg_.fps = 60;
    if (cfg_.sampleRate == 0) cfg_.sampleRate = 48000;
    if (cfg_.prebufferSamples <= 0) cfg_.prebufferSamples = int64_t(cfg_.sampleRate) * 60 / 1000;
    if (cfg_.highWaterSamples <= cfg_.prebufferSamples) cfg_.highWaterSamples = std::max<int64_t>(cfg_.prebufferSamples * 2, int64_t(cfg_.sampleRate) / 4);
}

int64_t StreamPacer::slotNs(int64_t k) const { return std::llround(double(k) * 1e9 / cfg_.fps); }
int64_t StreamPacer::audioTarget(int64_t k) const { return std::llround(double(k) * cfg_.sampleRate / cfg_.fps); }

void StreamPacer::pushVideo(int64_t nowNs, const uint32_t* px, size_t count)
{
    if (!started_) {
        started_ = true;
        t0_ = nowNs;
    }
    lastInputNs_ = nowNs;
    Pending p;
    p.pic = std::make_shared<const std::vector<uint32_t>>(px, px + count);
    p.audioEnd = writePos_;
    pending_.push_back(std::move(p));
    while (pending_.size() > kMaxPending) {
        pending_.pop_front();
        ++st_.pictureDrops;
    }
}

void StreamPacer::pushAudio(int64_t nowNs, const int16_t* stereo, size_t frames)
{
    if (frames == 0) return;
    lastInputNs_ = nowNs;
    if (head_ > (1u << 16) && head_ * 2 > fifo_.size()) {   // compact: the consumed front is dead weight
        fifo_.erase(fifo_.begin(), fifo_.begin() + (std::ptrdiff_t)head_);
        head_ = 0;
    }
    fifo_.insert(fifo_.end(), stereo, stereo + frames * 2);
    writePos_ += (int64_t)frames;
}

void StreamPacer::tick(int64_t nowNs, PacerSink& sink)
{
    if (!started_) return;
    for (;;) {
        const int64_t due = t0_ + slotNs(nextSlot_);
        if (due > nowNs) break;
        if (nowNs - due > cfg_.maxCatchupNs) {   // the caller fell far behind: do not burst, move the clock on to the present
            const int64_t k = (int64_t)std::floor(double(nowNs - t0_) * cfg_.fps / 1e9);
            if (k > nextSlot_) {
                st_.skippedSlots += uint64_t(k - nextSlot_);
                nextSlot_ = k;
                continue;
            }
        }
        emitSlot(nextSlot_, sink);
        ++nextSlot_;
    }
}

void StreamPacer::emitSlot(int64_t k, PacerSink& sink)
{
    const int64_t need = std::max<int64_t>(audioTarget(k + 1) - audioOut_, 0);
    int64_t avail = writePos_ - readPos_;
    if (!playing_ && avail >= cfg_.prebufferSamples) playing_ = true;

    std::vector<int16_t> chunk((size_t)need * 2, 0);
    bool silent = true;
    if (playing_) {
        if (avail > cfg_.highWaterSamples) {   // fast-forward: drop the oldest audio, down to the prebuffer
            const int64_t drop = avail - cfg_.prebufferSamples;
            head_ += (size_t)drop * 2;
            readPos_ += drop;
            st_.audioDropped += (uint64_t)drop;
            avail = cfg_.prebufferSamples;
        }
        const int64_t take = std::min(avail, need);
        if (take > 0) {
            std::memcpy(chunk.data(), fifo_.data() + head_, (size_t)take * 2 * sizeof(int16_t));
            head_ += (size_t)take * 2;
            readPos_ += take;
            silent = false;
        }
        if (take < need) {   // ran dry: the rest of the slot is silence, and playing waits for the buffer to fill again
            playing_ = false;
            ++st_.underruns;
        }
        silent = silent || take < need;
    }
    if (silent) ++st_.silentSlots;

    // The picture: the newest one whose audio is played or dropped; before any is, the first picture there is.
    Picture shown = held_;
    uint64_t consumed = 0;
    while (!pending_.empty() && pending_.front().audioEnd <= readPos_) {
        shown = pending_.front().pic;
        pending_.pop_front();
        ++consumed;
    }
    if (!shown && !pending_.empty()) {
        shown = pending_.front().pic;
        pending_.pop_front();
        consumed = 1;
    }
    if (consumed > 1) st_.pictureDrops += consumed - 1;
    const bool held = shown && shown == held_;
    if (shown) held_ = shown;
    ++st_.slots;
    if (held) ++st_.heldSlots;

    if (shown) sink.video(slotNs(k), shown, held);
    if (need > 0) sink.audio(audioOut_, std::move(chunk), silent);
    audioOut_ += need;
}

}  // namespace vj::rec
