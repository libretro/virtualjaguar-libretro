// Streaming, the pure parts (#1275): ffmpeg argument fixtures per protocol and encoder family, the settings and the key file, the protocol and muxer
// parsers, the stream indicator.  VJ_WRITE_FIXTURES=1 rewrites the golden files instead of comparing (review the diff).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "config.h"
#include "record/ffmpeg_probe.h"
#include "record/record_flow.h"
#include "record/stream_args.h"
#include "record/stream_config.h"
#include "record/stream_redact.h"

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)
#define EQ(a, b)                                                                                           \
    do {                                                                                                   \
        const std::string x_ = (a), y_ = (b);                                                              \
        if (x_ != y_) {                                                                                    \
            std::printf("FAIL %s:%d: got [%s] want [%s]\n", __FILE__, __LINE__, x_.c_str(), y_.c_str());   \
            ++g_failures;                                                                                  \
        }                                                                                                  \
    } while (0)

static std::string fx(const std::string& name) { return std::string(VJ_TEST_FIXTURES) + "/record/" + name; }

static std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void golden(const std::string& name, const std::vector<std::string>& args)
{
    std::string text;
    for (const std::string& a : args) text += a + "\n";
    if (std::getenv("VJ_WRITE_FIXTURES")) {
        std::ofstream(fx(name), std::ios::binary) << text;
        return;
    }
    std::string want = slurp(fx(name));
    want.erase(std::remove(want.begin(), want.end(), '\r'), want.end());   // (a Windows checkout may have turned the fixture's line ends into CRLF; no argument holds a CR)
    if (want != text) {
        std::printf("FAIL fixture %s differs\n--- want\n%s--- got\n%s", name.c_str(), want.c_str(), text.c_str());
        ++g_failures;
    }
}

static Format jag()
{
    Format f;
    f.width = 352;
    f.height = 240;
    f.fps = 60.05445;
    f.sampleRate = 48000;
    f.displayAspect = 4.0f / 3.0f;
    return f;
}

static StreamTarget target(const std::string& server, const std::string& key)
{
    StreamTarget t;
    std::string err;
    if (!composeStreamTarget(server, key, t, err)) std::printf("FAIL compose %s: %s\n", server.c_str(), err.c_str()), ++g_failures;
    return t;
}

int main()
{
    // ---- argument fixtures -----------------------------------------------------------------------------------------------------------
    StreamSettings s720 = defaultStreamSettings();
    StreamSettings s1080 = defaultStreamSettings();
    applyStreamPreset(s1080, *findStreamPreset("1080p60 (6000 kbit/s)"));
    StreamSettings s30 = defaultStreamSettings();
    applyStreamPreset(s30, *findStreamPreset("480p30 (1500 kbit/s)"));

    golden("args_stream_rtmp_x264.txt", buildStreamArgs(s720, jag(), "libx264", "aac", target("rtmp://live.example.com/app", "KEY123"), ""));
    golden("args_stream_rtmps_x264_1080.txt", buildStreamArgs(s1080, jag(), "libx264", "aac", target("rtmps://live.example.com:443/app/", "KEY123"), ""));
    golden("args_stream_rtmp_videotoolbox.txt", buildStreamArgs(s720, jag(), "h264_videotoolbox", "aac", target("rtmp://live.example.com/app", "KEY123"), ""));
    golden("args_stream_rtmp_videotoolbox_cbr.txt", buildStreamArgs(s720, jag(), "h264_videotoolbox", "aac", target("rtmp://live.example.com/app", "KEY123"), "", true));
    golden("args_stream_rtmp_nvenc.txt", buildStreamArgs(s1080, jag(), "h264_nvenc", "aac", target("rtmp://live.example.com/app", "KEY123"), ""));
    golden("args_stream_rtmp_qsv.txt", buildStreamArgs(s720, jag(), "h264_qsv", "aac", target("rtmp://live.example.com/app", "KEY123"), ""));
    golden("args_stream_rtmp_amf.txt", buildStreamArgs(s720, jag(), "h264_amf", "aac", target("rtmp://live.example.com/app", "KEY123"), ""));
    golden("args_stream_rtmp_vaapi.txt", buildStreamArgs(s30, jag(), "h264_vaapi", "aac", target("rtmp://live.example.com/app", "KEY123"), "/dev/dri/renderD129"));
    golden("args_stream_srt_hevc.txt",
           buildStreamArgs(s720, jag(), "libx265", "aac", target("srt://ingest.example.com:9000?mode=caller", "streamid=publish/live/KEY123&passphrase=PASS456"), ""));
    golden("args_stream_whip_x264.txt", buildStreamArgs(s720, jag(), "libx264", "libopus", target("https://whip.example.com/ingest", "TOKEN789"), ""));
    golden("args_stream_rtmp_x264_prescaled.txt", [&] {   // overlays (#1272): the picture is already scaled up by the writer
        Format f = jag();
        f.width *= 3;
        f.height *= 3;
        f.prescaled = true;
        return buildStreamArgs(s720, f, "libx264", "aac", target("rtmp://live.example.com/app", "KEY123"), "");
    }());
    golden("args_stream_rtmp_x264_odd.txt", [] {
        Format f = jag();
        f.width = 351;   // an odd width: the 4:2:0 picture is padded
        f.height = 241;
        StreamSettings s = defaultStreamSettings();
        s.maxLines = 241;   // not scaled
        return buildStreamArgs(s, f, "libx264", "aac", [] {
            StreamTarget t;
            std::string e;
            composeStreamTarget("rtmp://live.example.com/app", "KEY123", t, e);
            return t;
        }(), "");
    }());

    {   // the core's own audio rate (48044 Hz) is not one FLV takes: the stream is always 48000
        Format f = jag();
        f.sampleRate = 48044;
        const std::vector<std::string> a = buildStreamArgs(s720, f, "libx264", "aac", target("rtmp://h/app", "k"), "");
        CHECK(std::find(a.begin(), a.end(), "48000") != a.end() && std::find(a.begin(), a.end(), "48044") == a.end());
    }
    CHECK(streamScale(s720, jag()) == 3);
    CHECK(streamScale(s1080, jag()) == 4);   // 960 lines: the largest whole step within 1080
    CHECK(streamScale(s30, jag()) == 2);
    {
        Format pf = jag();
        pf.prescaled = true;
        CHECK(streamScale(s720, pf) == 1);   // already scaled: the encoder adds no step
    }
    CHECK(streamGop(s720) == 120 && streamGop(s30) == 60);

    // every family names a fixed GOP, no B-frames, constant-bitrate options, and the scene cut / look-ahead off where it has them
    for (const char* e : {"libx264", "h264_videotoolbox", "h264_nvenc", "h264_qsv", "h264_amf", "libx265"}) {
        const std::vector<std::string> a = buildStreamArgs(s720, jag(), e, "aac", target("rtmp://h/app", "k"), "");
        const std::string j = [&] {
            std::string r;
            for (const std::string& x : a) r += x + " ";
            return r;
        }();
        CHECK(j.find("-g 120 ") != std::string::npos);
        CHECK(j.find("-keyint_min 120 ") != std::string::npos);
        CHECK(j.find("-bf 0 ") != std::string::npos);
        if (std::string(e) == "h264_videotoolbox") {   // no data rate limit (it undershoots); the constant mode only when the probe saw it work
            CHECK(j.find("-b:v 4500k -g") != std::string::npos && j.find("-maxrate") == std::string::npos && j.find("-constant_bit_rate") == std::string::npos);
            const std::vector<std::string> c = buildStreamArgs(s720, jag(), e, "aac", target("rtmp://h/app", "k"), "", true);
            CHECK(std::find(c.begin(), c.end(), "-constant_bit_rate") != c.end() && std::find(c.begin(), c.end(), "-maxrate") == c.end());
        } else {
            CHECK(j.find("-b:v 4500k -maxrate 4500k -bufsize 9000k") != std::string::npos);
            const std::vector<std::string> c = buildStreamArgs(s720, jag(), e, "aac", target("rtmp://h/app", "k"), "", true);
            CHECK(std::find(c.begin(), c.end(), "-constant_bit_rate") == c.end());   // (the flag is VideoToolbox's alone)
        }
    }
    {
        const std::vector<std::string> x = lowLatencyEncoderArgs("libx264");
        CHECK(std::set<std::string>(x.begin(), x.end()).count("zerolatency") == 1);
        const std::vector<std::string> v = lowLatencyEncoderArgs("hevc_videotoolbox");
        CHECK(std::set<std::string>(v.begin(), v.end()).count("-realtime") == 1);
        CHECK(lowLatencyEncoderArgs("h264_qsv") != lowLatencyEncoderArgs("hevc_qsv"));   // look_ahead is H.264 only
    }

    // encoders per protocol
    CHECK(streamEncoderProblem(StreamProto::Rtmp, "libx264").empty());
    CHECK(!streamEncoderProblem(StreamProto::Rtmp, "libx265").empty());
    CHECK(streamEncoderProblem(StreamProto::Srt, "libx265").empty());
    CHECK(streamEncoderProblem(StreamProto::Srt, "hevc_nvenc").empty());
    CHECK(!streamEncoderProblem(StreamProto::Whip, "hevc_videotoolbox").empty());
    CHECK(!streamEncoderProblem(StreamProto::Rtmp, "ffv1").empty());
    CHECK(!streamEncoderProblem(StreamProto::Srt, "prores_ks").empty());
    EQ(streamAudioEncoder(StreamProto::Rtmp, {"aac", "libopus"}), "aac");
    EQ(streamAudioEncoder(StreamProto::Whip, {"aac", "libopus"}), "libopus");
    EQ(streamAudioEncoder(StreamProto::Whip, {"aac"}), "");

    // ---- addresses and keys ------------------------------------------------------------------------------------------------------------
    CHECK(streamProtoOf("rtmp://h/app") == StreamProto::Rtmp);
    CHECK(streamProtoOf("RTMPS://h/app") == StreamProto::Rtmps);
    CHECK(streamProtoOf("srt://h:1") == StreamProto::Srt);
    CHECK(streamProtoOf("https://h/whip") == StreamProto::Whip);
    CHECK(streamProtoOf("ftp://h") == StreamProto::None);
    CHECK(streamProtoOf("h/app") == StreamProto::None);
    CHECK(serverProblem("rtmp://live.example.com/app").empty());
    CHECK(serverProblem("srt://h:9000?mode=caller&latency=100").empty());
    CHECK(!serverProblem("").empty());
    CHECK(!serverProblem("live.example.com/app").empty());
    CHECK(!serverProblem("rtmp://user:pw@live.example.com/app").empty());
    CHECK(!serverProblem("srt://h:9000?streamid=abc").empty());
    CHECK(!serverProblem("srt://h:9000?mode=caller&passphrase=abc").empty());
    CHECK(!serverProblem("https://h/whip?token=abc").empty());
    CHECK(!serverProblem("rtmp://h/app?KEY").empty() && !serverProblem("rtmps://h/app?x=1&KEY").empty());   // a bare word is a key
    CHECK(serverProblem("rtmp://h/app?x=1").empty() && serverProblem("srt://h:9000?mode=caller&flag").empty());
    CHECK(!serverProblem("rtmp://h/app with space").empty());
    CHECK(!serverProblem("rtmp:///app").empty());
    // every query name the redactor knows is refused (one list), in any case, anywhere in the query, and the others are kept
    for (const char* n : {"streamid", "passphrase", "key", "token", "secret", "password", "pass", "pwd", "auth", "authorization", "apikey", "api_key",
                          "access_token", "stream_key", "streamkey", "sig", "signature", "bearer", "API_KEY", "Token"}) {
        CHECK(!serverProblem(std::string("srt://h:9000?mode=caller&") + n + "=abc").empty());
        CHECK(!serverProblem(std::string("https://h/whip?") + n + "=abc&x=1").empty());
        CHECK(sensitiveQueryName(n));
    }
    CHECK(serverProblem("srt://h:9000?mode=caller&latency=100&pkt_size=1316").empty() && !sensitiveQueryName("latency") && !sensitiveQueryName("mode"));
    {   // a stream name after the application: Settings moves it into the key file, the address keeps the application
        std::string base, name;
        CHECK(splitStreamNameFromAddress("rtmp://live.example.com/app/live_123", base, name));
        EQ(base, "rtmp://live.example.com/app");
        EQ(name, "live_123");
        CHECK(splitStreamNameFromAddress("  rtmps://h:443/app/inst/KEY/ ", base, name));
        EQ(base, "rtmps://h:443/app/inst");
        EQ(name, "KEY");
        CHECK(splitStreamNameFromAddress("rtmp://127.0.0.1:1935/live/name", base, name) && name == "name");
        CHECK(!splitStreamNameFromAddress("rtmp://h/app", base, name) && !splitStreamNameFromAddress("rtmp://h/app/", base, name));
        CHECK(!splitStreamNameFromAddress("rtmp://h", base, name) && !splitStreamNameFromAddress("srt://h:1/a/b", base, name));
        CHECK(!splitStreamNameFromAddress("rtmp://u:p@h/a/b", base, name));
        // #1285: a query or fragment does not hide a key in the path; it stays on the address, in front of which the name is composed
        CHECK(splitStreamNameFromAddress("rtmp://h/app/KEY?x=1", base, name));
        EQ(base, "rtmp://h/app?x=1");
        EQ(name, "KEY");
        CHECK(splitStreamNameFromAddress("rtmps://h:443/app/inst/KEY/?a=1&b=2#frag", base, name));
        EQ(base, "rtmps://h:443/app/inst?a=1&b=2#frag");
        EQ(name, "KEY");
        CHECK(!splitStreamNameFromAddress("rtmp://h/app?x=1", base, name) && !splitStreamNameFromAddress("rtmp://h/app/?x=1/y", base, name));
        CHECK(!serverWarning("rtmp://h/app/KEY?x=1").empty() && serverWarning("rtmp://h/app?x=1/y").empty());
        // an address with a query composes with the key in the path
        StreamTarget qt;
        std::string qerr;
        CHECK(composeStreamTarget("rtmp://h/app?x=1", "K", qt, qerr));
        EQ(qt.url, "rtmp://h/app/K?x=1");
        CHECK(composeStreamTarget("rtmp://h/app/?x=1#f", "K", qt, qerr));
        EQ(qt.url, "rtmp://h/app/K?x=1#f");
        CHECK(composeStreamTarget("rtmp://h/app?x=1", "", qt, qerr));
        EQ(qt.url, "rtmp://h/app?x=1");
        CHECK(composeStreamTarget("rtmp://h?x=1", "K", qt, qerr));
        EQ(qt.url, "rtmp://h/K?x=1");
        // plain http is for a local WHIP ingest only: the key is a bearer token
        CHECK(!serverProblem("http://ingest.example.com/whip").empty() && serverProblem("https://ingest.example.com/whip").empty());
        CHECK(serverProblem("http://localhost:8889/live/whip").empty() && serverProblem("http://127.0.0.1:8889/w").empty() && serverProblem("http://[::1]:8889/w").empty());
        CHECK(!serverProblem("http://localhost.evil.example/w").empty());
        // #1285: loopback is exact: localhost, a dotted quad 127.x.y.z, [::1], with or without a port; nothing that only looks like one
        for (const char* ok : {"http://localhost/w", "http://LOCALHOST:8889/w", "http://127.0.0.1/w", "http://127.255.0.3:80/w", "http://[::1]/w", "http://[::1]:8889/w"})
            CHECK(serverProblem(ok).empty());
        for (const char* bad : {"http://127.example.com/whip", "http://127.0.0.1.evil.example/w", "http://127.0.0.1@evil.example/w", "http://localhost@evil.example/w",
                                "http://localhost./w", "http://127.0.0.1./w", "http://2130706433/w", "http://0x7f.0.0.1/w", "http://0x7f000001/w", "http://0177.0.0.1/w",
                                "http://127.1/w", "http://127.0.0/w", "http://127.0.0.1.1/w", "http://127.0.0.256/w", "http://128.0.0.1/w", "http://[::2]/w",
                                "http://[::ffff:127.0.0.1]/w", "http://127.0.0.1:/w", "http://127.0.0.1:80x/w", "http://127.00.0.1/w", "http://127.0.0.+1/w", "http:///w"})
            CHECK(!serverProblem(bad).empty());
        CHECK(isLoopbackAuthority("127.0.0.1:8080") && !isLoopbackAuthority("127.example.com") && !isLoopbackAuthority(""));
        // encoded or oddly cased query names are the same names
        for (const char* enc : {"https://h/whip?%6Bey=S", "https://h/whip?k%65y=S", "https://h/whip?KEY=S", "https://h/whip?%4Bey=S", "https://h/whip?x=1&To%6Ben=S",
                                "srt://h:1?mode=caller&%73treamid=a", "srt://h:1?pass%77ord=a", "srt://h:1?%2570asspHrase=a"})
            CHECK(!serverProblem(enc).empty());
        CHECK(serverProblem("srt://h:1?mode=caller&latency=%31%30%30").empty());
        {   // an address that carries a key under an encoded name is refused whole, never split or stored
            std::string b2, n2;
            CHECK(!splitStreamNameFromAddress("rtmp://h/app/KEY?%6Bey=S", b2, n2));
        }
    }
    CHECK(serverWarning("rtmp://live.example.com/app").empty() && serverWarning("rtmp://live.example.com/app/").empty());
    CHECK(!serverWarning("rtmp://live.example.com/app/live_123").empty() && !serverWarning("rtmps://h:443/app/key/").empty());
    CHECK(serverWarning("rtmp://live.example.com").empty() && serverWarning("srt://h:9000/a/b").empty() && serverWarning("rtmp://u:p@h/a/b").empty());
    {
        StreamTarget t;
        std::string err;
        CHECK(composeStreamTarget("rtmp://h/app/", "K", t, err));
        EQ(t.url, "rtmp://h/app/K");
        CHECK(composeStreamTarget("  rtmp://h/app  ", "  K\n", t, err));
        EQ(t.url, "rtmp://h/app/K");
        CHECK(composeStreamTarget("rtmp://h/app", "", t, err));
        EQ(t.url, "rtmp://h/app");
        CHECK(composeStreamTarget("srt://h:9000", "streamid=a", t, err));
        EQ(t.url, "srt://h:9000?streamid=a");
        CHECK(composeStreamTarget("srt://h:9000?mode=caller", "streamid=a", t, err));
        EQ(t.url, "srt://h:9000?mode=caller&streamid=a");
        CHECK(composeStreamTarget("https://h/whip", "TOK", t, err));
        EQ(t.url, "https://h/whip");
        EQ(t.authorization, "TOK");
        CHECK(!composeStreamTarget("ftp://h", "K", t, err));
        // a key (file or variable) is trimmed of one trailing newline and surrounding blanks; a control character inside is refused, plainly
        CHECK(composeStreamTarget("rtmp://h/app", " \t K1 \r\n", t, err));
        EQ(t.url, "rtmp://h/app/K1");
        for (const char* bad : {"a\nb", "a\tb", "a\x1b[0m", "a\x01", "ab\x7f"}) {
            CHECK(!composeStreamTarget("rtmp://h/app", bad, t, err));
            CHECK(err.find("control character") != std::string::npos && err.find(bad) == std::string::npos);   // (the message never repeats the key)
        }
        CHECK(!streamKeyProblem("x\ty").empty() && streamKeyProblem("  x y\n").empty());   // an inner blank (a space) is not a control character, a tab is
        CHECK(streamKeyProblem("  xy\n").empty() && streamKeyProblem("").empty());
        const std::vector<std::string> sec = streamSecrets("K", t);
        CHECK(sec.size() >= 1);
    }

    // ---- settings: a round trip through config.ini keeps everything but the key ---------------------------------------------------
    {
        vj::Config c;
        StreamSettings s = defaultStreamSettings();
        s.server = "rtmp://live.example.com/app";
        s.service = "twitch";
        s.videoKbps = 3000;
        s.pauseEndSeconds = 90;
        s.maxReconnects = 7;
        streamSettingsToConfig(s, c);
        const StreamSettings r = streamSettingsFromConfig(c);
        CHECK(r.server == s.server && r.service == "twitch" && r.videoKbps == 3000 && r.pauseEndSeconds == 90 && r.maxReconnects == 7);
        CHECK(!c.has("stream.key") && c.withPrefix("stream.").size() >= 8);
        for (const auto& kv : c.withPrefix("")) CHECK(kv.first.find("key") == std::string::npos);
        // out-of-range values are clamped
        c.setInt("stream.video_kbps", 5);
        c.setInt("stream.fps", 9999);
        const StreamSettings k = streamSettingsFromConfig(c);
        CHECK(k.videoKbps == 300 && k.fps == 120);
        CHECK(streamSettingsProblem(r).empty());
        StreamSettings bad = r;
        bad.server = "rtmp://h/app?key=abc";
        CHECK(!streamSettingsProblem(bad).empty());
        bad = r;
        bad.encoder = "auto-hevc";
        CHECK(!streamSettingsProblem(bad).empty());   // RTMP with HEVC
        bad.server = "srt://h:1";
        CHECK(streamSettingsProblem(bad).empty());
        bad.server = "https://h/whip";   // WHIP takes H.264 only: said now, not after the ffmpeg check
        CHECK(!streamSettingsProblem(bad).empty());
    }
    CHECK(streamPresets().size() >= 3 && findStreamPreset("720p60 (4500 kbit/s)") && findStreamPreset("720p60 (4500 kbit/s)")->audioKbps == 160);
    {   // services: an address form only where the service's own documentation gives one
        bool twitch = false;
        for (const StreamService& sv : streamServices()) {
            if (sv.id == "twitch") twitch = sv.serverForm == "rtmp://<ingest server>/app";
            if (sv.id == "youtube" || sv.id == "restream") CHECK(sv.serverForm.empty());
        }
        CHECK(twitch);
    }

    // ---- the key file -------------------------------------------------------------------------------------------------------------------
    {
        // (the platform's temporary folder: Windows has no TMPDIR and no /tmp, so the key file had nowhere to go)
        const std::string dir = std::filesystem::temp_directory_path().generic_string() + "/";
        const std::string path = dir + "vj_stream_unit_key_" + std::to_string((long long)std::rand()) + ".key";
        KeyStore ks(path);
        std::string err;
        CHECK(ks.load().empty() && !ks.exists());
        CHECK(ks.save("  live_abc123\n", err) || (std::printf("save error: %s (%s)\n", err.c_str(), path.c_str()), false));
        EQ(ks.load(), "live_abc123");
        CHECK(ks.exists());
#ifndef _WIN32
        struct stat st;
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        CHECK(::stat((path + ".tmp").c_str(), &st) != 0);
#endif
        CHECK(ks.save("second", err));
        EQ(ks.load(), "second");
#ifndef _WIN32
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        ::setenv(kStreamKeyEnv, "from-env", 1);
        EQ(effectiveStreamKey(ks), "from-env");
        ::setenv(kStreamKeyEnv, "", 1);
        EQ(effectiveStreamKey(ks), "second");
        ::unsetenv(kStreamKeyEnv);
#endif
        CHECK(!ks.save("a\nb", err) && !err.empty());
        CHECK(!ks.save("a\tb", err) && err.find("control character") != std::string::npos);
        // "Remove the saved key" removes a leftover temporary file (a write that was cut short) with it
        {
            std::ofstream(path + ".tmp") << "stale-key\n";
            CHECK(ks.save("", err));
            std::ifstream t(path + ".tmp");
            CHECK(!t);
        }
        CHECK(ks.save("", err));
        CHECK(!ks.exists());
        CHECK(ks.save("", err));   // already absent: removed
#ifndef _WIN32
        // a folder that does not let the file go: not a success (the key would still be used)
        if (::geteuid() != 0) {
            const std::string sub = dir + "vj_stream_unit_ro_" + std::to_string((long long)std::rand());
            ::mkdir(sub.c_str(), 0700);
            KeyStore ro(sub + "/stream.key");
            CHECK(ro.save("keep-me", err));
            ::chmod(sub.c_str(), 0500);
            CHECK(!ro.save("", err) && err.find("Could not remove") != std::string::npos && err.find("keep-me") == std::string::npos);
            CHECK(ro.exists() && ro.load() == "keep-me");
            ::chmod(sub.c_str(), 0700);
            CHECK(ro.save("", err) && !ro.exists());
            ::rmdir(sub.c_str());
        }
        // an unwritable folder: false, and a reason (the box keeps what was typed)
        KeyStore nowhere(dir + "vj_no_such_folder_" + std::to_string((long long)std::rand()) + "/stream.key");
        CHECK(!nowhere.save("abc", err) && err.find("Could not write the key file") != std::string::npos && err.find("(") != std::string::npos);
#endif
    }

    // ---- ffmpeg's protocol and muxer lists --------------------------------------------------------------------------------------------
    {
        const std::set<std::string> p = parseOutputProtocols(slurp(fx("protocols_macos.txt")));
        const std::set<std::string> m = parseMuxers(slurp(fx("muxers_macos.txt")));
        CHECK(p.count("rtmp") && p.count("rtmps") && p.count("file") && !p.count("Output:") && !p.count("Input:"));
        CHECK(!p.count("rtsp") && !p.count("file:"));   // (rtsp is a demuxer here, not an output protocol)
        CHECK(!p.count("srt"));   // this build has no libsrt: srt is in neither list
        CHECK(!p.count("async") && !p.count("cache"));   // input-only protocols are not outputs
        CHECK(m.count("flv") && m.count("mpegts") && m.count("whip") && m.count("mp4") && !m.count("D..") && !m.count("Demuxing"));
        const std::set<std::string> ps = parseOutputProtocols(slurp(fx("protocols_srt.txt")));
        CHECK(ps.count("srt"));
        CHECK(streamProtoUnavailable(StreamProto::Rtmp, p, m).empty());
        CHECK(streamProtoUnavailable(StreamProto::Rtmps, p, m).empty());
        CHECK(streamProtoUnavailable(StreamProto::Whip, p, m).empty());
        CHECK(!streamProtoUnavailable(StreamProto::Srt, p, m).empty());
        CHECK(streamProtoUnavailable(StreamProto::Srt, ps, m).empty());
        CHECK(!streamProtoUnavailable(StreamProto::Whip, p, {"flv"}).empty());
        CHECK(!streamProtoUnavailable(StreamProto::Rtmp, {}, m).empty());
        CHECK(parseOutputProtocols("").empty() && parseMuxers("").empty() && parseMuxers("garbage\nmore garbage\n").empty());
        CHECK(parseOutputProtocols("Input:\n  rtmp\nOutput:\n  file\n").size() == 1);
    }

    // ---- the indicator ---------------------------------------------------------------------------------------------------------------------
    EQ(streamIndicatorText(StreamState::Live, 102LL * 1000000000, 0, 5, 0), "LIVE 01:42");
    EQ(streamIndicatorText(StreamState::Live, 102LL * 1000000000, 0, 5, 3), "LIVE 01:42  3 dropped");
    EQ(streamIndicatorText(StreamState::Live, 3723LL * 1000000000, 0, 5, 0), "LIVE 1:02:03");
    EQ(streamIndicatorText(StreamState::Reconnecting, 0, 2, 5, 0), "RECONNECTING\xE2\x80\xA6 2/5");
    EQ(streamIndicatorText(StreamState::Reconnecting, 0, 0, 5, 12), "RECONNECTING\xE2\x80\xA6  12 dropped");
    EQ(streamIndicatorText(StreamState::Starting, 0, 0, 5, 0), "CONNECTING\xE2\x80\xA6");
    EQ(streamIndicatorText(StreamState::Failed, 0, 0, 5, 0), "");
    EQ(streamIndicatorText(StreamState::Ended, 0, 0, 5, 0), "");

    if (g_failures) return 1;
    std::printf("OK record_stream_unit\n");
    return 0;
}
