#include "record/stream_redact.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

namespace vj::rec {

const char* const kRedacted = "***";

namespace {

std::string lower(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool unreserved(unsigned char c) { return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~'; }

std::string pct(const std::string& s, bool all, bool lowerHex)
{
    static const char* const up = "0123456789ABCDEF";
    static const char* const lo = "0123456789abcdef";
    const char* h = lowerHex ? lo : up;
    std::string r;
    for (unsigned char c : s) {
        if (!all && unreserved(c)) {
            r += (char)c;
        } else {
            r += '%';
            r += h[c >> 4];
            r += h[c & 15];
        }
    }
    return r;
}

void replaceAll(std::string& s, const std::string& needle)
{
    if (needle.empty()) return;
    size_t at = 0;
    while ((at = s.find(needle, at)) != std::string::npos) {
        s.replace(at, needle.size(), kRedacted);
        at += 3;
    }
}

bool sensitiveName(const std::string& nameIn)
{
    static const char* const names[] = {"streamid", "passphrase", "key", "token", "secret", "password", "pass", "pwd", "auth", "authorization",
                                        "apikey", "api_key", "access_token", "stream_key", "streamkey", "sig", "signature", "bearer"};
    const std::string n = lower(nameIn);
    for (const char* x : names)
        if (n == x) return true;
    return false;
}

bool rtmpFamily(const std::string& scheme)
{
    return scheme == "rtmp" || scheme == "rtmps" || scheme == "rtmpt" || scheme == "rtmpe" || scheme == "rtmpte" || scheme == "rtmpts";
}

bool urlEnd(char c) { return std::isspace((unsigned char)c) || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`'; }

// One URL (scheme already split off), cleaned.
std::string cleanUrl(const std::string& scheme, const std::string& rest)
{
    size_t authEnd = rest.find_first_of("/?#");
    std::string auth = rest.substr(0, authEnd == std::string::npos ? rest.size() : authEnd);
    std::string tail = authEnd == std::string::npos ? std::string() : rest.substr(authEnd);
    const size_t at = auth.rfind('@');
    if (at != std::string::npos) {
        const std::string user = auth.substr(0, at);
        const size_t colon = user.find(':');
        auth = (colon == std::string::npos ? std::string(kRedacted) : user.substr(0, colon) + ":" + kRedacted) + auth.substr(at);
    }
    // path / query / fragment
    std::string frag;
    size_t hash = tail.find('#');
    if (hash != std::string::npos) {
        frag = tail.substr(hash);
        tail.erase(hash);
    }
    std::string query;
    bool haveQuery = false;
    size_t q = tail.find('?');
    if (q != std::string::npos) {
        query = tail.substr(q + 1);
        tail.erase(q);
        haveQuery = true;
    }
    if (rtmpFamily(scheme) && tail.size() > 1) {   // "/app/KEY" -> "/app/***"
        const size_t second = tail.find('/', 1);
        if (second != std::string::npos) tail = tail.substr(0, second) + "/" + kRedacted;
    }
    if (haveQuery) {
        std::string out;
        size_t i = 0;
        while (i <= query.size()) {
            size_t amp = query.find('&', i);
            const std::string part = query.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
            const size_t eq = part.find('=');
            if (eq != std::string::npos && sensitiveName(part.substr(0, eq))) out += part.substr(0, eq + 1) + kRedacted;
            else if (eq == std::string::npos && rtmpFamily(scheme) && !part.empty()) out += kRedacted;   // rtmp://host/app?KEY
            else out += part;
            if (amp == std::string::npos) break;
            out += '&';
            i = amp + 1;
        }
        tail += "?" + out;
    }
    return scheme + "://" + auth + tail + frag;
}

std::string cleanUrls(const std::string& s)
{
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        const size_t sep = s.find("://", i);
        if (sep == std::string::npos) break;
        size_t b = sep;
        while (b > i && (std::isalnum((unsigned char)s[b - 1]) || s[b - 1] == '+' || s[b - 1] == '-' || s[b - 1] == '.')) --b;
        if (b == sep) {   // no scheme before it
            out.append(s, i, sep + 3 - i);
            i = sep + 3;
            continue;
        }
        size_t e = sep + 3;
        while (e < s.size() && !urlEnd(s[e])) ++e;
        size_t te = e;   // sentence punctuation after the address is not part of it
        while (te > sep + 3 && std::string(".,;:)]}!").find(s[te - 1]) != std::string::npos) --te;
        out.append(s, i, b - i);
        out += cleanUrl(lower(s.substr(b, sep - b)), s.substr(sep + 3, te - sep - 3));
        out.append(s, te, e - te);
        i = e;
    }
    out.append(s, i, std::string::npos);
    return out;
}

std::string cleanBearer(const std::string& s)
{
    std::string out;
    size_t i = 0;
    for (;;) {
        // case-insensitive search for "bearer "
        size_t at = std::string::npos;
        for (size_t k = i; k + 7 <= s.size(); ++k)
            if (lower(s.substr(k, 7)) == "bearer ") {
                at = k;
                break;
            }
        if (at == std::string::npos) break;
        size_t t = at + 7;
        while (t < s.size() && s[t] == ' ') ++t;
        size_t e = t;
        while (e < s.size() && (std::isalnum((unsigned char)s[e]) || std::string("-._~+/=").find(s[e]) != std::string::npos)) ++e;
        out.append(s, i, at + 7 - i);
        out += kRedacted;
        i = e;
        if (e == t) i = t;   // "Bearer " with nothing after it
    }
    out.append(s, i, std::string::npos);
    return out;
}

}  // namespace

std::string redactSecrets(const std::string& text, const std::vector<std::string>& secrets)
{
    std::string s = text;
    std::set<std::string> needles;
    for (const std::string& k : secrets) {
        if (k.empty()) continue;
        needles.insert(k);
        for (bool all : {false, true})
            for (bool lo : {false, true}) needles.insert(pct(k, all, lo));
        std::string plus = pct(k, false, false);
        for (size_t p = 0; (p = plus.find("%20", p)) != std::string::npos;) plus.replace(p, 3, "+");
        needles.insert(plus);
    }
    std::vector<std::string> ordered(needles.begin(), needles.end());
    std::sort(ordered.begin(), ordered.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const std::string& n : ordered) replaceAll(s, n);
    return cleanBearer(cleanUrls(s));
}

std::string redactArgv(const std::vector<std::string>& argv, const std::vector<std::string>& secrets)
{
    std::string out;
    bool afterAuth = false;
    for (const std::string& a : argv) {
        std::string x = afterAuth ? std::string(kRedacted) : redactSecrets(a, secrets);
        afterAuth = lower(a) == "-authorization";
        if (!out.empty()) out += ' ';
        if (x.find_first_of(" \t\"") != std::string::npos || x.empty()) {
            std::string q = "\"";
            for (char c : x) {
                if (c == '"') q += '"';
                q += c;
            }
            x = q + "\"";
        }
        out += x;
    }
    return out;
}

}  // namespace vj::rec
