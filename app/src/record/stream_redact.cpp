#include "record/stream_redact.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <utility>
#include <string>
#include <vector>

namespace vj::rec {

const char* const kRedacted = "***";

std::string percentDecode(const std::string& s, bool plus)
{
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        auto hv = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        if (s[i] == '%' && i + 2 < s.size() + 0 && hv(s[i + 1]) >= 0 && hv(s[i + 2]) >= 0) {
            o += char(hv(s[i + 1]) * 16 + hv(s[i + 2]));
            i += 2;
        } else if (s[i] == '+' && plus) {
            o += ' ';
        } else {
            o += s[i];
        }
    }
    return o;
}

bool sensitiveQueryName(const std::string& nameIn)
{
    static const char* const names[] = {"streamid", "passphrase", "key", "token", "secret", "password", "pass", "pwd", "auth", "authorization",
                                        "apikey", "api_key", "access_token", "stream_key", "streamkey", "sig", "signature", "bearer"};
    std::string n = nameIn;
    for (int round = 0; round < 4; round++) {   // (a name encoded twice is still a name; four rounds cover any sane spelling)
        std::string l = n;
        for (char& c : l) c = (char)std::tolower((unsigned char)c);
        for (const char* x : names)
            if (l == x) return true;
        const std::string d = percentDecode(n, true);
        if (d == n) break;
        n = d;
    }
    return false;
}

namespace {

std::string lower(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

int hexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// `s` percent-decoded (and with '+' as a space when `plus`), remembering for each decoded byte the span of the original it came from.  A
// '%' not followed by two hex digits stays a '%'.  Looking for a secret in this view finds it however a URL happened to escape it: all
// bytes, only some, upper or lower case hex, mixed.
struct Decoded {
    std::string text;
    std::vector<size_t> from, to;   // per decoded byte: [from, to) in the original
};

Decoded decodeView(const std::string& s, bool plus)
{
    Decoded d;
    d.text.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '%' && i + 2 < s.size() && hexVal(s[i + 1]) >= 0 && hexVal(s[i + 2]) >= 0) {
            d.text += char(hexVal(s[i + 1]) * 16 + hexVal(s[i + 2]));
            d.from.push_back(i);
            d.to.push_back(i + 3);
            i += 3;
        } else {
            d.text += (plus && s[i] == '+') ? ' ' : s[i];
            d.from.push_back(i);
            d.to.push_back(i + 1);
            ++i;
        }
    }
    return d;
}

void findSpans(const Decoded& d, const std::string& needle, std::vector<std::pair<size_t, size_t>>& spans)
{
    if (needle.empty()) return;
    for (size_t at = d.text.find(needle); at != std::string::npos; at = d.text.find(needle, at + 1))
        spans.emplace_back(d.from[at], d.to[at + needle.size() - 1]);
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
            if (eq != std::string::npos && sensitiveQueryName(part.substr(0, eq))) out += part.substr(0, eq + 1) + kRedacted;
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

bool blank(char c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f'; }

std::string cleanBearer(const std::string& s)
{
    std::string out;
    size_t i = 0;
    for (;;) {
        // case-insensitive "bearer" followed by one or more blanks (spaces or tabs)
        size_t at = std::string::npos;
        for (size_t k = i; k + 7 <= s.size(); ++k)
            if (lower(s.substr(k, 6)) == "bearer" && blank(s[k + 6])) {
                at = k;
                break;
            }
        if (at == std::string::npos) break;
        size_t t = at + 6;
        while (t < s.size() && blank(s[t])) ++t;
        size_t e = t;
        while (e < s.size() && (std::isalnum((unsigned char)s[e]) || std::string("-._~+/=").find(s[e]) != std::string::npos)) ++e;
        out.append(s, i, t - i);   // "Bearer" and the blanks as they were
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
    std::vector<std::pair<size_t, size_t>> spans;
    bool any = false;
    for (const std::string& k : secrets) any = any || !k.empty();
    if (any) {
        // Three views of the text: as it is, percent-decoded, percent-decoded with '+' for a space.  A secret found in any of them is
        // taken out of the original over the span it came from.
        const Decoded plain = decodeView(s, false), plus = decodeView(s, true);
        for (const std::string& k : secrets) {
            findSpans(plain, k, spans);
            findSpans(plus, k, spans);
        }
        // (the as-it-is view: a secret that itself holds a '%' is matched literally, which the decoded view would no longer show)
        for (const std::string& k : secrets) {
            if (k.empty()) continue;
            for (size_t at = s.find(k); at != std::string::npos; at = s.find(k, at + 1)) spans.emplace_back(at, at + k.size());
        }
    }
    if (!spans.empty()) {
        std::sort(spans.begin(), spans.end());
        std::vector<std::pair<size_t, size_t>> merged;
        for (const auto& sp : spans) {
            if (!merged.empty() && sp.first < merged.back().second) merged.back().second = std::max(merged.back().second, sp.second);
            else merged.push_back(sp);
        }
        std::string out;
        size_t at = 0;
        for (const auto& m : merged) {
            out.append(s, at, m.first - at);
            out += kRedacted;
            at = m.second;
        }
        out.append(s, at, std::string::npos);
        s = out;
    }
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
