// The hand-over between an export job's worker thread and the thread that owns the GL context (#1274).
//
// A job that puts a recording through a shader chain has two kinds of work: the processes (a decoder, an encoder: pipes and waiting, on the
// queue's worker thread) and the GL (upload, run the chain, read back: only on the thread that owns the context, which in the window is the
// UI thread and must not be held up).  A ShaderLane is the pair of bounded queues between them, and a ShaderPump is what the context's
// thread calls once per UI frame with a time budget.
//
//   worker:  decoder -> tryPushInput(pictures) ... tryTakeOutput(pictures) -> encoder
//   pump:    takeInput -> LaneProcessor::process (GL) ... LaneProcessor::poll / flush -> putOutput
//
// Back-pressure runs both ways with no thread ever blocked on the other: the worker reads the decoder only while the lane has room, so a slow
// shader stops the decoder; the pump shades only while the pictures in flight and waiting number less than the output depth, so a slow
// encoder stops the shader.  Every wait the worker makes is short and returns on cancel; the pump never waits except for the GPU.
//
// Frame order: pictures leave in the order they went in (the chain is fed one picture at a time, in order, with a counter that rises by one).
//
// Thread-safety: ShaderLane is safe between its two sides.  ShaderPump::run() / shutdown() belong to the GL thread; open() may be called from
// any thread.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vj::rec {

// What one shaded recording needs of the GL side.
struct LaneParams {
    std::string presetPath;   // the .slangp
    std::string label;        // the shader's name, for messages
    unsigned inW = 0, inH = 0;     // the pictures that go in
    unsigned outW = 0, outH = 0;   // the pictures that come out (the chain renders at this size)
    double fps = 0;                // the input's rate, for the shaders that use it
    float aspect = 0;              // its display aspect (0 = its own proportions)
};

class ShaderLane {
public:
    static constexpr size_t kInDepth = 3;    // pictures waiting for the shader
    static constexpr size_t kOutDepth = 3;   // pictures in the shader's hands or waiting for the encoder (also the read-back ring's size)

    explicit ShaderLane(const LaneParams& p, size_t inDepth = kInDepth, size_t outDepth = kOutDepth) : p_(p), inDepth_(inDepth), outDepth_(outDepth) {}
    ShaderLane(const ShaderLane&) = delete;
    ShaderLane& operator=(const ShaderLane&) = delete;
    const LaneParams& params() const { return p_; }
    size_t outDepth() const { return outDepth_; }

    // ---- the worker's side -------------------------------------------------------------------------------------------------------------
    bool inputRoom() const;                              // a picture may be pushed
    bool tryPushInput(std::vector<uint32_t>& pic);       // takes the picture (swapped in) when there is room and the lane is live
    void finishInput();                                  // no more pictures
    enum class Take { Picture, Empty, End, Failed, Cancelled };
    Take tryTakeOutput(std::vector<uint32_t>& pic);      // Empty: not yet; End: every picture has come out
    // Sleeps until something happens for the worker (a picture came out, room appeared, the lane failed or was cancelled) or `ms` passed.
    void waitWorker(int ms);
    void cancel();                                       // the worker is done or gave up: the pump lets go of everything
    bool failure(std::string& why) const;                // the pump failed the lane (a shader that does not build, a driver that lost a picture)
    uint64_t picturesIn() const;                         // pushed
    uint64_t picturesOut() const;                        // handed out by tryTakeOutput
    // A buffer of `pixels` words from the pool (or new), and back to it: steady state allocates nothing.
    std::vector<uint32_t> acquire(size_t pixels);
    void recycle(std::vector<uint32_t>&& v);

    // ---- the pump's side ---------------------------------------------------------------------------------------------------------------
    bool takeInput(std::vector<uint32_t>& pic, uint64_t& index);   // the next picture and its number (0 = the first)
    size_t outputsQueued() const;                        // pictures waiting for the worker
    void putOutput(std::vector<uint32_t>&& pic);
    bool inputEnded() const;                             // the worker finished the input and every picture has been taken
    void finishOutput();                                 // every picture is out
    void fail(const std::string& why);
    bool over() const;                                   // cancelled, failed or finished: nothing more to do for it
    bool cancelled() const;

private:
    const LaneParams p_;
    const size_t inDepth_, outDepth_;
    mutable std::mutex mu_;
    std::condition_variable cv_;   // the worker's
    std::deque<std::vector<uint32_t>> in_, out_;
    std::vector<std::vector<uint32_t>> pool_;
    bool inputDone_ = false, outputDone_ = false, cancelled_ = false;
    std::string failure_;
    uint64_t pushed_ = 0, taken_ = 0, outTaken_ = 0;
};

// One lane's GL work.  Created and used only on the pump's thread.
class LaneProcessor {
public:
    virtual ~LaneProcessor() = default;
    // The first use: build the chain and the buffers.  False + `err` (one plain sentence) fails the lane.
    virtual bool prepare(ShaderLane& lane, std::string& err) = 0;
    // Shade one picture (number `index`, 0 first).  Its result may come later, through poll() or flush(), into lane.putOutput().  The caller
    // has made sure inFlight() + lane.outputsQueued() < lane.outDepth() first.
    virtual bool process(ShaderLane& lane, std::vector<uint32_t>& pic, uint64_t index, std::string& err) = 0;
    virtual void poll(ShaderLane& lane) = 0;      // hand over the results that are ready; never waits
    virtual size_t inFlight() const = 0;          // results not yet handed over
    virtual void flush(ShaderLane& lane) = 0;     // the input is over: wait for every result and hand it over
    virtual void release() = 0;                   // free what prepare() made
};

class ShaderLaneHost {
public:
    virtual ~ShaderLaneHost() = default;
    // Called by a job on the worker thread.  Never blocks on the GL thread.
    virtual std::shared_ptr<ShaderLane> openLane(const LaneParams& p) = 0;
    // The longest side of a picture the graphics driver takes (GL_MAX_TEXTURE_SIZE); 0 = not known (yet).  Any thread.
    virtual unsigned maxTextureSize() const { return 0; }
};

class ShaderPump : public ShaderLaneHost {
public:
    using Factory = std::function<std::unique_ptr<LaneProcessor>(const LaneParams&)>;
    using Clock = std::function<int64_t()>;   // monotonic nanoseconds; empty = steady_clock
    explicit ShaderPump(Factory factory, Clock clock = Clock());
    ~ShaderPump();   // (shutdown() must have been called on the GL thread when GL work was done)
    ShaderPump(const ShaderPump&) = delete;
    ShaderPump& operator=(const ShaderPump&) = delete;

    std::shared_ptr<ShaderLane> openLane(const LaneParams& p) override;

    struct Result {
        size_t pictures = 0;   // shaded this call
        size_t lanes = 0;      // still live afterwards
    };
    // The GL thread, once per UI frame: shades pictures for the live lanes in turn until `budgetNs` has passed (at least one picture is shaded
    // when one is waiting and there is room, whatever the budget, or a slow GPU would never finish).  Lanes the worker cancelled or that failed
    // are let go of.  Never waits for the worker.
    Result run(int64_t budgetNs);
    bool idle() const;   // no lane open or waiting to be adopted
    // The GL thread, with the context current: lets go of every lane (they are cancelled) and frees their GL objects.
    void shutdown();

private:
    struct Entry {
        std::shared_ptr<ShaderLane> lane;
        std::unique_ptr<LaneProcessor> proc;
        bool prepared = false;
    };
    void drop(Entry& e);

    Factory factory_;
    Clock clock_;
    mutable std::mutex mu_;
    std::vector<std::shared_ptr<ShaderLane>> fresh_;   // opened, not yet adopted by run()
    std::vector<Entry> live_;                           // the GL thread's
    size_t liveCount_ = 0;                              // live_.size() for idle(), under mu_
    bool closed_ = false;                               // shutdown() ran: a lane opened now has nobody to serve it
};

}  // namespace vj::rec
