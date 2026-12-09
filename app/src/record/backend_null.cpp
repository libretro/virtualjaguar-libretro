#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "record/record_backend.h"

namespace vj::rec {
namespace {

constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

inline uint32_t fnvByte(uint32_t h, unsigned byte) { return (h ^ (byte & 0xFFu)) * kFnvPrime; }

class NullBackend : public RecordBackend {
public:
    const char* id() const override { return "null"; }

    bool open(const Format& f, const Preset&, const std::string&, std::string&) override
    {
        pixels_ = size_t(f.width) * f.height;
        return true;
    }

    bool writeVideo(const VideoPacket& v) override
    {
        for (size_t i = 0; i < pixels_; ++i) {
            uint32_t p = v.pixels[i] & 0x00FFFFFFu;
            for (int b = 0; b < 4; ++b)
                vhash_ = fnvByte(vhash_, p >> (8 * b));
        }
        ++video_;
        return true;
    }

    bool writeAudio(const AudioPacket& a) override
    {
        for (size_t i = 0; i < a.frames * 2; ++i) {
            unsigned s = uint16_t(a.stereo[i]);   // little-endian, whatever the host is
            ahash_ = fnvByte(fnvByte(ahash_, s), s >> 8);
        }
        audio_ += a.frames;
        return true;
    }

    CloseResult close() override
    {
        char buf[96];
        std::snprintf(buf, sizeof buf, "video=%llu audio=%llu vhash=%08x ahash=%08x", (unsigned long long)video_,
                      (unsigned long long)audio_, vhash_, ahash_);
        CloseResult r;
        r.detail = buf;
        return r;
    }

private:
    size_t pixels_ = 0;
    uint64_t video_ = 0, audio_ = 0;
    uint32_t vhash_ = kFnvOffset, ahash_ = kFnvOffset;
};

}  // namespace

std::unique_ptr<RecordBackend> makeNullBackend() { return std::make_unique<NullBackend>(); }

}  // namespace vj::rec
