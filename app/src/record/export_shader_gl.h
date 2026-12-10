// The GL side of "shaders on an existing recording" (#1274): runs each picture of a lane through its own shader chain on the thread that owns
// the GL context and reads the result back with ShaderCapture, the code the live shader recording reads back with.
//
// The chain is a ShaderChain of its own, not the one the screen shows: the live chain's frame history, its preset and its parameters are not
// touched, and the export's chain keeps its own history (fed the exported pictures in order).  It runs at the shader's default parameters
// (what the preset file says), not the screen's tweaks.  The first picture of a preset compiles it, which takes the GL thread a moment (a CRT
// preset a second or so) before the pictures flow.
//
// The picture reaches the chain the way the app's does: a BGRA upload into an RGBA8 texture with alpha read as 1; the chain's FrameCount is
// the picture's number counting from 1 (the first picture a game shows is frame 1: the same counter), and the chain's output texture is
// read back at its own size, so the result is the chain's own pixels with nothing scaled again.
//
// Threads: run() and shutdown() belong to the thread with the GL context current.  openLane() is for the jobs' worker threads.
#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "record/shader_lane.h"

namespace vj::rec {

class ExportShaderHost : public ShaderLaneHost {
public:
    // `dataRoot`: the app's data folder (where a librashader runtime may sit: ShaderChain::loadSettings searches it as the screen's chain does).
    explicit ExportShaderHost(const std::string& dataRoot);
    ~ExportShaderHost() override;
    ExportShaderHost(const ExportShaderHost&) = delete;
    ExportShaderHost& operator=(const ExportShaderHost&) = delete;

    std::shared_ptr<ShaderLane> openLane(const LaneParams& p) override;
    unsigned maxTextureSize() const override { return maxTexture_.load(std::memory_order_relaxed); }
    // The GL thread, context current: asks the driver for its texture limit.  Call once before the host is given to the jobs, so the first
    // job already knows it (run() asks too, for a host that was not).
    void probeLimits();
    // The GL thread, once per UI frame: shades pictures for about `budgetNs` (a few milliseconds keeps the window and a running game smooth).
    ShaderPump::Result run(int64_t budgetNs = 4000000);
    bool idle() const;
    // The GL thread, context current: cancels every lane and frees the GL objects.  Call before the context goes.
    void shutdown();

private:
    ShaderPump pump_;
    std::atomic<unsigned> maxTexture_{0};
};

}  // namespace vj::rec
