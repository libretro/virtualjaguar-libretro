// redactSecrets / redactArgv (#1275): the stream key in every form it can turn up in.
#include <cstdio>
#include <string>
#include <vector>

#include "record/stream_redact.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)
#define EQ(a, b)                                                                                               \
    do {                                                                                                       \
        const std::string x_ = (a), y_ = (b);                                                                  \
        if (x_ != y_) {                                                                                        \
            std::printf("FAIL %s:%d: got [%s] want [%s]\n", __FILE__, __LINE__, x_.c_str(), y_.c_str());       \
            ++g_failures;                                                                                      \
        }                                                                                                      \
    } while (0)

static bool has(const std::string& s, const std::string& n) { return s.find(n) != std::string::npos; }

int main()
{
    const std::string key = "live_123456789_AbCdEfGhIjKl";
    const std::vector<std::string> k = {key};

    // the plain URL forms, with and without the key registered
    EQ(redactSecrets("rtmp://live.example.com/app/" + key, k), "rtmp://live.example.com/app/***");
    EQ(redactSecrets("rtmp://live.example.com/app/" + key, {}), "rtmp://live.example.com/app/***");
    EQ(redactSecrets("rtmps://live.example.com:443/app/" + key, {}), "rtmps://live.example.com:443/app/***");
    EQ(redactSecrets("RTMP://Live.Example.com/app/" + key, {}), "rtmp://Live.Example.com/app/***");
    EQ(redactSecrets("rtmp://host/app/inst/" + key + "?bandwidthtest=true", {}), "rtmp://host/app/***?bandwidthtest=true");
    EQ(redactSecrets("rtmp://host/app", {}), "rtmp://host/app");
    EQ(redactSecrets("rtmp://host/", {}), "rtmp://host/");
    EQ(redactSecrets("rtmp://host", {}), "rtmp://host");
    // userinfo
    EQ(redactSecrets("rtmp://user:hunter2@host/app", {}), "rtmp://user:***@host/app");
    EQ(redactSecrets("srt://token123@host:9000", {}), "srt://***@host:9000");
    // query strings
    EQ(redactSecrets("srt://host:9000?streamid=abc&latency=120&passphrase=zzzz", {}), "srt://host:9000?streamid=***&latency=120&passphrase=***");
    // #1285: encoded spellings of a sensitive name are the same name
    EQ(redactSecrets("srt://host:9000?%73treamid=abc&latency=120", {}), "srt://host:9000?%73treamid=***&latency=120");
    EQ(redactSecrets("https://h/whip?%6Bey=SECRET&x=1", {}), "https://h/whip?%6Bey=***&x=1");
    EQ(redactSecrets("https://h/whip?k%65y=SECRET", {}), "https://h/whip?k%65y=***");
    EQ(redactSecrets("https://h/whip?KeY=SECRET", {}), "https://h/whip?KeY=***");
    EQ(redactSecrets("https://h/whip?%254Bey=SECRET", {}), "https://h/whip?%254Bey=***");   // encoded twice
    EQ(percentDecode("a%2Fb+c%zz%4"), "a/b+c%zz%4");
    EQ(percentDecode("a+b", true), "a b");
    EQ(redactSecrets("https://host/whip?token=abc&x=1", {}), "https://host/whip?token=***&x=1");
    EQ(redactSecrets("https://host/path?KEY=abc", {}), "https://host/path?KEY=***");
    EQ(redactSecrets("srt://host:1?mode=caller&latency=50", {}), "srt://host:1?mode=caller&latency=50");
    // a URL inside a sentence, in quotes, and after ffmpeg's prefix
    EQ(redactSecrets("[rtmp @ 0x1] Cannot open connection tcp://host:1935", {}), "[rtmp @ 0x1] Cannot open connection tcp://host:1935");
    EQ(redactSecrets("Failed to open 'rtmp://host/app/" + key + "': Connection refused", {}), "Failed to open 'rtmp://host/app/***': Connection refused");
    EQ(redactSecrets("Error opening output rtmp://host/app/" + key + ": I/O error", k), "Error opening output rtmp://host/app/***: I/O error");
    // bearer tokens
    EQ(redactSecrets("Authorization: Bearer abc.def-ghi", {}), "Authorization: Bearer ***");
    EQ(redactSecrets("authorization: bearer abc", {}), "authorization: bearer ***");
    EQ(redactSecrets("HTTP error 401 for Bearer tok123, retrying", {}), "HTTP error 401 for Bearer ***, retrying");

    EQ(redactSecrets("Authorization: Bearer\tabc.def", {}), "Authorization: Bearer\t***");
    EQ(redactSecrets("Authorization: Bearer   \t abc.def end", {}), "Authorization: Bearer   \t *** end");
    EQ(redactSecrets("BEARER\ttok", {}), "BEARER\t***");

    // a registered secret goes wherever it is, in the forms a URL gives it
    EQ(redactSecrets("key is " + key + "!", k), "key is ***!");
    EQ(redactSecrets(key + key, k), "******");
    EQ(redactSecrets("nothing here", k), "nothing here");
    EQ(redactSecrets("", k), "");
    EQ(redactSecrets("text", {""}), "text");   // an empty secret is ignored, not "every position"

    // percent-encoded: a key with characters a URL escapes, as ffmpeg or a server may print it
    const std::string odd = "a b/c?d&e=f+g%h#i";
    const std::vector<std::string> ko = {odd};
    EQ(redactSecrets("x " + odd + " y", ko), "x *** y");
    EQ(redactSecrets("x a%20b%2Fc%3Fd%26e%3Df%2Bg%25h%23i y", ko), "x *** y");
    EQ(redactSecrets("x a%20b%2fc%3fd%26e%3df%2bg%25h%23i y", ko), "x *** y");
    EQ(redactSecrets("x a+b%2Fc%3Fd%26e%3Df%2Bg%25h%23i y", ko), "x *** y");
    EQ(redactSecrets("x %61%20%62%2F%63%3F%64%26%65%3D%66%2B%67%25%68%23%69 y", ko), "x *** y");
    // only SOME of the reserved characters escaped, in either case, in any mix: found by decoding, not by listing the encodings
    EQ(redactSecrets("x a b%2Fc?d&e=f+g%h#i y", ko), "x *** y");   // (a space left alone)
    EQ(redactSecrets("x a%20b/c?d&e=f%2Bg%h#i y", ko), "x *** y");
    EQ(redactSecrets("x a+b/c%3fd%26e=f%2Bg%25h#i y", ko), "x *** y");
    EQ(redactSecrets("x a%20b%2fc%3Fd&e%3Df%2bg%25h%23i y", ko), "x *** y");
    EQ(redactSecrets("x %61%20b/c?d&e=f+g%25h#i y", ko), "x *** y");
    {
        const std::vector<std::string> kk = {"Zx81Qp/Lm0+aTr=Vb92"};
        for (const char* v : {"Zx81Qp/Lm0+aTr=Vb92", "Zx81Qp%2FLm0%2BaTr%3DVb92", "Zx81Qp%2fLm0+aTr%3dVb92", "Zx81Qp/Lm0%2baTr=Vb92", "Zx81Qp%2FLm0+aTr=Vb92", "%5a%78%38%31Qp/Lm0+aTr=Vb92"})
            EQ(redactSecrets(std::string("open ") + v + " now", kk), "open *** now");
    }
    // an alphanumeric key written with every byte encoded
    EQ(redactSecrets("%61%62%63", {"abc"}), "***");
    EQ(redactSecrets("%61%62%63", {}), "%61%62%63");   // (nothing registered, nothing to know)

    // the key as a substring of other text: gone from it, over-redaction is accepted
    EQ(redactSecrets("the latest build", {"test"}), "the la*** build");
    EQ(redactSecrets("abcabc", {"abc"}), "******");
    {
        const std::string r = redactSecrets("xx" + key + "yy" + key.substr(0, 10) + "zz", k);
        CHECK(!has(r, key));
    }
    // two secrets, one inside the other
    EQ(redactSecrets("rtmp://h/app/abcd and abc", {"abc", "abcd"}), "rtmp://h/app/*** and ***");

    // the composed address as a registered secret
    {
        const std::string url = "srt://host:9000?streamid=" + key + "&passphrase=" + key + "2";
        const std::string r = redactSecrets("failed: " + url + " (timeout)", {url, key});
        CHECK(!has(r, key));
        CHECK(has(r, "(timeout)"));
    }

    // argv: the address, a WHIP token after -authorization (registered or not), quoting
    {
        const std::vector<std::string> argv = {"ffmpeg", "-i", "pipe:0", "-authorization", "tok:en with space", "-f", "whip", "https://h/whip", "a b"};
        const std::string r = redactArgv(argv, {});
        EQ(r, "ffmpeg -i pipe:0 -authorization *** -f whip https://h/whip \"a b\"");
        const std::string r2 = redactArgv({"ffmpeg", "-f", "flv", "rtmp://h/app/" + key}, k);
        EQ(r2, "ffmpeg -f flv rtmp://h/app/***");
        EQ(redactArgv({"x", ""}, {}), "x \"\"");
    }
    // a long line with the key many times
    {
        std::string s;
        for (int i = 0; i < 200; ++i) s += "rtmp://h/app/" + key + " ";
        CHECK(!has(redactSecrets(s, {}), key));
    }
    if (g_failures) return 1;
    std::printf("OK record_stream_redact\n");
    return 0;
}
