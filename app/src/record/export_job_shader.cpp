#include "record/export_job_shader.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/ffmpeg_inspect.h"
#include "record/path_utf8.h"
#include "record/proc.h"
#include "record/record_flow.h"

namespace vj::rec {

namespace fs = std::filesystem;

namespace {

constexpr size_t kStderrLines = 8;
constexpr size_t kStderrBytes = 1200;
constexpr int kExitWaitMs = 10000;   // how long a child that has closed its pipe may take to exit

std::string lastLineOf(const std::string& s)
{
    const size_t e = s.find_last_not_of("\r\n ");
    if (e == std::string::npos) return {};
    const size_t b = s.find_last_of('\n', e);
    return s.substr(b == std::string::npos ? 0 : b + 1, e - (b == std::string::npos ? 0 : b + 1) + 1);
}

std::string fileLabel(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

class ShaderExportJob : public ExportJob {
public:
    ShaderExportJob(std::shared_ptr<FfmpegHandle> ff, ShaderLaneHost* host, const ShaderJobSpec& spec)
        : ff_(std::move(ff)), host_(host), spec_(spec), claim_(spec.output, spec.preset.container == "images") {}

    // However the work ends, what this job made is not left behind: a throw after the output was claimed (an allocation that fails, a
    // host that throws) comes out as a failed job, and the Children of the work have been killed and reaped by then (their destructors
    // ran as the stack unwound), so the file can go.
    CloseResult run(JobControl& ctl) override
    {
        try {
            return work(ctl);
        } catch (const std::exception& e) {
            return fail(std::string("The export stopped unexpectedly: ") + e.what());
        } catch (...) {
            return fail("The export stopped unexpectedly");
        }
    }

private:
    CloseResult work(JobControl& ctl)
    {
        if (ctl.cancelled()) return fail("Cancelled");
        const Preset& preset = spec_.preset;
        {
            const std::vector<std::string> bad = presetErrors(preset);
            if (!bad.empty()) return fail("The preset \"" + preset.name + "\" cannot be used: " + bad.front());
        }
        if (!host_) return fail("A shader on a recording needs the app's window (a run with --headless has no graphics)");
        std::string ffmpeg, encoder, vaapi, err;
        std::error_code ec;
        if (!fs::is_regular_file(pathFromUtf8(spec_.input), ec)) return fail("The file " + fileLabel(spec_.input) + " does not exist");
        if (!ff_->resolve(videoEncoderFor(preset), ctl.cancelFlag(), ffmpeg, encoder, vaapi, err)) return fail(err);
        if (ctl.cancelled()) return fail("Cancelled");

        InputInfo in;
        if (!inspectInput(ffmpeg, spec_.input, &ctl.cancelFlag(), in, err)) return fail(err);
        if (ctl.cancelled()) return fail("Cancelled");

        // The file's own timing: what the container says of its pictures gives the exact rate (the printed one has two decimals).
        FrameTiming timing;
        std::string terr;
        const bool haveTiming = inspectFrameTiming(ffmpeg, spec_.input, &ctl.cancelFlag(), timing, terr);
        if (ctl.cancelled()) return fail("Cancelled");
        // Without the picture times neither the even rate nor where the video starts is known; a nominal rate and a start of zero would be a
        // guess that can drift from the sound without a word, so the job says why it cannot go on.
        if (!haveTiming) return fail("Could not read the picture times of " + fileLabel(spec_.input) + ", which a shaded copy needs to keep the sound in step: " + terr);
        if (!timing.evenlySpaced)
            return fail("The recording's pictures are not evenly spaced (a variable frame rate), and a shaded copy would put them at an even rate, "
                        "out of step with the sound.  Make it without a shader, or export it at a fixed rate first");
        const FrameRate rate = frameRateFromTiming(timing, in.fps);
        if (!rate.valid()) return fail("The file states no frame rate, which a shader needs to keep the pictures in step with the sound");
        unsigned outW = 0, outH = 0;
        if (!shaderOutputSize(in.width, in.height, in.displayAspect, spec_.size, outW, outH, err)) return fail(err);
        // Where the first picture sits on the file's timeline (the audio, copied from the file, keeps its own times): a video that starts
        // later than the sound is later in the copy too.
        const double startSec = double(timing.firstPts) * double(timing.tbNum) / double(timing.tbDen);   // (negative: the audio is the one placed later)
        const unsigned long long expected = timing.packets;

        // Before anything is made: pictures the memory or the graphics driver cannot hold are a plain refusal, not a crash part-way (#1288).
        if (!shaderFrameBudget(in.width, in.height, outW, outH, host_->maxTextureSize(), err)) return fail(err);

        const bool images = preset.container == "images";
        if (!claim_.claim(err)) return fail(err);

        LaneParams lp;
        lp.presetPath = spec_.shaderPath;
        lp.label = spec_.shaderName;
        lp.inW = in.width;
        lp.inH = in.height;
        lp.outW = outW;
        lp.outH = outH;
        lp.fps = rate.value();
        lp.aspect = float(in.displayAspect > 0 ? in.displayAspect : double(in.width) / double(in.height));
        std::shared_ptr<ShaderLane> lane = host_->openLane(lp);
        if (!lane) {   // no host does this today; a null here would otherwise crash the worker thread
            claim_.discard();
            return fail("The shader renderer is not available");
        }
        struct LaneGuard {   // however this function ends, the GL side lets go of the lane
            std::shared_ptr<ShaderLane> l;
            ~LaneGuard() { l->cancel(); }
        } laneGuard{lane};

        std::vector<std::string> dargv{ffmpeg}, eargv{ffmpeg};
        for (std::string& a : buildShaderDecodeArgs(absoluteOperand(spec_.input))) dargv.push_back(std::move(a));
        for (std::string& a : buildShaderEncodeArgs(preset, in, outW, outH, rate, encoder, absoluteOperand(spec_.input), absoluteOperand(claim_.workPath()), vaapi, startSec))
            eargv.push_back(std::move(a));

        Child dec, enc;   // (their destructors kill and reap whatever still runs, on this thread)
        if (!dec.spawnStreaming(dargv, err)) return fail("Could not start ffmpeg: " + err);
        if (!enc.spawn(eargv, err)) return fail("Could not start ffmpeg: " + err);

        const size_t inPixels = size_t(in.width) * in.height;
        const size_t frameBytes = inPixels * sizeof(uint32_t);
        const size_t outBytes = size_t(outW) * outH * sizeof(uint32_t);
        std::vector<uint32_t> cur = lane->acquire(inPixels);   // the picture being read from the decoder
        size_t have = 0;                                         // its bytes so far
        bool pending = false;                                    // `cur` is whole and waits for room in the lane
        bool decEof = false, inputFinished = false, encClosed = false;
        unsigned long long read = 0, written = 0;
        int spins = 0;
        std::vector<uint32_t> outPic;
        std::chrono::steady_clock::time_point eofAt;
        ctl.setProgress(expected > 0 ? 0.0 : -1.0);

        auto bail = [&](const std::string& text, const std::string& detail = std::string()) {
            dec.kill();
            enc.kill();
            CloseResult r = fail(text);
            r.detail = detail;
            return r;
        };
        auto childFailure = [&](Child& c, const char* what, int code) {
            const std::string tail = sanitizedStderrTail(c, kStderrLines, kStderrBytes);
            const std::string why = lastLineOf(tail);
            return bail(why.empty() ? std::string(what) + " failed (exit status " + std::to_string(code) + ")" : std::string(what) + " failed: " + why, tail);
        };

        for (;;) {
            if (ctl.cancelled()) return bail("Cancelled");
            std::string why;
            if (lane->failure(why)) return bail(why);
            bool did = false;

            // The encoder's end: a shaded picture from the lane into its pipe.
            if (!encClosed) {
                const ShaderLane::Take t = lane->tryTakeOutput(outPic);
                if (t == ShaderLane::Take::Picture) {
                    if (outPic.size() * sizeof(uint32_t) != outBytes) return bail("A shaded picture of the wrong size came back");
                    if (!enc.write(outPic.data(), outBytes, &ctl.cancelFlag())) {
                        if (ctl.cancelled()) return bail("Cancelled");
                        int code = -1;
                        enc.wait(2000, code);   // the encoder closed its end: say why it did
                        return childFailure(enc, "ffmpeg", code);
                    }
                    lane->recycle(std::move(outPic));
                    outPic.clear();
                    ++written;
                    did = true;
                    if (expected > 0) ctl.setProgress(std::min(0.99, double(written) / double(expected)));
                } else if (t == ShaderLane::Take::End) {
                    enc.closeInput();   // every picture is in: the encoder finishes and exits
                    encClosed = true;
                    did = true;
                } else if (t == ShaderLane::Take::Failed || t == ShaderLane::Take::Cancelled) {
                    return bail(lane->failure(why) ? why : std::string("The shader stopped"));
                }
            }
            {
                int code = -1;
                if (enc.wait(0, code)) {   // exited
                    if (!encClosed || code != 0) return childFailure(enc, "ffmpeg", code);
                    break;   // the encoder finished its output
                }
            }

            // The decoder's end: pictures into the lane, only while it has room (a slow shader stops the decoder).
            if (!decEof && !pending && lane->inputRoom()) {
                bool eof = false;
                while (have < frameBytes) {
                    const size_t n = dec.readOut(reinterpret_cast<char*>(cur.data()) + have, frameBytes - have, eof);
                    if (n == 0) break;
                    have += n;
                    did = true;
                }
                if (have == frameBytes) {
                    pending = true;
                    have = 0;
                } else if (eof) {
                    decEof = true;
                    eofAt = std::chrono::steady_clock::now();
                    did = true;
                }
            }
            if (pending && lane->tryPushInput(cur)) {
                pending = false;
                ++read;
                cur = lane->acquire(inPixels);
                did = true;
            }
            if (decEof && !pending && !inputFinished) {
                int code = -1;
                if (dec.wait(0, code)) {
                    if (code != 0) return childFailure(dec, "ffmpeg", code);
                    if (have != 0) return bail("ffmpeg stopped in the middle of a picture (" + std::to_string(have) + " of " + std::to_string(frameBytes) + " bytes)",
                                               sanitizedStderrTail(dec, kStderrLines, kStderrBytes));
                    if (read == 0) return bail("The file has no pictures to put a shader on", sanitizedStderrTail(dec, kStderrLines, kStderrBytes));
                    lane->finishInput();
                    inputFinished = true;
                    did = true;
                } else if (std::chrono::steady_clock::now() - eofAt > std::chrono::milliseconds(kExitWaitMs)) {
                    return bail("ffmpeg closed its output but did not exit");
                }
            }
            if (did) {
                spins = 0;
            } else if (!decEof && !pending && lane->inputRoom()) {
                // Waiting for the decoder: a pipe holds 16..64 KB and a picture is far more, so the decoder is blocked on us after every refill.
                // Take the next chunk at once (a yield), then within a fraction of a millisecond, not after a lane wait.
                if (spins < 32) {
                    ++spins;
                    std::this_thread::yield();
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
            } else {
                spins = 0;
                lane->waitWorker(2);   // the shader or the encoder is the slow side: an event (a picture out, room in) wakes this
            }
        }

        const std::string tail = sanitizedStderrTail(enc, kStderrLines, kStderrBytes);
        if (written != read || lane->picturesOut() != written) {
            return bail("The shader returned " + std::to_string(written) + " of " + std::to_string(read) + " pictures", tail);
        }
        if (!images && (fs::file_size(pathFromUtf8(claim_.workPath()), ec) == 0 || ec)) return bail("ffmpeg finished but wrote no data", tail);
        if (!claim_.publish(err)) return bail(err, tail);   // the work becomes the output (only over the placeholder this job made)
        CloseResult ok;
        ok.detail = tail;
        if (read != timing.packets)
            ok.detail += std::string(ok.detail.empty() ? "" : "\n") + "ffmpeg decoded " + std::to_string(read) + " pictures; the file has " + std::to_string(timing.packets) + " picture packets";
        ctl.setProgress(1.0);
        return ok;
    }

    CloseResult fail(const std::string& text)
    {
        claim_.discard();
        CloseResult r;
        r.ok = false;
        r.error = text;
        return r;
    }

    std::shared_ptr<FfmpegHandle> ff_;
    ShaderLaneHost* host_;
    ShaderJobSpec spec_;
    OutputClaim claim_;   // worker thread only: the output this job created and has not yet published
};

}  // namespace

std::unique_ptr<ExportJob> makeShaderExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, ShaderLaneHost* host, const ShaderJobSpec& spec)
{
    return std::unique_ptr<ExportJob>(new ShaderExportJob(std::move(ffmpeg), host, spec));
}

}  // namespace vj::rec
