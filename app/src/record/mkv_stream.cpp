// Video track encoding: V_UNCOMPRESSED with ColourSpace = "BGR\0" (kept; ffmpeg demuxes it as bgr0 -- see
// tests/record_mkv_test.cpp --emit and cmake/record_mkv_ffmpeg.cmake).  The V_MS/VFW/FOURCC fallback was not needed.
#include "record/mkv_stream.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace vj::rec {
namespace {

using Bytes = std::vector<uint8_t>;

void putId(Bytes& b, uint32_t id)
{
    int n = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
    for (int i = n - 1; i >= 0; --i)
        b.push_back(uint8_t(id >> (8 * i)));
}

// Smallest EBML size vint (1..8 bytes).  All-ones is reserved for "unknown", so a value needs one spare bit pattern.
void putSize(Bytes& b, uint64_t v)
{
    int n = 1;
    while (n < 8 && v >= ((uint64_t(1) << (7 * n)) - 1))
        ++n;
    uint64_t marked = v | (uint64_t(1) << (7 * n));
    for (int i = n - 1; i >= 0; --i)
        b.push_back(uint8_t(marked >> (8 * i)));
}

void putUnknownSize(Bytes& b)
{
    b.push_back(0x01);
    for (int i = 0; i < 7; ++i)
        b.push_back(0xFF);
}

void putUInt(Bytes& b, uint32_t id, uint64_t v)
{
    int n = 1;
    while (n < 8 && (v >> (8 * n)) != 0)
        ++n;
    putId(b, id);
    putSize(b, uint64_t(n));
    for (int i = n - 1; i >= 0; --i)
        b.push_back(uint8_t(v >> (8 * i)));
}

void putFloat64(Bytes& b, uint32_t id, double v)
{
    uint64_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    putId(b, id);
    putSize(b, 8);
    for (int i = 7; i >= 0; --i)
        b.push_back(uint8_t(bits >> (8 * i)));
}

void putString(Bytes& b, uint32_t id, const std::string& s)
{
    putId(b, id);
    putSize(b, s.size());
    b.insert(b.end(), s.begin(), s.end());
}

void putBinary(Bytes& b, uint32_t id, const uint8_t* d, size_t n)
{
    putId(b, id);
    putSize(b, n);
    b.insert(b.end(), d, d + n);
}

// A master element with a known size: id, size, then the child bytes.
void putMaster(Bytes& b, uint32_t id, const Bytes& children)
{
    putId(b, id);
    putSize(b, children.size());
    b.insert(b.end(), children.begin(), children.end());
}

constexpr uint32_t kTimestampScaleNs = 1000;   // 1 us

int64_t nsToUs(int64_t ns) { return ns <= 0 ? 0 : ns / kTimestampScaleNs; }

}  // namespace

MkvStream::MkvStream(ByteSink sink, const Format& f) : sink_(std::move(sink)), fmt_(f) {}

bool MkvStream::emit()
{
    if (failed_)
        return false;
    if (!sink_ || !sink_(buf_.data(), buf_.size()))
        failed_ = true;
    buf_.clear();
    return !failed_;
}

bool MkvStream::writeHeader()
{
    if (failed_ || headerDone_)
        return false;
    buf_.clear();

    Bytes ebml;
    putUInt(ebml, 0x4286, 1);              // EBMLVersion
    putUInt(ebml, 0x42F7, 1);              // EBMLReadVersion
    putUInt(ebml, 0x42F2, 4);              // EBMLMaxIDLength
    putUInt(ebml, 0x42F3, 8);              // EBMLMaxSizeLength
    putString(ebml, 0x4282, "matroska");   // DocType
    putUInt(ebml, 0x4287, 4);              // DocTypeVersion
    putUInt(ebml, 0x4285, 2);              // DocTypeReadVersion
    putMaster(buf_, 0x1A45DFA3, ebml);

    putId(buf_, 0x18538067);   // Segment
    putUnknownSize(buf_);

    Bytes info;
    putUInt(info, 0x2AD7B1, kTimestampScaleNs);
    putString(info, 0x4D80, "Virtual Jaguar");
    putString(info, 0x5741, "Virtual Jaguar");
    putMaster(buf_, 0x1549A966, info);

    // Display size: the pixel height with the width widened to the display aspect (0 = square pixels).
    uint64_t dispW = fmt_.width, dispH = fmt_.height;
    if (fmt_.displayAspect > 0 && fmt_.height > 0)
        dispW = uint64_t(std::llround(double(fmt_.height) * double(fmt_.displayAspect)));

    Bytes video;
    putUInt(video, 0xB0, fmt_.width);
    putUInt(video, 0xBA, fmt_.height);
    putUInt(video, 0x54B2, 0);   // DisplayUnit: pixels
    putUInt(video, 0x54B0, dispW);
    putUInt(video, 0x54BA, dispH);
    const uint8_t colourSpace[4] = {'B', 'G', 'R', 0x00};
    putBinary(video, 0x2EB524, colourSpace, sizeof colourSpace);

    Bytes vTrack;
    putUInt(vTrack, 0xD7, 1);        // TrackNumber
    putUInt(vTrack, 0x73C5, 1);      // TrackUID
    putUInt(vTrack, 0x83, 1);        // TrackType: video
    putUInt(vTrack, 0x9C, 0);        // FlagLacing
    if (fmt_.fps > 0)
        putUInt(vTrack, 0x23E383, uint64_t(std::llround(1e9 / fmt_.fps)));   // DefaultDuration
    putString(vTrack, 0x86, "V_UNCOMPRESSED");
    putMaster(vTrack, 0xE0, video);

    Bytes audio;
    putFloat64(audio, 0xB5, double(fmt_.sampleRate));
    putUInt(audio, 0x9F, 2);         // Channels
    putUInt(audio, 0x6264, 16);      // BitDepth

    Bytes aTrack;
    putUInt(aTrack, 0xD7, 2);
    putUInt(aTrack, 0x73C5, 2);
    putUInt(aTrack, 0x83, 2);        // TrackType: audio
    putUInt(aTrack, 0x9C, 0);
    putString(aTrack, 0x86, "A_PCM/INT/LIT");
    putMaster(aTrack, 0xE1, audio);

    Bytes tracks;
    putMaster(tracks, 0xAE, vTrack);
    putMaster(tracks, 0xAE, aTrack);
    putMaster(buf_, 0x1654AE6B, tracks);

    headerDone_ = true;
    return emit();
}

void MkvStream::beginCluster(int64_t tsUs)
{
    putId(buf_, 0x1F43B675);
    putUnknownSize(buf_);
    putUInt(buf_, 0xE7, uint64_t(tsUs));
    clusterOpen_ = true;
    clusterTsUs_ = tsUs;
}

// Appends a SimpleBlock's header (keyframe, no lacing) for a payload of `size` bytes to buf_; the caller has opened a cluster
// whose timestamp is within int16 range of tsUs.
void MkvStream::putBlockHeader(uint8_t track, int64_t tsUs, size_t size)
{
    int16_t rel = int16_t(tsUs - clusterTsUs_);
    putId(buf_, 0xA3);
    putSize(buf_, 4 + size);
    buf_.push_back(uint8_t(0x80 | track));
    buf_.push_back(uint8_t(uint16_t(rel) >> 8));
    buf_.push_back(uint8_t(uint16_t(rel) & 0xFF));
    buf_.push_back(0x80);   // flags: keyframe, no lacing
}

bool MkvStream::writeBlock(uint8_t track, int64_t tsUs, const uint8_t* data, size_t size)
{
    putBlockHeader(track, tsUs, size);
    buf_.insert(buf_.end(), data, data + size);
    return emit();
}

bool MkvStream::writeVideo(int64_t ptsNs, const uint32_t* pixels)
{
    if (failed_ || !headerDone_ || !pixels)
        return false;
    buf_.clear();
    int64_t tsUs = nsToUs(ptsNs);
    beginCluster(tsUs);

    // The block header goes out on its own, then the pixels in chunks through one small buffer (a frame can be 44 MB: it is neither
    // allocated nor copied whole).  The bytes on the wire are those of one SimpleBlock.
    const size_t count = size_t(fmt_.width) * fmt_.height;
    putBlockHeader(1, tsUs, count * 4);
    if (!emit())
        return false;
    constexpr size_t kChunkPixels = 16384;   // 64 KiB
    if (chunk_.size() != kChunkPixels * 4)
        chunk_.assign(kChunkPixels * 4, 0);
    for (size_t at = 0; at < count; at += kChunkPixels) {
        const size_t n = std::min(kChunkPixels, count - at);
        uint8_t* out = chunk_.data();
        for (size_t i = 0; i < n; ++i) {
            const uint32_t p = pixels[at + i];
            out[i * 4 + 0] = uint8_t(p);         // B
            out[i * 4 + 1] = uint8_t(p >> 8);    // G
            out[i * 4 + 2] = uint8_t(p >> 16);   // R
            out[i * 4 + 3] = 0;                  // X
        }
        if (!sink_ || !sink_(out, n * 4)) {
            failed_ = true;
            return false;
        }
    }
    return true;
}

bool MkvStream::writeAudio(int64_t ptsSamples, const int16_t* stereo, size_t frames)
{
    if (failed_ || !headerDone_ || (!stereo && frames) || fmt_.sampleRate == 0)
        return false;
    buf_.clear();
    int64_t tsUs = ptsSamples <= 0 ? 0 : int64_t(double(ptsSamples) * 1e6 / double(fmt_.sampleRate));
    int64_t rel = tsUs - clusterTsUs_;
    if (!clusterOpen_ || rel < INT16_MIN || rel > INT16_MAX)
        beginCluster(tsUs);

    Bytes pcm(frames * 4);
    for (size_t i = 0; i < frames * 2; ++i) {
        uint16_t s = uint16_t(stereo[i]);
        pcm[i * 2 + 0] = uint8_t(s & 0xFF);
        pcm[i * 2 + 1] = uint8_t(s >> 8);
    }
    return writeBlock(2, tsUs, pcm.data(), pcm.size());
}

}  // namespace vj::rec
