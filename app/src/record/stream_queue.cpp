#include "record/stream_queue.h"

#include <chrono>
#include <utility>

namespace vj::rec {

void SendQueue::shedKindLocked(bool video)
{
    auto it = q_.begin();
    while (it != q_.end() && it->isVideo != video) ++it;   // the oldest of that kind
    if (it == q_.end()) return;
    if (video) {
        --videos_;
        videoBytes_ -= bytesOf(*it);
        droppedVideo_.fetch_add(1, std::memory_order_relaxed);
    } else {
        audioFrames_ -= it->pcm.size() / 2;
        droppedAudio_.fetch_add(1, std::memory_order_relaxed);
        droppedAudioFrames_.fetch_add(it->pcm.size() / 2, std::memory_order_relaxed);
    }
    q_.erase(it);
}

void SendQueue::shedLocked()
{
    while (maxVideo_ > 0 && videos_ > maxVideo_) shedKindLocked(true);
    while (maxVideoBytes_ > 0 && videoBytes_ > maxVideoBytes_ && videos_ > 1) shedKindLocked(true);
    // (the newest chunk always stays: one chunk longer than the limit is sent, not shed into nothing)
    while (maxAudioFrames_ > 0 && audioFrames_ > maxAudioFrames_) {
        size_t chunks = 0;
        for (const StreamItem& i : q_) chunks += i.isVideo ? 0 : 1;
        if (chunks <= 1) break;
        shedKindLocked(false);
    }
    while (q_.size() > max_) shedKindLocked(videos_ > 0);
}

void SendQueue::pushVideo(int64_t streamNs, const Picture& pic)
{
    {
        std::lock_guard<std::mutex> lk(m_);
        if (closed_) return;
        StreamItem it;
        it.isVideo = true;
        it.streamNs = streamNs;
        it.pic = pic;
        videoBytes_ += bytesOf(it);
        q_.push_back(std::move(it));
        ++videos_;
        shedLocked();
    }
    cv_.notify_one();
}

void SendQueue::pushAudio(int64_t audioPts, std::vector<int16_t>&& pcm)
{
    {
        std::lock_guard<std::mutex> lk(m_);
        if (closed_) return;
        StreamItem it;
        it.isVideo = false;
        it.audioPts = audioPts;
        it.pcm = std::move(pcm);
        audioFrames_ += it.pcm.size() / 2;
        q_.push_back(std::move(it));
        shedLocked();
    }
    cv_.notify_one();
}

bool SendQueue::pop(StreamItem& out, int timeoutMs)
{
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !q_.empty() || closed_; });
    if (q_.empty()) return false;
    out = std::move(q_.front());
    q_.pop_front();
    if (out.isVideo) {
        --videos_;
        videoBytes_ -= bytesOf(out);
    }
    else audioFrames_ -= out.pcm.size() / 2;
    return true;
}

void SendQueue::clear()
{
    std::lock_guard<std::mutex> lk(m_);
    for (const StreamItem& it : q_) {
        if (it.isVideo) {
            droppedVideo_.fetch_add(1, std::memory_order_relaxed);
        } else {
            droppedAudio_.fetch_add(1, std::memory_order_relaxed);
            droppedAudioFrames_.fetch_add(it.pcm.size() / 2, std::memory_order_relaxed);
        }
    }
    q_.clear();
    videos_ = 0;
    videoBytes_ = 0;
    audioFrames_ = 0;
}

void SendQueue::close()
{
    {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = true;
    }
    cv_.notify_all();
}

size_t SendQueue::videoBytes() const
{
    std::lock_guard<std::mutex> lk(m_);
    return videoBytes_;
}

size_t SendQueue::size() const
{
    std::lock_guard<std::mutex> lk(m_);
    return q_.size();
}

}  // namespace vj::rec
