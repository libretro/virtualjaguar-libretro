// Image files for the overlay tests (#1272): a PNG and an animated GIF written by hand (stored deflate, a clear code before every LZW pixel),
// so the tests need no fixtures and no encoder.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

inline uint32_t crcOf(const std::string& d)
{
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char ch : d) {
        c ^= ch;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
inline void be32(std::string& s, uint32_t v)
{
    for (int i = 3; i >= 0; --i) s += char((v >> (8 * i)) & 255u);
}
inline std::string chunk(const char* type, const std::string& data)
{
    std::string c;
    be32(c, uint32_t(data.size()));
    std::string td = std::string(type, 4) + data;
    c += td;
    be32(c, crcOf(td));
    return c;
}
// A PNG of w x h RGBA pixels (stored deflate blocks).
inline std::string makePng(int w, int h, const std::vector<uint32_t>& argb)
{
    std::string raw;
    for (int y = 0; y < h; ++y) {
        raw += '\0';
        for (int x = 0; x < w; ++x) {
            const uint32_t p = argb[size_t(y) * size_t(w) + size_t(x)];
            raw += char((p >> 16) & 255u);
            raw += char((p >> 8) & 255u);
            raw += char(p & 255u);
            raw += char(p >> 24);
        }
    }
    std::string z = "\x78\x01";
    for (size_t i = 0; i < raw.size() || i == 0;) {
        const size_t n = std::min<size_t>(65535, raw.size() - i);
        const bool last = i + n >= raw.size();
        z += char(last ? 1 : 0);
        z += char(n & 255);
        z += char(n >> 8);
        z += char(~n & 255);
        z += char((~n >> 8) & 255);
        z += raw.substr(i, n);
        i += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;
    for (unsigned char ch : raw) {
        a = (a + ch) % 65521;
        b = (b + a) % 65521;
    }
    be32(z, (b << 16) | a);
    std::string ihdr;
    be32(ihdr, uint32_t(w));
    be32(ihdr, uint32_t(h));
    ihdr += std::string("\x08\x06\x00\x00\x00", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdr) + chunk("IDAT", z) + chunk("IEND", "");
}
// An animated GIF: a w x h picture of one palette index per frame, delays in 1/100 s, with the LZW codes the simplest way (a clear code
// before every pixel, so the code size never grows).
// loops: -1 = no loop extension (a browser plays it once); 0 = for ever; n = the NETSCAPE2.0 count.
inline std::string makeGif(int w, int h, const std::vector<int>& frameColor, const std::vector<int>& delayCs, int loops = -1)
{
    std::string g = "GIF89a";
    auto le16 = [&](int v) {
        g += char(v & 255);
        g += char(v >> 8);
    };
    le16(w);
    le16(h);
    g += char(0x81);   // a global table of 4 colours
    g += '\0';
    g += '\0';
    const unsigned char pal[4][3] = {{255, 0, 0}, {0, 0, 255}, {0, 255, 0}, {255, 255, 255}};
    for (auto& c : pal) g += std::string(reinterpret_cast<const char*>(c), 3);
    if (loops >= 0) {
        g += std::string("\x21\xFF\x0B", 3) + "NETSCAPE2.0" + std::string("\x03\x01", 2);
        le16(loops);
        g += '\0';
    }
    for (size_t f = 0; f < frameColor.size(); ++f) {
        g += std::string("\x21\xF9\x04\x00", 4);
        le16(delayCs[f]);
        g += std::string("\x00\x00", 2);
        g += char(0x2C);
        le16(0);
        le16(0);
        le16(w);
        le16(h);
        g += '\0';
        g += char(2);
        std::string bits;
        uint32_t acc = 0;
        int n = 0;
        auto put = [&](uint32_t code) {
            acc |= code << n;
            n += 3;
            while (n >= 8) {
                bits += char(acc & 255u);
                acc >>= 8;
                n -= 8;
            }
        };
        for (int i = 0; i < w * h; ++i) {
            put(4);
            put(uint32_t(frameColor[f]));
        }
        put(5);
        if (n > 0) bits += char(acc & 255u);
        for (size_t i = 0; i < bits.size(); i += 255) {
            const size_t k = std::min<size_t>(255, bits.size() - i);
            g += char(k);
            g += bits.substr(i, k);
        }
        g += '\0';
    }
    g += char(0x3B);
    return g;
}

