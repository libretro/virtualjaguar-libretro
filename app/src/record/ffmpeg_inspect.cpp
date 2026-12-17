#include "record/ffmpeg_inspect.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "record/path_utf8.h"
#include "record/proc.h"

namespace vj::rec {

namespace {

// The text of the last non-empty line, trimmed.
std::string lastLine(const std::string& s)
{
    std::string last, cur;
    for (char c : s) {
        if (c == '\n' || c == '\r') {
            if (!cur.empty()) last = cur;
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) last = cur;
    const size_t a = last.find_first_not_of(" \t");
    return a == std::string::npos ? std::string() : last.substr(a);
}

// A decimal number at the start of `s` (digits and one dot); `used` = its length, 0 when there is none.
double number(const std::string& s, size_t& used)
{
    size_t i = 0;
    bool dot = false;
    while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || (!dot && s[i] == '.'))) {
        if (s[i] == '.') dot = true;
        ++i;
    }
    used = i;
    if (!i) return 0.0;
    std::istringstream in(s.substr(0, i));
    in.imbue(std::locale::classic());   // a dot, whatever LC_NUMERIC says
    double v = 0;
    in >> v;
    return v;
}

// "HH:MM:SS.xx" -> seconds; -1 for "N/A" or anything else.
double parseClock(const std::string& s)
{
    unsigned h = 0, m = 0;
    size_t i = 0;
    auto num = [&](unsigned& v) {
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) v = v * 10 + unsigned(s[i++] - '0');
        return true;
    };
    if (!num(h) || i >= s.size() || s[i++] != ':' || !num(m) || i >= s.size() || s[i++] != ':') return -1;
    double sec = 0;
    unsigned whole = 0;
    if (!num(whole)) return -1;
    sec = whole;
    if (i < s.size() && s[i] == '.') {
        ++i;
        double scale = 0.1;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            sec += (s[i++] - '0') * scale;
            scale /= 10;
        }
    }
    return h * 3600.0 + m * 60.0 + sec;
}

// "<w>x<h>" as ffmpeg prints a picture size: both decimal, preceded by a space or comma and followed by a comma, space or '['
// (so the "0x31637661" of a codec tag is not one).
bool findSize(const std::string& line, unsigned& w, unsigned& h)
{
    for (size_t i = 0; i < line.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(line[i])) || (i > 0 && line[i - 1] != ' ' && line[i - 1] != ',')) continue;
        size_t j = i;
        unsigned long a = 0;
        while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j])) && a < 100000) a = a * 10 + (unsigned long)(line[j++] - '0');
        if (j >= line.size() || line[j] != 'x' || j == i) continue;
        size_t k = ++j;
        unsigned long b = 0;
        while (k < line.size() && std::isdigit(static_cast<unsigned char>(line[k])) && b < 100000) b = b * 10 + (unsigned long)(line[k++] - '0');
        if (k == j || (k < line.size() && line[k] != ',' && line[k] != ' ' && line[k] != '[')) continue;
        if (a == 0 || b == 0) continue;
        w = (unsigned)a;
        h = (unsigned)b;
        return true;
    }
    return false;
}

}  // namespace

bool parseInputInfo(const std::string& text, InputInfo& out, std::string& err)
{
    InputInfo info;
    bool haveInput = false, haveVideo = false, inVideo = false;
    double rotation = 0;   // degrees, from the video stream's display matrix (or the older "rotate" tag)
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.compare(0, 10, "  Stream #") == 0) inVideo = false;   // (set again below for the chosen picture)
        if (inVideo && line.compare(0, 10, "  Stream #") != 0) {
            // "      Display Matrix: rotation of -90.00 degrees" (side data) or "    rotate          : 90" (metadata of older files)
            const size_t r = line.find("rotation of ");
            if (r != std::string::npos) {
                size_t used = 0;
                const bool neg = line.compare(r + 12, 1, "-") == 0;
                const double v = number(line.substr(r + 12 + (neg ? 1 : 0)), used);
                if (used) rotation = neg ? -v : v;
            } else {
                const size_t t = line.find_first_not_of(' ');
                const size_t c = line.find(':');
                if (t != std::string::npos && c != std::string::npos && line.compare(t, 6, "rotate") == 0) {
                    size_t used = 0;
                    const size_t b = line.find_first_not_of(' ', c + 1);
                    const bool neg = b != std::string::npos && line[b] == '-';
                    const double v = b == std::string::npos ? 0.0 : number(line.substr(b + (neg ? 1 : 0)), used);
                    if (used) rotation = neg ? -v : v;
                }
            }
            continue;
        }
        if (line.compare(0, 7, "Input #") == 0) {
            haveInput = true;
        } else if (haveInput && info.durationSec == 0 && line.compare(0, 12, "  Duration: ") == 0) {
            const double d = parseClock(line.substr(12, line.find(',') == std::string::npos ? std::string::npos : line.find(',') - 12));
            if (d > 0) info.durationSec = d;
        } else if (haveInput && !haveVideo && line.find(": Video: ") != std::string::npos && line.compare(0, 12, "  Stream #0:") == 0) {
            if (line.find("(attached pic)") != std::string::npos) continue;   // cover art is not the picture
            const size_t v = line.find(": Video: ") + 9;
            const size_t codecEnd = line.find_first_of(" ,(", v);
            const std::string codec = line.substr(v, codecEnd == std::string::npos ? std::string::npos : codecEnd - v);
            if (findSize(line.substr(v), info.width, info.height)) {
                haveVideo = true;
                inVideo = true;
                info.videoCodec = codec;
                const size_t dar = line.find("DAR ");
                if (dar != std::string::npos) {
                    size_t used = 0;
                    const double n = number(line.substr(dar + 4), used);
                    if (used && dar + 4 + used < line.size() && line[dar + 4 + used] == ':') {
                        size_t used2 = 0;
                        const double d = number(line.substr(dar + 5 + used), used2);
                        if (used2 && n > 0 && d > 0) info.displayAspect = n / d;
                    }
                }
                // "60.05 fps" (an unknown rate prints no such token); "tbr" would be the container's guess, not the stream's rate.
                const size_t fps = line.find(" fps");
                if (fps != std::string::npos) {
                    size_t b = fps;
                    while (b > 0 && (std::isdigit(static_cast<unsigned char>(line[b - 1])) || line[b - 1] == '.')) --b;
                    size_t used = 0;
                    const double f = number(line.substr(b, fps - b), used);
                    if (used && f > 0) info.fps = f;
                }
            }
        } else if (haveInput && line.compare(0, 12, "  Stream #0:") == 0 && line.find(": Audio: ") != std::string::npos) {
            if (!info.hasAudio) {   // the first one: the one an export maps
                const size_t a = line.find(": Audio: ") + 9;
                const size_t e = line.find_first_of(" ,(", a);
                info.audioCodec = line.substr(a, e == std::string::npos ? std::string::npos : e - a);
            }
            info.hasAudio = true;
        }
    }
    if (!haveInput) {
        const std::string why = lastLine(text);
        err = why.empty() ? "ffmpeg could not read the file" : "ffmpeg could not read the file: " + why;
        return false;
    }
    if (!haveVideo) {
        err = "The file has no video stream";
        return false;
    }
    // ffmpeg turns a picture whose display matrix says 90 or 270 degrees upright when it re-encodes, so the picture the encoder gets has
    // the width and height swapped, and so does its shape.
    const long turn = std::lround(std::fabs(rotation));
    if (turn % 180 == 90) {
        std::swap(info.width, info.height);
        if (info.displayAspect > 0) info.displayAspect = 1.0 / info.displayAspect;
        info.rotated = true;
    }
    out = info;
    return true;
}

FrameTimingParser::FrameTimingParser(const FrameTimingLimits& limits) : lim_(limits) {}

bool FrameTimingParser::feed(const char* data, size_t size)
{
    for (size_t i = 0; i < size && limit_ == Limit::None; ++i) {
        if (++bytes_ > lim_.maxBytes) {
            limit_ = Limit::Bytes;
            break;
        }
        const char c = data[i];
        if (c == '\n') {
            line();
            line_.clear();
            lineTooLong_ = false;
        } else if (line_.size() < 1024) {
            line_ += c;
        } else {
            lineTooLong_ = true;   // no line of a listing is this long: not one of its lines (and never held)
        }
    }
    return limit_ == Limit::None;
}

void FrameTimingParser::line()
{
    if (lineTooLong_) return;
    std::string& line = line_;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.compare(0, 4, "#tb ") == 0) {   // "#tb 0: 1/1000"
        const size_t c = line.find(':');
        const size_t sl = line.find('/', c == std::string::npos ? 0 : c);
        if (c == std::string::npos || sl == std::string::npos || t_.tbDen > 0) return;   // the first stream's only
        t_.tbNum = std::strtoll(line.c_str() + c + 1, nullptr, 10);
        t_.tbDen = std::strtoll(line.c_str() + sl + 1, nullptr, 10);
    } else if (line.compare(0, 9, "#stream#,") == 0) {   // "#stream#, dts, pts, duration, size, hash"
        int col = 0;
        size_t b = 0;
        while (b <= line.size()) {
            size_t e = line.find(',', b);
            if (e == std::string::npos) e = line.size();
            size_t s0 = line.find_first_not_of(' ', b);
            if (s0 != std::string::npos && s0 < e && line.compare(s0, 3, "pts") == 0 && e - s0 == 3) ptsCol_ = col;
            ++col;
            b = e + 1;
        }
    } else if (!line.empty() && line[0] != '#') {
        if (++rows_ > lim_.maxPackets) {   // every packet line counts, with a time or without: each is work, and the file is that long
            limit_ = Limit::Packets;
            return;
        }
        int col = 0;
        size_t b = 0;
        long long pts = 0;
        bool have = false;
        while (b <= line.size()) {
            size_t e = line.find(',', b);
            if (e == std::string::npos) e = line.size();
            if (col == ptsCol_) {
                char* endp = nullptr;
                const char* s0 = line.c_str() + b;
                pts = std::strtoll(s0, &endp, 10);
                have = endp != s0;
                break;
            }
            ++col;
            b = e + 1;
        }
        if (!have || pts == std::numeric_limits<long long>::min()) return;   // "N/A" (or ffmpeg's none-value): says nothing about the rate
        if (!any_ || pts < t_.firstPts) t_.firstPts = pts;
        if (!any_ || pts > t_.lastPts) t_.lastPts = pts;
        any_ = true;
        ++t_.packets;
        all_.push_back(pts);
    }
}

std::string FrameTimingParser::limitText() const
{
    if (limit_ == Limit::Packets) return "The recording is too long to check its picture times (more than " + std::to_string(lim_.maxPackets) + " pictures)";
    if (limit_ == Limit::Bytes) return "The recording is too long to check its picture times (ffmpeg's list of them passed " + std::to_string(lim_.maxBytes >> 20) + " MB)";
    return std::string();
}

bool FrameTimingParser::finish(FrameTiming& out)
{
    if (limit_ != Limit::None) return false;
    if (!line_.empty()) {   // a last line with no newline
        line();
        line_.clear();
        if (limit_ != Limit::None) return false;
    }
    FrameTiming t = t_;
    std::vector<long long>& all = all_;
    if (!t.ok()) return false;
    // Even spacing (pictures come in decode order: sort them into presentation order first).
    if (all.size() > 2) {
        std::sort(all.begin(), all.end());
        const double step = double(all.back() - all.front()) / double(all.size() - 1);
        long long minStep = all[1] - all[0], maxStep = minStep;
        double worst = 0;
        for (size_t i = 0; i < all.size(); ++i) {
            worst = std::max(worst, std::fabs(double(all[i] - all.front()) - double(i) * step));
            if (i) {
                minStep = std::min(minStep, all[i] - all[i - 1]);
                maxStep = std::max(maxStep, all[i] - all[i - 1]);
            }
        }
        // Steps of at most a tick or so are the time base as coarse as the frame period: there a step of two among steps of one is a lost
        // picture, not rounding (rounding shows only when the period is not a whole number of ticks, which a base this coarse never is).
        t.evenlySpaced = worst <= 1.0 + 1e-6 && maxStep - minStep <= 1 && !(minStep <= 1 && maxStep != minStep);
    }
    out = t;
    return true;
}

bool parseFrameTiming(const std::string& text, FrameTiming& out)
{
    FrameTimingLimits unlimited;
    unlimited.maxBytes = unlimited.maxPackets = std::numeric_limits<unsigned long long>::max();
    FrameTimingParser p(unlimited);
    p.feed(text.data(), text.size());
    return p.finish(out);
}

bool inspectFrameTiming(const std::string& ffmpegPath, const std::string& file, const std::atomic<bool>* cancel, FrameTiming& out, std::string& err,
                        const FrameTimingLimits& limits)
{
    Child ff;   // (its destructor kills and reaps it however this ends)
    std::string serr;
    if (!ff.spawnStreaming({ffmpegPath, "-hide_banner", "-nostdin", "-v", "error", "-i", absoluteOperand(file), "-map", "0:V:0", "-c", "copy", "-f", "framecrc", "-"}, serr)) {
        err = "Could not start ffmpeg: " + serr;
        return false;
    }
    FrameTimingParser parser(limits);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    std::vector<char> buf(64 * 1024);
    bool eof = false;
    while (!eof) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            err = "Cancelled";
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            err = "ffmpeg took too long to read the file";
            return false;
        }
        const size_t n = ff.readOut(buf.data(), buf.size(), eof);
        if (n == 0) {
            if (!eof) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (!parser.feed(buf.data(), n)) {
            err = parser.limitText();
            return false;
        }
    }
    int code = -1;
    while (!ff.wait(20, code)) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            err = "Cancelled";
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            err = "ffmpeg took too long to read the file";
            return false;
        }
    }
    const bool parsed = parser.finish(out);
    if (parser.limit() != FrameTimingParser::Limit::None) {   // (the last line, with no newline, may be the one past the limit)
        err = parser.limitText();
        return false;
    }
    if (code != 0 || !parsed) {
        err = "ffmpeg did not report the picture timing";
        return false;
    }
    return true;
}

bool inspectInput(const std::string& ffmpegPath, const std::string& file, const std::atomic<bool>* cancel, InputInfo& out, std::string& err)
{
    const ProcResult r = runCapture({ffmpegPath, "-hide_banner", "-nostdin", "-i", absoluteOperand(file)}, 20000, cancel);
    if (!r.started) {
        err = "Could not start ffmpeg: " + r.err;
        return false;
    }
    if (r.cancelled) {
        err = "Cancelled";
        return false;
    }
    if (r.timedOut) {
        err = "ffmpeg took too long to read the file";
        return false;
    }
    return parseInputInfo(r.err, out, err);
}

void ProgressParser::feed(const char* data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        const char c = data[i];
        if (c != '\n' && c != '\r') {
            if (line_.size() < 256) line_ += c;
            continue;
        }
        const size_t eq = line_.find('=');
        if (eq != std::string::npos) {
            const std::string key = line_.substr(0, eq), val = line_.substr(eq + 1);
            if (key == "out_time_us" || key == "out_time_ms") {   // (out_time_ms is microseconds too: ffmpeg's long-standing misnomer)
                char* e = nullptr;
                const long long v = std::strtoll(val.c_str(), &e, 10);
                if (e != val.c_str() && *e == '\0') outTimeUs_ = std::max(v, 0LL);   // "N/A" before the first frame: ignored
            } else if (key == "progress" && val == "end") {
                ended_ = true;
            }
        }
        line_.clear();
    }
}

double ProgressParser::fraction(double durationSec) const
{
    if (durationSec <= 0 || outTimeUs_ < 0) return -1;
    const double f = double(outTimeUs_) / (durationSec * 1e6);
    return std::clamp(f, 0.0, ended_ ? 1.0 : 0.99);
}

}  // namespace vj::rec
