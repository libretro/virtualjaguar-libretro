// Streaming settings, the ingest address and the stream key (#1275).  Pure apart from the key file: no window, no ffmpeg.
//
// The key is a secret.  It never goes to config.ini (which Settings may show and a person may paste into a bug report): it lives in its
// own file in the app's data folder (KeyStore).  What config.ini holds is the server address WITHOUT the key.
#pragma once

#include <string>
#include <vector>

namespace vj {
class Config;
}

namespace vj::rec {

enum class StreamProto { None, Rtmp, Rtmps, Srt, Whip };
const char* streamProtoName(StreamProto p);   // "RTMP", "RTMPS", "SRT", "WHIP"
// The protocol an address stands for, by its scheme: rtmp:// rtmps:// srt:// http(s):// (WHIP).  None for anything else.
StreamProto streamProtoOf(const std::string& server);

// A built-in stream preset: the picture is scaled up by the largest whole number that keeps it within maxLines.
struct StreamPreset {
    std::string name;
    int fps = 60;
    int videoKbps = 4500;
    int audioKbps = 160;
    int maxLines = 720;
};
const std::vector<StreamPreset>& streamPresets();
const StreamPreset* findStreamPreset(const std::string& name);

// The services Settings lists.  `serverForm` is the address form the service's own documentation gives (empty when the service's pages
// only say "copy the URL from your dashboard"); `note` says where the address and the key come from.
struct StreamService {
    std::string id, name, serverForm, note;
};
const std::vector<StreamService>& streamServices();

struct StreamSettings {
    std::string service = "custom";     // an id of streamServices()
    std::string server;                 // the ingest address, no key: rtmp://host/app, srt://host:port, https://host/whip
    std::string presetName;             // the stream preset the numbers below started from ("" = the default)
    int fps = 60, videoKbps = 4500, audioKbps = 160, maxLines = 720;
    std::string encoder = "auto-h264";  // "auto-h264", "auto-hevc" (SRT / WHIP) or an ffmpeg encoder name
    int pauseEndSeconds = 0;            // while paused: 0 = hold the picture for ever, N = end the stream after N seconds
    int stallSeconds = 5;               // ffmpeg not reading for this long = the connection is lost
    int maxReconnects = 5;              // attempts in a row before the stream ends
    std::string videoFlags;             // reserved
};
StreamSettings defaultStreamSettings();   // the first built-in preset's numbers
void applyStreamPreset(StreamSettings& s, const StreamPreset& p);
// config.ini keys "stream.*".  Never the key.  Out-of-range numbers are clamped.
StreamSettings streamSettingsFromConfig(const vj::Config& c);
void streamSettingsToConfig(const StreamSettings& s, vj::Config& c);
// One sentence for what is wrong with the settings, "" when they can start a stream.  Includes the address check (serverProblem).
std::string streamSettingsProblem(const StreamSettings& s);

// Why `server` cannot be stored or used, "" when it can.  Refused: blanks or quotes, an unknown scheme, no host, user:password@, and a query
// whose parameter is named like a secret (the one list redactSecrets uses: key, token, passphrase, streamid, api_key, authorization, ...).
// NOT refused: an rtmp / rtmps address that already ends in a stream name (rtmp://host/app/NAME) cannot be told from a legitimate longer
// path (a local ingest takes rtmp://127.0.0.1:PORT/live/name).  Settings moves such a name into the key file
// (splitStreamNameFromAddress); the command line keeps the address and serverWarning says so.
std::string serverProblem(const std::string& server);
// The authority of an address ("host", "host:port", "[::1]:port") is this machine: localhost, a dotted-quad 127.x.y.z, or [::1] (the only
// hosts a plain http:// WHIP address may name).  Strict: no userinfo, trailing dot, decimal / hex / octal single-number forms or DNS names.
bool isLoopbackAuthority(const std::string& authority);

// For an rtmp / rtmps address with a stream name after the application (rtmp://host/app/NAME): true, with `base` = rtmp://host/app and
// `name` = NAME.  Settings uses it to move the name into the key file.
bool splitStreamNameFromAddress(const std::string& server, std::string& base, std::string& name);

// A warning (never a refusal) for an rtmp(s) address with a second part after the application name, "rtmp://host/app/NAME": on the command
// line it stays in the process list and the shell history, so a real stream key does not belong there (VJ_STREAM_KEY does).  "" otherwise.
std::string serverWarning(const std::string& server);

// What ffmpeg is given: `url` and `authorization` hold the secret.
struct StreamTarget {
    StreamProto proto = StreamProto::None;
    std::string url;
    std::string authorization;   // WHIP: the bearer token, "" = none
};
// server + key: rtmp(s) "<server>/<key>"; srt "<server>?<key>" (the key is "streamid=...&passphrase=..."; "&" when the address has a query);
// WHIP: the address as it is and the key is the bearer token.  False + err for an address that is not usable.
// "" when `key` (after trimming surrounding blanks and a trailing newline) can be a stream key; else one plain sentence.  A key with a
// control character in it (a second line, a tab, an escape) is never a key a service issued: it comes from a bad paste or a wrong file,
// and ffmpeg's own output could not be matched against it, so it is refused rather than used.
std::string streamKeyProblem(const std::string& key);
bool composeStreamTarget(const std::string& server, const std::string& key, StreamTarget& out, std::string& err);
// Every string that must never be shown: the key, the composed address, the token.
std::vector<std::string> streamSecrets(const std::string& key, const StreamTarget& t);

// The key file.  save() creates it readable by the user alone: POSIX mode 0600 from the first byte (a temporary file made with that
// mode, then renamed over the old one); Windows has no such call here, so it relies on the per-user profile folder the data folder is in.
class KeyStore {
public:
    explicit KeyStore(const std::string& path) : path_(path) {}
    std::string load() const;   // "" when there is none; surrounding white space (a pasted newline) removed
    bool save(const std::string& key, std::string& err);   // an empty key removes the file
    bool exists() const;
    const std::string& path() const { return path_; }
private:
    std::string path_;
};
extern const char* const kStreamKeyEnv;   // "VJ_STREAM_KEY"
// What a headless run uses: the environment variable when set and not empty, else the stored key.
std::string effectiveStreamKey(const KeyStore& store);

}  // namespace vj::rec
