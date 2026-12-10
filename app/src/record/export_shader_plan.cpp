#include "record/export_shader_plan.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace vj::rec {

namespace {

long long gcdll(long long a, long long b)
{
    while (b) {
        const long long t = a % b;
        a = b;
        b = t;
    }
    return a < 0 ? -a : a;
}

FrameRate reduced(long long num, long long den)
{
    FrameRate r;
    const long long g = gcdll(num, den);
    r.num = g ? num / g : num;
    r.den = g ? den / g : den;
    return r;
}

// The rates a camera, a console or an emulator makes: whole numbers, the NTSC fractions, and the Jaguar's field rates.
const std::vector<FrameRate>& usualRates()
{
    static const std::vector<FrameRate> rates = [] {
        std::vector<FrameRate> v;
        for (long long n = 1; n <= 240; ++n) v.push_back({n, 1});
        for (long long n = 8; n <= 240; ++n) v.push_back(reduced(n * 1000, 1001));
        v.push_back(reduced(6005445, 100000));   // the Jaguar's NTSC field rate, 60.05445 Hz (the core's own: src/core/jaguar.h, 1e6 / (halflines * halfline_us))
        v.push_back(reduced(5008013, 100000));   // and its PAL one, 50.08013 Hz
        return v;
    }();
    return rates;
}

unsigned evenAtLeast16(double v)
{
    unsigned u = v < 16.0 ? 16u : unsigned(v);
    u &= ~1u;
    return u < 16 ? 16 : u;
}

}  // namespace

bool shaderOutputSize(unsigned inW, unsigned inH, double displayAspect, const ShaderOutputSize& size, unsigned& w, unsigned& h, std::string& err)
{
    if (inW == 0 || inH == 0) {
        err = "The file has no picture size";
        return false;
    }
    double ow = 0, oh = 0;
    if (size.kind == ShaderOutputSize::Kind::Multiple) {
        if (size.value < 1 || size.value > kShaderMaxMultiple) {
            err = "The output size " + std::to_string(size.value) + "x is not between 1x and " + std::to_string(kShaderMaxMultiple) + "x";
            return false;
        }
        ow = double(inW) * size.value;
        oh = double(inH) * size.value;
    } else {
        if (size.value < 16 || size.value > kShaderExportMaxLines) {
            err = "The output height " + std::to_string(size.value) + " lines is not between 16 and " + std::to_string(kShaderExportMaxLines);
            return false;
        }
        const double aspect = displayAspect > 0 ? displayAspect : double(inW) / double(inH);
        oh = size.value;
        ow = std::floor(oh * aspect + 0.5);
    }
    if (oh > kShaderExportMaxLines) {   // keep the shape: the width scaled by the same factor, to nearest
        ow = std::floor(ow * kShaderExportMaxLines / oh + 0.5);
        oh = kShaderExportMaxLines;
    }
    w = evenAtLeast16(ow);
    h = evenAtLeast16(oh);
    return true;
}

bool shaderFrameBudget(unsigned inW, unsigned inH, unsigned outW, unsigned outH, unsigned maxTexture, std::string& err, unsigned long long memoryBudget)
{
    const std::string inSize = std::to_string(inW) + " x " + std::to_string(inH);
    if (maxTexture) {
        if (inW > maxTexture || inH > maxTexture) {
            err = "The recording's picture (" + inSize + ") is larger than this graphics driver can take (" + std::to_string(maxTexture) + " a side)";
            return false;
        }
        if (outW > maxTexture || outH > maxTexture) {
            err = "The shaded picture (" + std::to_string(outW) + " x " + std::to_string(outH) + ") is larger than this graphics driver can make (" +
                  std::to_string(maxTexture) + " a side).  Choose a smaller size";
            return false;
        }
    }
    // (32-bit sides: each product fits 64 bits; nothing is added or multiplied that could wrap: the input is taken from the budget
    // first, and the output is compared with what remains)
    const unsigned long long inPixels = static_cast<unsigned long long>(inW) * inH, outPixels = static_cast<unsigned long long>(outW) * outH;
    const unsigned long long inEach = 4ull * kShaderExportInputsHeld, outEach = 4ull * kShaderExportOutputsHeld;
    if (inPixels > memoryBudget / inEach || outPixels > (memoryBudget - inPixels * inEach) / outEach) {
        err = "The recording's picture (" + inSize + ") is too large to put through a shader: the pictures in flight would need more than " +
              std::to_string(memoryBudget >> 20) + " MB";
        return false;
    }
    return true;
}

std::string shaderOutputSizeText(const ShaderOutputSize& size)
{
    return size.kind == ShaderOutputSize::Kind::Multiple ? std::to_string(size.value) + "x" : std::to_string(size.value) + " lines";
}

FrameRate frameRateFromFps(double fps)
{
    if (!(fps > 0)) return {};
    const FrameRate* best = nullptr;
    double bestD = 0.0051;   // a two-decimal print is within half a hundredth
    for (const FrameRate& r : usualRates()) {
        const double d = std::fabs(r.value() - fps);
        if (d < bestD) {
            bestD = d;
            best = &r;
        }
    }
    if (best) return *best;
    return reduced(std::llround(fps * 100.0), 100);
}

FrameRate frameRateFromTiming(const FrameTiming& t, double printedFps)
{
    if (!t.ok() || t.packets < 2 || t.lastPts <= t.firstPts) return frameRateFromFps(printedFps);
    const long long span = t.lastPts - t.firstPts;
    const double spanSec = double(span) * double(t.tbNum) / double(t.tbDen);
    const double tickSec = double(t.tbNum) / double(t.tbDen);
    const double gaps = double(t.packets - 1);
    const double measured = gaps / spanSec;
    // A rate explains the span when `gaps` pictures at that rate end within the rounding of the two end times (a tick each) of where
    // the file's last one is.
    const double tol = 2.0 * tickSec + 1e-9;
    const FrameRate* best = nullptr;
    double bestD = 0;
    const double near = printedFps > 0 ? printedFps : measured;
    for (const FrameRate& r : usualRates()) {
        if (std::fabs(gaps / r.value() - spanSec) > tol) continue;
        const double d = std::fabs(r.value() - near);
        if (!best || d < bestD) {
            best = &r;
            bestD = d;
        }
    }
    if (best) return *best;
    return reduced((long long)t.packets - 1 > 0 ? ((long long)t.packets - 1) * t.tbDen : 0, span * t.tbNum);
}

long long frameTimeNs(unsigned long long n, const FrameRate& rate)
{
    if (!rate.valid()) return 0;
    // n * den / num seconds.  Whole seconds first, so the remainder (< num) times 1e9 stays far inside 64 bits.
    const unsigned long long nd = n * (unsigned long long)rate.den;
    const unsigned long long sec = nd / (unsigned long long)rate.num;
    const unsigned long long rem = nd % (unsigned long long)rate.num;
    return (long long)(sec * 1000000000ULL + rem * 1000000000ULL / (unsigned long long)rate.num);
}

unsigned long long framesForDuration(double seconds, const FrameRate& rate)
{
    if (!(seconds > 0) || !rate.valid()) return 0;
    return (unsigned long long)std::llround(seconds * rate.value());
}

}  // namespace vj::rec
