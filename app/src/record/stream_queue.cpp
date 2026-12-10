#include "record/stream_queue.h"

#include <chrono>
#include <utility>

namespace vj::rec {

void SendQueue::shedLocked()
{
    while (q_.size() > max_) {
        auto it = q_.begin();
        if (videos_ > 0) {
            while (it != q_.end() && !it->isVideo) ++it;   // the oldest picture
            --videos_;
            droppedVideo_.fetch_add(1, std::memory_order_relaxed);
        } else {
            droppedAudio_.fetch_add(1, std::memory_order_relaxed);
            droppedAudioFrames_.fetch_add(it->pcm.size() / 2, std::memory_order_relaxed);
        }
        q_.erase(it);
    }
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
    if (out.isVideo) --videos_;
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
}

void SendQueue::close()
{
    {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = true;
    }
    cv_.notify_all();
}

size_t SendQueue::size() const
{
    std::lock_guard<std::mutex> lk(m_);
    return q_.size();
}

}  // namespace vj::rec
