// MkvStream (#1261): byte-level checks, and --emit <file> <frames> which writes a stream for the real-ffmpeg test
// (cmake/record_mkv_ffmpeg.cmake).  --emit also writes <file>.video and <file>.audio: the bytes ffmpeg must hand back.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "record/mkv_stream.h"

using vj::rec::Format;
using vj::rec::MkvStream;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using Bytes = std::vector<unsigned char>;

static Bytes g_out;
static bool collect(const void* d, size_t n)
{
    const unsigned char* p = static_cast<const unsigned char*>(d);
    g_out.insert(g_out.end(), p, p + n);
    return true;
}

static long find(const Bytes& hay, const void* needle, size_t n, size_t from = 0)
{
    for (size_t i = from; i + n <= hay.size(); ++i)
        if (std::memcmp(&hay[i], needle, n) == 0)
            return long(i);
    return -1;
}
static long findStr(const Bytes& hay, const char* s) { return find(hay, s, std::strlen(s)); }

static void unitTests()
{
    Format f;
    f.width = 4;
    f.height = 2;
    f.fps = 60;
    f.sampleRate = 48000;
    f.displayAspect = 4.0f / 3.0f;

    g_out.clear();
    MkvStream s(collect, f);
    CHECK(s.writeHeader());
    const unsigned char ebml[] = {0x1A, 0x45, 0xDF, 0xA3};
    CHECK(g_out.size() > 4 && std::memcmp(g_out.data(), ebml, 4) == 0);
    CHECK(findStr(g_out, "matroska") >= 0);
    CHECK(findStr(g_out, "V_UNCOMPRESSED") >= 0);
    CHECK(findStr(g_out, "A_PCM/INT/LIT") >= 0);
    const unsigned char colourSpace[] = {0x2E, 0xB5, 0x24, 0x84, 'B', 'G', 'R', 0x00};
    CHECK(find(g_out, colourSpace, sizeof colourSpace) >= 0);
    const unsigned char scale[] = {0x2A, 0xD7, 0xB1, 0x82, 0x03, 0xE8};   // TimestampScale = 1000
    CHECK(find(g_out, scale, sizeof scale) >= 0);
    const unsigned char dispW[] = {0x54, 0xB0, 0x81, 0x03};               // 2 * 4/3 rounds to 3
    CHECK(find(g_out, dispW, sizeof dispW) >= 0);
    const unsigned char cluster[] = {0x1F, 0x43, 0xB6, 0x75};
    CHECK(find(g_out, cluster, 4) < 0);

    uint32_t px[8];
    for (int i = 0; i < 8; ++i)
        px[i] = 0xFF000000u | uint32_t(0x010203 * (i + 1));   // X = 0xFF, B = i+3 ... in the low bytes
    size_t before = g_out.size();
    CHECK(s.writeVideo(16652, px));
    long c = find(g_out, cluster, 4, before);
    CHECK(c >= 0);
    if (c >= 0) {
        // Cluster id, unknown size (8 bytes), then the Timestamp element E7 81 10 (= 16 us).
        const unsigned char ts[] = {0xE7, 0x81, 0x10};
        CHECK(size_t(c) + 4 + 8 + 3 <= g_out.size() && std::memcmp(&g_out[size_t(c) + 12], ts, 3) == 0);
    }
    Bytes expect;
    for (int i = 0; i < 8; ++i) {
        expect.push_back(uint8_t(px[i]));
        expect.push_back(uint8_t(px[i] >> 8));
        expect.push_back(uint8_t(px[i] >> 16));
        expect.push_back(0);
    }
    CHECK(find(g_out, expect.data(), expect.size(), before) >= 0);

    int16_t pcm[4] = {1, -2, 3, -4};
    // Audio at sample 800 = 16666 us, 16650 us (0x410A) after the open cluster: a SimpleBlock on track 2, keyframe, no new cluster.
    before = g_out.size();
    CHECK(s.writeAudio(800, pcm, 2));
    const unsigned char aBlock[] = {0xA3, 0x8C, 0x82, 0x41, 0x0A, 0x80, 0x01, 0x00, 0xFE, 0xFF, 0x03, 0x00, 0xFC, 0xFF};
    CHECK(g_out.size() - before == sizeof aBlock && std::memcmp(&g_out[before], aBlock, sizeof aBlock) == 0);

    // Audio before the cluster's timestamp: a negative relative offset (-16 us = 0xFFF0), still the same cluster.
    before = g_out.size();
    CHECK(s.writeAudio(0, pcm, 2));
    const unsigned char aNeg[] = {0xA3, 0x8C, 0x82, 0xFF, 0xF0, 0x80, 0x01, 0x00, 0xFE, 0xFF, 0x03, 0x00, 0xFC, 0xFF};
    CHECK(g_out.size() - before == sizeof aNeg && std::memcmp(&g_out[before], aNeg, sizeof aNeg) == 0);

    // More than 32.767 ms ahead: a new Cluster at 1 s (E7 83 0F 42 40) and the block at offset 0.
    before = g_out.size();
    CHECK(s.writeAudio(48000, pcm, 2));
    const unsigned char ahead[] = {0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xE7, 0x83, 0x0F, 0x42, 0x40,
                                   0xA3, 0x8C, 0x82, 0x00, 0x00, 0x80, 0x01, 0x00, 0xFE, 0xFF, 0x03, 0x00, 0xFC, 0xFF};
    CHECK(g_out.size() - before == sizeof ahead && std::memcmp(&g_out[before], ahead, sizeof ahead) == 0);

    // More than 32.768 ms behind that cluster: another new Cluster, at 0.
    before = g_out.size();
    CHECK(s.writeAudio(0, pcm, 2));
    const unsigned char behind[] = {0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xE7, 0x81, 0x00,
                                    0xA3, 0x8C, 0x82, 0x00, 0x00, 0x80, 0x01, 0x00, 0xFE, 0xFF, 0x03, 0x00, 0xFC, 0xFF};
    CHECK(g_out.size() - before == sizeof behind && std::memcmp(&g_out[before], behind, sizeof behind) == 0);

    // Audio with no cluster open yet starts one at its own time (sample 48000 = 1 s).
    g_out.clear();
    MkvStream first(collect, f);
    CHECK(first.writeHeader());
    before = g_out.size();
    CHECK(first.writeAudio(48000, pcm, 2));
    CHECK(g_out.size() - before == sizeof ahead && std::memcmp(&g_out[before], ahead, sizeof ahead) == 0);

    // A dead reader: the first failing write and everything after it return false.
    int calls = 0;
    MkvStream dead([&](const void*, size_t) { return ++calls < 2; }, f);
    CHECK(dead.writeHeader());        // call 1 succeeds
    CHECK(!dead.writeVideo(0, px));   // call 2 fails
    int seen = calls;
    CHECK(!dead.writeVideo(1000, px));
    CHECK(!dead.writeAudio(0, pcm, 2));
    CHECK(!dead.writeHeader());
    CHECK(calls == seen);             // a dead sink is never called again

    // A frame larger than the conversion chunk (20000 pixels > 16384) goes out as the block header and then the pixels, in several
    // writes, and the bytes are those of one SimpleBlock: header (A3, size, track 1, time, flags), then B G R 0 for every pixel.
    {
        Format big = f;
        big.width = 200;
        big.height = 100;
        std::vector<uint32_t> pix(size_t(big.width) * big.height);
        for (size_t i = 0; i < pix.size(); ++i) pix[i] = 0xFF000000u | uint32_t(i * 2654435761u);
        g_out.clear();
        int writes = 0;
        MkvStream bs([&](const void* d, size_t n) { ++writes; return collect(d, n); }, big);
        CHECK(bs.writeHeader());
        const int headerWrites = writes;
        CHECK(bs.writeVideo(16652, pix.data()));
        CHECK(writes - headerWrites >= 3);   // block header + two chunks (the cluster header is in the first)
        const size_t payload = pix.size() * 4;
        CHECK(g_out.size() > payload + 4);
        if (g_out.size() > payload + 4) {
            const size_t at = g_out.size() - payload;
            Bytes want;
            for (uint32_t p : pix) {
                want.push_back(uint8_t(p));
                want.push_back(uint8_t(p >> 8));
                want.push_back(uint8_t(p >> 16));
                want.push_back(0);
            }
            CHECK(std::memcmp(&g_out[at], want.data(), payload) == 0);
            CHECK(g_out[at - 4] == 0x81 && g_out[at - 3] == 0x00 && g_out[at - 2] == 0x00 && g_out[at - 1] == 0x80);   // track 1, +0 us, keyframe
            // The element's size counts the four header bytes and the pixels: 80004 as an EBML size of three bytes.
            const unsigned char size[] = {0xA3, 0x20 | (80004 >> 16), uint8_t(80004 >> 8), uint8_t(80004 & 0xFF)};
            CHECK(std::memcmp(&g_out[at - 4 - 3], &size[1], 3) == 0 && g_out[at - 4 - 4] == 0xA3);
        }
        // A reader that goes away between two chunks stops the frame and is never written to again.
        int n = 0;
        MkvStream cut([&](const void*, size_t) { return ++n < 4; }, big);   // header, block header, chunk 1 succeed (3 writes); chunk 2 fails
        CHECK(cut.writeHeader());
        CHECK(!cut.writeVideo(0, pix.data()));
        const int after = n;
        CHECK(!cut.writeVideo(1000, pix.data()) && n == after);
    }
}

// 8x6 frame `n`: every pixel carries the frame number and its index, X byte 0xFF on input.
static int emit(const char* path, int frames)
{
    const unsigned W = 8, H = 6, kAudio = 800;
    Format f;
    f.width = W;
    f.height = H;
    f.fps = 60;
    f.sampleRate = 48000;
    f.displayAspect = 4.0f / 3.0f;

    std::FILE* mkv = std::fopen(path, "wb");
    std::FILE* vid = std::fopen((std::string(path) + ".video").c_str(), "wb");
    std::FILE* aud = std::fopen((std::string(path) + ".audio").c_str(), "wb");
    if (!mkv || !vid || !aud) {
        std::printf("FAIL cannot open outputs for %s\n", path);
        return 1;
    }
    MkvStream s([mkv](const void* d, size_t n) { return std::fwrite(d, 1, n, mkv) == n; }, f);
    bool ok = s.writeHeader();
    for (int n = 0; n < frames && ok; ++n) {
        std::vector<uint32_t> px(W * H);
        for (unsigned i = 0; i < W * H; ++i) {
            px[i] = 0xFF000000u | ((uint32_t(n * 40 + 7) & 0xFF) << 16) | ((i * 5 & 0xFF) << 8) | ((n * 31 + i * 3) & 0xFF);
            unsigned char b[4] = {uint8_t(px[i]), uint8_t(px[i] >> 8), uint8_t(px[i] >> 16), 0};
            std::fwrite(b, 1, 4, vid);
        }
        std::vector<int16_t> pcm(kAudio * 2);
        for (unsigned i = 0; i < kAudio * 2; ++i)
            pcm[i] = int16_t(int(i) * 37 + n * 1001 - 20000);
        std::fwrite(pcm.data(), sizeof(int16_t), pcm.size(), aud);   // host little-endian == s16le on every supported target
        ok = s.writeVideo(int64_t(n) * 1000000000 / 60, px.data()) && s.writeAudio(int64_t(n) * kAudio, pcm.data(), kAudio);
    }
    std::fclose(mkv);
    std::fclose(vid);
    std::fclose(aud);
    if (!ok) {
        std::printf("FAIL writer reported an error\n");
        return 1;
    }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 4 && std::strcmp(argv[1], "--emit") == 0)
        return emit(argv[2], std::atoi(argv[3]));
    unitTests();
    if (g_failures) {
        std::printf("FAIL record_mkv_unit: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("PASS record_mkv_unit\n");
    return 0;
}
