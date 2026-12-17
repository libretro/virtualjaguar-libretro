#include "record/stream_config.h"

#include "record/stream_redact.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <string>
#include <vector>

#ifndef _WIN32
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "config.h"
#include "record/path_utf8.h"
#include "record/proc.h"

namespace vj::rec {

const char* const kStreamKeyEnv = "VJ_STREAM_KEY";

const char* streamProtoName(StreamProto p)
{
    switch (p) {
    case StreamProto::Rtmp: return "RTMP";
    case StreamProto::Rtmps: return "RTMPS";
    case StreamProto::Srt: return "SRT";
    case StreamProto::Whip: return "WHIP";
    default: return "";
    }
}

namespace {
std::string lowerStr(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}
std::string schemeOf(const std::string& s)
{
    const size_t at = s.find("://");
    return at == std::string::npos ? std::string() : lowerStr(s.substr(0, at));
}
}  // namespace

StreamProto streamProtoOf(const std::string& server)
{
    const std::string sc = schemeOf(trim(server));
    if (sc == "rtmp") return StreamProto::Rtmp;
    if (sc == "rtmps") return StreamProto::Rtmps;
    if (sc == "srt") return StreamProto::Srt;
    if (sc == "http" || sc == "https") return StreamProto::Whip;
    return StreamProto::None;
}

const std::vector<StreamPreset>& streamPresets()
{
    static const std::vector<StreamPreset> p = {
        {"720p60 (4500 kbit/s)", 60, 4500, 160, 720},
        {"1080p60 (6000 kbit/s)", 60, 6000, 160, 1080},
        {"720p30 (3000 kbit/s)", 30, 3000, 160, 720},
        {"480p30 (1500 kbit/s)", 30, 1500, 128, 480},
    };
    return p;
}

const StreamPreset* findStreamPreset(const std::string& name)
{
    for (const StreamPreset& p : streamPresets())
        if (p.name == name) return &p;
    return nullptr;
}

const std::vector<StreamService>& streamServices()
{
    // Only what the services' own pages say.  Twitch's developer documentation gives rtmp://<ingest-server>/app/<stream-key>; YouTube's and
    // restream.io's help pages say to copy the URL and the key from their dashboards and give no fixed address, so none is made up here.
    static const std::vector<StreamService> s = {
        {"twitch", "Twitch", "rtmp://<ingest server>/app",
         "Pick an ingest server from Twitch's list (dev.twitch.tv/docs/video-broadcast); the address is rtmp://<ingest server>/app and the stream key is the last part."},
        {"youtube", "YouTube", "",
         "In YouTube Studio, Go live, Stream: copy the stream URL (the lock icon switches it to RTMPS) into Server and the stream key into Key."},
        {"restream", "restream.io", "",
         "In the Restream dashboard, add an RTMP encoder: copy its server URL into Server and its stream key into Key."},
        {"custom", "Custom URL", "",
         "Any ingest address that starts with rtmp://, rtmps://, srt:// or https:// (WHIP).  Leave the key out of the address."},
    };
    return s;
}

void applyStreamPreset(StreamSettings& s, const StreamPreset& p)
{
    s.presetName = p.name;
    s.fps = p.fps;
    s.videoKbps = p.videoKbps;
    s.audioKbps = p.audioKbps;
    s.maxLines = p.maxLines;
}

StreamSettings defaultStreamSettings()
{
    StreamSettings s;
    applyStreamPreset(s, streamPresets().front());
    return s;
}

StreamSettings streamSettingsFromConfig(const vj::Config& c)
{
    StreamSettings s = defaultStreamSettings();
    s.service = c.get("stream.service", s.service);
    s.server = trim(c.get("stream.server", ""));
    s.presetName = c.get("stream.preset", s.presetName);
    s.fps = std::clamp(c.getInt("stream.fps", s.fps), 10, 120);
    s.videoKbps = std::clamp(c.getInt("stream.video_kbps", s.videoKbps), 300, 50000);
    s.audioKbps = std::clamp(c.getInt("stream.audio_kbps", s.audioKbps), 32, 512);
    s.maxLines = std::clamp(c.getInt("stream.max_lines", s.maxLines), 240, 2160);
    s.encoder = c.get("stream.encoder", s.encoder);
    if (s.encoder.empty()) s.encoder = "auto-h264";
    s.pauseEndSeconds = std::clamp(c.getInt("stream.pause_end_seconds", 0), 0, 24 * 3600);
    s.stallSeconds = std::clamp(c.getInt("stream.stall_seconds", s.stallSeconds), 1, 120);
    s.maxReconnects = std::clamp(c.getInt("stream.max_reconnects", s.maxReconnects), 0, 100);
    return s;
}

void streamSettingsToConfig(const StreamSettings& s, vj::Config& c)
{
    c.set("stream.service", s.service);
    c.set("stream.server", s.server);
    c.set("stream.preset", s.presetName);
    c.setInt("stream.fps", s.fps);
    c.setInt("stream.video_kbps", s.videoKbps);
    c.setInt("stream.audio_kbps", s.audioKbps);
    c.setInt("stream.max_lines", s.maxLines);
    c.set("stream.encoder", s.encoder);
    c.setInt("stream.pause_end_seconds", s.pauseEndSeconds);
    c.setInt("stream.stall_seconds", s.stallSeconds);
    c.setInt("stream.max_reconnects", s.maxReconnects);
}

bool isLoopbackAuthority(const std::string& auth)
{
    std::string host = auth, port;
    if (!host.empty() && host[0] == '[') {   // an IPv6 literal: only [::1]
        const size_t close = host.find(']');
        if (close == std::string::npos) return false;
        port = host.substr(close + 1);
        host = host.substr(0, close + 1);
        if (host != "[::1]") return false;
    } else {
        const size_t colon = host.find(':');
        if (colon != std::string::npos) {
            port = host.substr(colon);
            host = host.substr(0, colon);
        }
    }
    if (!port.empty()) {   // ":" and digits
        if (port.size() < 2 || port[0] != ':') return false;
        for (size_t i = 1; i < port.size(); i++)
            if (port[i] < '0' || port[i] > '9') return false;
    }
    host = lowerStr(host);
    if (host == "localhost" || host == "[::1]") return true;
    // Only a plain dotted quad in 127.0.0.0/8: four decimal parts, no leading zeros (octal), no single-number or hex forms, no trailing dot,
    // and nothing else that merely starts with "127." (a DNS name resolves anywhere).
    int parts = 0, first = -1;
    size_t i = 0;
    while (i <= host.size()) {
        const size_t dot = host.find('.', i);
        const std::string part = host.substr(i, dot == std::string::npos ? std::string::npos : dot - i);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part[0] == '0')) return false;
        int v = 0;
        for (char c : part) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        if (v > 255) return false;
        if (parts == 0) first = v;
        ++parts;
        if (dot == std::string::npos) break;
        i = dot + 1;
    }
    return parts == 4 && first == 127;
}

std::string serverProblem(const std::string& serverIn)
{
    const std::string server = trim(serverIn);
    if (server.empty()) return "Enter the ingest address (for example rtmp://host/app).";
    if (server.find_first_of(" \t\r\n\"") != std::string::npos) return "The ingest address cannot contain blanks or quotes.";
    const StreamProto p = streamProtoOf(server);
    if (p == StreamProto::None) return "The ingest address must start with rtmp://, rtmps://, srt:// or https:// (WHIP).";
    const size_t sep = server.find("://");
    const size_t slash = server.find_first_of("/?#", sep + 3);
    const std::string auth = server.substr(sep + 3, slash == std::string::npos ? std::string::npos : slash - (sep + 3));
    if (auth.empty()) return "The ingest address has no host.";
    if (auth.find('@') != std::string::npos) return "Take the user name and password out of the address: the key field holds secrets.";
    if (schemeOf(server) == "http") {   // WHIP carries the stream key as a bearer token: plain HTTP is for an ingest on this machine only
        if (!isLoopbackAuthority(auth)) return "WHIP over plain http:// would send the key unencrypted. Use https:// (http:// is accepted only for localhost).";
    }
    const size_t q = server.find('?');
    if (q != std::string::npos) {   // the query's parameter NAMES, against the list the redactor uses: one list, so nothing is shown that is not kept out of the config
        std::string query = server.substr(q + 1);
        const size_t hash = query.find('#');
        if (hash != std::string::npos) query.erase(hash);
        size_t i = 0;
        while (i <= query.size()) {
            const size_t amp = query.find('&', i);
            const std::string part = query.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
            const std::string name = part.substr(0, part.find('='));
            // rtmp://host/app?KEY: a bare word is a key to the redactor (stream_redact.cpp), so it is not kept in the settings either.
            if (!part.empty() && name == part && (p == StreamProto::Rtmp || p == StreamProto::Rtmps)) return "Take the stream key out of the address and put it in the key field.";
            if (!name.empty() && sensitiveQueryName(name)) return "Take the key, token or passphrase out of the address and put it in the key field.";
            if (amp == std::string::npos) break;
            i = amp + 1;
        }
    }
    return {};
}

bool splitStreamNameFromAddress(const std::string& serverIn, std::string& base, std::string& name)
{
    const std::string server = trim(serverIn);
    const StreamProto p = streamProtoOf(server);
    if ((p != StreamProto::Rtmp && p != StreamProto::Rtmps) || !serverProblem(server).empty()) return false;
    // The path is split from a query or fragment, which stay on the address (the name goes back in front of them when the target is
    // composed): a key in the path is moved whatever follows it.
    const size_t tail = server.find_first_of("?#", server.find("://") + 3);
    const std::string suffix = tail == std::string::npos ? std::string() : server.substr(tail);
    const std::string head = server.substr(0, tail);
    const size_t hostEnd = head.find('/', head.find("://") + 3);
    if (hostEnd == std::string::npos) return false;
    std::string path = head.substr(hostEnd);   // "/app/key"
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    const size_t last = path.rfind('/');
    if (last == 0 || last == std::string::npos) return false;   // "/app": the application only
    name = path.substr(last + 1);
    if (name.empty()) return false;
    base = head.substr(0, hostEnd) + path.substr(0, last) + suffix;
    return true;
}

std::string serverWarning(const std::string& serverIn)
{
    const std::string server = trim(serverIn);
    const StreamProto p = streamProtoOf(server);
    if ((p != StreamProto::Rtmp && p != StreamProto::Rtmps) || !serverProblem(server).empty()) return {};
    const std::string head = server.substr(0, server.find_first_of("?#", server.find("://") + 3));   // (the path, not what a query holds)
    const size_t slash = head.find('/', head.find("://") + 3);
    if (slash == std::string::npos) return {};
    std::string path = head.substr(slash + 1);
    while (!path.empty() && path.back() == '/') path.pop_back();
    if (path.find('/') == std::string::npos) return {};
    return "This address has a second part after the application name. A command line stays in the process list and the shell history: if that part is a "
           "stream key, give it in the VJ_STREAM_KEY environment variable instead (a stream name on your own local ingest is fine).";
}

std::string streamSettingsProblem(const StreamSettings& s)
{
    std::string e = serverProblem(s.server);
    if (!e.empty()) return e;
    if (s.fps < 10 || s.fps > 120) return "The frame rate must be between 10 and 120.";
    if (s.videoKbps < 300) return "The video bitrate must be at least 300 kbit/s.";
    if (s.encoder == "auto-hevc" && streamProtoOf(s.server) != StreamProto::Srt)
        return "HEVC is only used with SRT; RTMP and WHIP take H.264.";
    return {};
}

std::string streamKeyProblem(const std::string& keyIn)
{
    const std::string key = trim(keyIn);
    for (unsigned char c : key)
        if (c < 0x20 || c == 0x7f) return "The stream key holds a control character (a line break or a tab, for example). Paste it again: it should be one line.";
    return {};
}

bool composeStreamTarget(const std::string& serverIn, const std::string& keyIn, StreamTarget& out, std::string& err)
{
    std::string server = trim(serverIn);
    const std::string key = trim(keyIn);
    err = serverProblem(server);
    if (!err.empty()) return false;
    err = streamKeyProblem(key);
    if (!err.empty()) return false;
    out = StreamTarget();
    out.proto = streamProtoOf(server);
    switch (out.proto) {
    case StreamProto::Rtmp:
    case StreamProto::Rtmps:
        {   // the publish name is part of the path: it goes in front of a query or a fragment
            const size_t tail = server.find_first_of("?#", server.find("://") + 3);
            std::string head = server.substr(0, tail);
            while (head.size() > 1 && head.back() == '/') head.pop_back();
            out.url = head + (key.empty() ? std::string() : "/" + key) + (tail == std::string::npos ? std::string() : server.substr(tail));
        }
        break;
    case StreamProto::Srt:
        out.url = key.empty() ? server : server + (server.find('?') == std::string::npos ? "?" : "&") + key;
        break;
    case StreamProto::Whip:
        out.url = server;
        out.authorization = key;
        break;
    default: err = "unsupported address"; return false;
    }
    return true;
}

std::vector<std::string> streamSecrets(const std::string& key, const StreamTarget& t)
{
    std::vector<std::string> v;
    const std::string k = trim(key);
    if (!k.empty()) v.push_back(k);
    if (!t.url.empty()) v.push_back(t.url);
    if (!t.authorization.empty()) v.push_back(t.authorization);
    return v;
}

std::string KeyStore::load() const
{
    std::ifstream f(pathFromUtf8(path_), std::ios::binary);   // (a UTF-8 name: the profile folder may hold any letters on Windows)
    if (!f) return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return trim(s);
}

bool KeyStore::exists() const
{
    std::ifstream f(pathFromUtf8(path_), std::ios::binary);
    return bool(f);
}

bool KeyStore::save(const std::string& keyIn, std::string& err)
{
    const std::string key = trim(keyIn);
    if (key.empty()) {
        // A file that is not there is already removed; any other error means the key may still be on disk and will be used.
        for (const std::string& f : {path_, path_ + ".tmp"}) {   // (a write that was cut short leaves its temporary file, which holds the key too)
            std::error_code ec;
            std::filesystem::remove(pathFromUtf8(f), ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                err = "Could not remove the key file (" + ec.message() + ").";
                return false;
            }
        }
        return true;
    }
    err = streamKeyProblem(key);
    if (!err.empty()) return false;
    const std::string tmp = path_ + ".tmp";
    const std::string data = key + "\n";
#ifndef _WIN32
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);   // user-only from the first byte
    if (fd < 0) {
        err = "Could not write the key file (" + std::string(std::strerror(errno)) + ").";
        return false;
    }
    ::fchmod(fd, 0600);   // (a umask only ever removes bits; this is for a filesystem that ignores the mode above)
    size_t done = 0;
    bool ok = true;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) {
            ok = false;
            break;
        }
        done += size_t(n);
    }
    ok = (::close(fd) == 0) && ok;
    if (!ok || std::rename(tmp.c_str(), path_.c_str()) != 0) {
        const int why = errno;
        ::unlink(tmp.c_str());
        err = "Could not write the key file (" + std::string(std::strerror(why)) + ").";
        return false;
    }
    return true;
#else
    {   // Windows has no mode bits to set here: the data folder is in the user's own profile, which other accounts cannot read
        std::ofstream f(pathFromUtf8(tmp), std::ios::binary | std::ios::trunc);
        if (!f || !f.write(data.data(), (std::streamsize)data.size())) {
            err = "Could not write the key file (" + std::string(std::strerror(errno)) + ").";
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(pathFromUtf8(tmp), pathFromUtf8(path_), ec);   // (replaces an existing file, unlike std::rename on Windows)
    if (ec) {
        const std::string why = ec.message();
        std::filesystem::remove(pathFromUtf8(tmp), ec);
        err = "Could not write the key file (" + why + ").";
        return false;
    }
    return true;
#endif
}

std::string effectiveStreamKey(const KeyStore& store)
{
    const std::string env = trim(envUtf8(kStreamKeyEnv));
    return env.empty() ? store.load() : env;
}

}  // namespace vj::rec
