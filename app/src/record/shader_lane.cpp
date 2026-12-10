#include "record/shader_lane.h"

#include <chrono>
#include <utility>

namespace vj::rec {

// ---- ShaderLane -------------------------------------------------------------------------------------------------------------------------

bool ShaderLane::inputRoom() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return !cancelled_ && failure_.empty() && !inputDone_ && in_.size() < inDepth_;
}

bool ShaderLane::tryPushInput(std::vector<uint32_t>& pic)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (cancelled_ || !failure_.empty() || inputDone_ || in_.size() >= inDepth_) return false;
    in_.emplace_back();
    in_.back().swap(pic);
    ++pushed_;
    return true;
}

void ShaderLane::finishInput()
{
    std::lock_guard<std::mutex> lk(mu_);
    inputDone_ = true;
}

ShaderLane::Take ShaderLane::tryTakeOutput(std::vector<uint32_t>& pic)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (cancelled_) return Take::Cancelled;
    if (!failure_.empty()) return Take::Failed;
    if (!out_.empty()) {
        pic.swap(out_.front());
        out_.pop_front();
        ++outTaken_;
        return Take::Picture;
    }
    return outputDone_ ? Take::End : Take::Empty;
}

void ShaderLane::waitWorker(int ms)
{
    std::unique_lock<std::mutex> lk(mu_);
    // No predicate: any event (and a spurious wake) just sends the worker round its loop once more, which looks at everything.
    cv_.wait_for(lk, std::chrono::milliseconds(ms));
}

void ShaderLane::cancel()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        cancelled_ = true;
    }
    cv_.notify_all();
}

bool ShaderLane::failure(std::string& why) const
{
    std::lock_guard<std::mutex> lk(mu_);
    if (failure_.empty()) return false;
    why = failure_;
    return true;
}

uint64_t ShaderLane::picturesIn() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return pushed_;
}

uint64_t ShaderLane::picturesOut() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return outTaken_;
}

std::vector<uint32_t> ShaderLane::acquire(size_t pixels)
{
    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = pool_.size(); i-- > 0;) {
        if (pool_[i].capacity() >= pixels) {
            std::vector<uint32_t> v = std::move(pool_[i]);
            pool_.erase(pool_.begin() + (std::ptrdiff_t)i);
            v.resize(pixels);
            return v;
        }
    }
    return std::vector<uint32_t>(pixels);
}

void ShaderLane::recycle(std::vector<uint32_t>&& v)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (pool_.size() < inDepth_ + outDepth_ + 2) pool_.push_back(std::move(v));
}

bool ShaderLane::takeInput(std::vector<uint32_t>& pic, uint64_t& index)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (in_.empty() || cancelled_ || !failure_.empty()) return false;
        pic.swap(in_.front());
        in_.pop_front();
        index = taken_++;
    }
    cv_.notify_all();   // room for the decoder's next picture
    return true;
}

size_t ShaderLane::outputsQueued() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return out_.size();
}

void ShaderLane::putOutput(std::vector<uint32_t>&& pic)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        out_.push_back(std::move(pic));
    }
    cv_.notify_all();
}

bool ShaderLane::inputEnded() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return inputDone_ && in_.empty();
}

void ShaderLane::finishOutput()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        outputDone_ = true;
    }
    cv_.notify_all();
}

void ShaderLane::fail(const std::string& why)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (failure_.empty()) failure_ = why.empty() ? std::string("The shader failed") : why;
    }
    cv_.notify_all();
}

bool ShaderLane::over() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return cancelled_ || !failure_.empty() || outputDone_;
}

bool ShaderLane::cancelled() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return cancelled_;
}

// ---- ShaderPump -------------------------------------------------------------------------------------------------------------------------

ShaderPump::ShaderPump(Factory factory, Clock clock) : factory_(std::move(factory)), clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    }
}

ShaderPump::~ShaderPump() = default;

std::shared_ptr<ShaderLane> ShaderPump::openLane(const LaneParams& p)
{
    std::shared_ptr<ShaderLane> lane = std::make_shared<ShaderLane>(p);
    std::lock_guard<std::mutex> lk(mu_);
    if (closed_) {
        lane->fail("The app is closing");
        return lane;
    }
    fresh_.push_back(lane);
    return lane;
}

bool ShaderPump::idle() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return fresh_.empty() && liveCount_ == 0;
}

void ShaderPump::drop(Entry& e)
{
    if (e.proc && e.prepared) e.proc->release();
    e.proc.reset();
    e.prepared = false;
}

ShaderPump::Result ShaderPump::run(int64_t budgetNs)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (std::shared_ptr<ShaderLane>& l : fresh_) {
            Entry e;
            e.lane = std::move(l);
            live_.push_back(std::move(e));
        }
        fresh_.clear();
    }
    Result res;
    const int64_t t0 = clock_();
    bool budgetGone = false;
    for (size_t i = 0; i < live_.size();) {
        Entry& e = live_[i];
        ShaderLane& lane = *e.lane;
        bool remove = false;
        if (lane.over()) {   // the worker is done with it, or it failed
            remove = true;
        } else {
            if (!e.prepared) {
                std::string err;
                e.proc = factory_(lane.params());
                if (!e.proc) {
                    lane.fail("The shader could not be started");
                    remove = true;
                } else if (!e.proc->prepare(lane, err)) {
                    lane.fail(err);
                    remove = true;
                } else {
                    e.prepared = true;
                }
            }
            if (!remove) {
                e.proc->poll(lane);
                for (;;) {
                    if (lane.over()) {
                        remove = true;
                        break;
                    }
                    if (lane.inputEnded()) {   // every picture is in the chain's hands: collect them, and the lane is done
                        e.proc->flush(lane);
                        lane.finishOutput();
                        remove = true;
                        break;
                    }
                    if (e.proc->inFlight() + lane.outputsQueued() >= lane.outDepth()) break;   // the encoder is behind: shade no more
                    if (res.pictures > 0 && clock_() - t0 >= budgetNs) {
                        budgetGone = true;
                        break;
                    }
                    std::vector<uint32_t> pic;
                    uint64_t index = 0;
                    if (!lane.takeInput(pic, index)) break;   // the decoder is behind
                    std::string err;
                    const bool ok = e.proc->process(lane, pic, index, err);
                    lane.recycle(std::move(pic));
                    if (!ok) {
                        lane.fail(err);
                        remove = true;
                        break;
                    }
                    ++res.pictures;
                    e.proc->poll(lane);
                }
            }
        }
        if (remove) {
            drop(e);
            live_.erase(live_.begin() + (std::ptrdiff_t)i);
        } else {
            ++i;
        }
        if (budgetGone) break;
    }
    res.lanes = live_.size();
    {
        std::lock_guard<std::mutex> lk(mu_);
        liveCount_ = live_.size();
        res.lanes += fresh_.size();
    }
    return res;
}

void ShaderPump::shutdown()
{
    std::vector<std::shared_ptr<ShaderLane>> fresh;
    {
        std::lock_guard<std::mutex> lk(mu_);
        fresh.swap(fresh_);
        liveCount_ = 0;
        closed_ = true;
    }
    for (std::shared_ptr<ShaderLane>& l : fresh) l->cancel();
    for (Entry& e : live_) {
        e.lane->cancel();
        drop(e);
    }
    live_.clear();
}

}  // namespace vj::rec
