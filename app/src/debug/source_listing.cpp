// See source_listing.h.  Every line comes from an untrusted file: columns are checked before they are read.
#include "source_listing.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_map>

namespace vj {

namespace {

// rmac's listing.h
constexpr size_t kLnCol = 0;      // line number, %5d
constexpr size_t kLocCol = 7;     // location, %08X
constexpr size_t kDataCol = 17;   // emitted bytes, 2 hex digits each
constexpr size_t kDataEnd = kDataCol + 20;
constexpr size_t kTagCol = 38;
constexpr size_t kSrcCol = 40;

constexpr uintmax_t kMaxFileBytes = 64ull * 1024 * 1024;
// rmac builds each listing line in a 1024-byte image (listing.h IMAGESIZ), so no source it lists is wider; a wider one,
// tabs expanded, is cut there.  All the source text kept is capped too: tab expansion must not turn a listing within
// the file cap into several times that in memory.
constexpr size_t kMaxSourceCols = 1024;
constexpr uint32_t kBusMask = 0xFFFFFF;
constexpr size_t kMaxTextBytes = (size_t)kMaxFileBytes;

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string baseName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string withExtension(const std::string& path, const char* ext) {
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    const bool hasExt = dot != std::string::npos && (slash == std::string::npos || dot > slash);
    return (hasExt ? path.substr(0, dot) : path) + ext;
}

bool allSpaces(const std::string& s, size_t a, size_t b) {
    for (size_t i = a; i < b && i < s.size(); i++)
        if (s[i] != ' ') return false;
    return true;
}

// Tab stops every 8 columns of the listing line; the source starts at column 40, a multiple of 8, so they are the
// source's own tab stops too.  At most `max` characters.
std::string expandTabs(const std::string& s, size_t max) {
    std::string out;
    out.reserve(std::min(s.size(), max));
    for (char c : s) {
        if (out.size() >= max) break;
        if (c == '\t') {
            do out += ' ';
            while (out.size() % 8 && out.size() < max);
        } else {
            out += c;
        }
    }
    return out;
}

std::string lowerCopy(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// The file an `include` / `.include` line names, "" for any other line.  The directive is the first word, or the second
// after a label; its operand is read whole, so a quoted name keeps its spaces (and a ';' inside the quotes).  The
// comment (after ';') is ignored.
std::string includedName(const std::string& code) {
    const size_t n = code.size();
    auto space = [&code](size_t i) { return std::isspace((unsigned char)code[i]) != 0; };
    size_t i = 0;
    for (int k = 0; k < 2; k++) {
        while (i < n && space(i)) i++;
        if (i >= n || code[i] == ';') return std::string();
        size_t j = i;
        while (j < n && !space(j) && code[j] != ';') j++;
        const std::string word = lowerCopy(code.substr(i, j - i));
        i = j;
        if (word != "include" && word != ".include") continue;
        while (i < n && space(i)) i++;
        if (i >= n || code[i] == ';') return std::string();
        const char q = code[i];
        if (q == '"' || q == '\'') {
            const size_t close = code.find(q, i + 1);
            if (close != std::string::npos) return code.substr(i + 1, close - i - 1);
            // No closing quote: the rest of the line up to a comment, without trailing blanks.
            size_t e = code.find(';', i + 1);
            if (e == std::string::npos) e = n;
            while (e > i + 1 && space(e - 1)) e--;
            return code.substr(i + 1, e - i - 1);
        }
        size_t e = i;
        while (e < n && !space(e) && code[e] != ';') e++;
        return code.substr(i, e - i);
    }
    return std::string();
}

// One line of the listing, by columns.
struct Row {
    bool numbered = false;
    uint32_t number = 0;
    bool located = false;
    uint32_t location = 0;
    bool equate = false;
    std::vector<uint8_t> bytes, known;
    char tag = ' ';
    std::string source;   // raw (tabs kept)
    bool hasSource = false;
};

// False when the line does not have the listing's columns.
bool parseRow(std::string line, Row& r) {
    if (line.size() < kSrcCol) line.resize(kSrcCol, ' ');
    // line number: right-aligned digits or blank
    bool digits = false, gap = false;
    uint32_t n = 0;
    for (size_t i = kLnCol; i < kLnCol + 5; i++) {
        const char c = line[i];
        if (c == ' ') {
            if (digits) gap = true;
            continue;
        }
        if (c < '0' || c > '9' || gap) return false;
        digits = true;
        n = n * 10 + (uint32_t)(c - '0');
    }
    if (line[5] != ' ' || line[6] != ' ') {
        // rmac writes %5d, so a number past 99999 pushes into the gap: accept up to two more digits there.
        if (!digits) return false;
        size_t i = 5;
        while (i < kLocCol && line[i] >= '0' && line[i] <= '9') n = n * 10 + (uint32_t)(line[i++] - '0');
        if (!allSpaces(line, i, kLocCol)) return false;
    }
    r.numbered = digits;
    r.number = n;
    // location: eight hex digits or blank
    if (allSpaces(line, kLocCol, kLocCol + 8)) {
        r.located = false;
    } else {
        uint32_t v = 0;
        for (size_t i = kLocCol; i < kLocCol + 8; i++) {
            const int d = hexDigit(line[i]);
            if (d < 0) return false;
            v = (v << 4) | (uint32_t)d;
        }
        r.located = true;
        r.location = v;
    }
    if (line[15] != ' ') return false;
    if (line[16] == '=') {   // equ: "=vvvvvvvv"
        for (size_t i = 17; i < 25; i++)
            if (hexDigit(line[i]) < 0) return false;
        if (!allSpaces(line, 25, kTagCol)) return false;
        r.equate = true;
    } else {
        if (line[16] != ' ') return false;
        size_t i = kDataCol;
        for (; i < kDataEnd; i += 2) {
            const char a = line[i], b = line[i + 1];
            if (a == ' ' && b == ' ') break;
            if ((a == 'x' || a == 'X') && (b == 'x' || b == 'X')) {
                r.bytes.push_back(0);
                r.known.push_back(0);
                continue;
            }
            const int hi = hexDigit(a), lo = hexDigit(b);
            if (hi < 0 || lo < 0) return false;
            r.bytes.push_back((uint8_t)(hi * 16 + lo));
            r.known.push_back(1);
        }
        if (!allSpaces(line, i, kTagCol)) return false;
        if (!r.bytes.empty() && !r.located) return false;   // bytes always come with their location
    }
    if (line[37] != ' ') return false;
    r.tag = line[kTagCol];
    r.source = line.substr(kSrcCol);
    r.hasSource = r.source.find_first_not_of(" \t") != std::string::npos;
    return true;
}

// The line ends, after `from`, with rmac's name and version: "RMAC 2.2.25 (Unix)".
bool rmacVersionTail(const std::string& line, size_t from) {
    size_t e = line.size();
    while (e > from && line[e - 1] == ' ') e--;
    if (e <= from || line[e - 1] != ')') return false;
    const size_t open = line.rfind(" (", e - 1);
    if (open == std::string::npos || open < from) return false;
    // "RMAC d.d.d" right before " ("
    size_t v = open;
    int parts = 0;
    while (v > from) {
        size_t d = v;
        while (d > from && line[d - 1] >= '0' && line[d - 1] <= '9') d--;
        if (d == v) return false;
        parts++;
        v = d;
        if (v > from && line[v - 1] == '.') {
            v--;
            continue;
        }
        break;
    }
    return parts == 3 && v >= from + 5 && line.compare(v - 5, 5, "RMAC ") == 0;
}

// After a header's page number at `from`: spaces, rmac's time "%d:%02d:%02d am|pm", a space and its date "%d-Mon-%d"
// (the month may be blank), then at least one space.  Where the rest starts, or npos when the line has no such stamp.
size_t headerStampEnd(const std::string& line, size_t from) {
    size_t i = from;
    auto spaces = [&](size_t min) {
        const size_t s = i;
        while (i < line.size() && line[i] == ' ') i++;
        return i - s >= min;
    };
    auto digits = [&](size_t min, size_t max) {
        const size_t s = i;
        while (i < line.size() && i - s < max && line[i] >= '0' && line[i] <= '9') i++;
        return i - s >= min && !(i < line.size() && line[i] >= '0' && line[i] <= '9');
    };
    auto lit = [&](const char* t) {
        const size_t n = std::strlen(t);
        if (line.compare(i, n, t) != 0) return false;
        i += n;
        return true;
    };
    if (!spaces(1) || !digits(1, 2) || !lit(":") || !digits(2, 2) || !lit(":") || !digits(2, 2) || !lit(" "))
        return std::string::npos;
    if (!lit("am") && !lit("pm")) return std::string::npos;
    if (!lit(" ") || !digits(1, 2) || !lit("-")) return std::string::npos;
    size_t letters = 0;
    while (i < line.size() && letters < 3 && std::isalpha((unsigned char)line[i])) i++, letters++;
    if (!lit("-") || !digits(4, 4) || !spaces(1)) return std::string::npos;
    return i;
}

// The page header: "<title><file>  Page N  <time> <date>  RMAC x.y.z (platform)", which rmac writes as "%-40s%-20s Page"
// (listing.c).  `field` is everything before " Page " (title and file).  A title that fits its 40 columns leaves the file
// at column 40, padded to 20 columns, so " Page " is at column 60 (even when a title of all 40 columns leaves no space
// before the file), or right after a longer name: `file` is then read from column 40 (a name with spaces stays whole)
// and `exact` is set.  A longer title pushes the file right and runs into it
// with no space between, so nothing says where the file starts: `file` is only the last word, a guess, and `exact` is
// clear.  False for any other line.
//
// Only a line with the header's whole shape is one: " Page " no earlier than column 60 (the title and file columns are
// at least that wide), the page number right after it, then rmac's time and date ("7:42:10 pm 17-Dec-2026",
// listing.c's time_string / date_string), and the line ending with the assembler's name and version,
// "RMAC 2.2.25 (Unix)", or naming the "Macro Assembler" after the date.  A source line that only mentions a page of
// RMAC, even past column 60, is not.
bool parseHeader(const std::string& line, std::string& field, std::string& file, bool& exact) {
    constexpr size_t kTitleCols = 40, kNameCols = 20;
    const size_t page = line.find(" Page ", kTitleCols + kNameCols);
    if (page == std::string::npos) return false;
    size_t num = page + 6;
    const size_t digits = num;
    while (num < line.size() && line[num] >= '0' && line[num] <= '9') num++;
    if (num == digits || (num < line.size() && line[num] != ' ')) return false;
    const size_t stamp = headerStampEnd(line, num);
    if (stamp == std::string::npos) return false;
    if (!rmacVersionTail(line, stamp) && line.find("Macro Assembler", stamp) == std::string::npos) return false;
    size_t end = page;
    while (end > 0 && line[end - 1] == ' ') end--;
    size_t first = 0;
    while (first < end && line[first] == ' ') first++;
    field = line.substr(first, end - first);
    // " Page " at column 60: both fit their columns.  Further right, only a space at column 39 and a file that runs up
    // to " Page " say the title fit (a longer title runs into the file with no space).
    exact = end > kTitleCols && line[kTitleCols] != ' ' &&
            (page == kTitleCols + kNameCols || (line[kTitleCols - 1] == ' ' && end == page));
    if (exact) {
        file = line.substr(kTitleCols, end - kTitleCols);
        return true;
    }
    size_t start = end;
    while (start > 0 && line[start - 1] != ' ') start--;
    file = line.substr(start, end - start);
    return true;
}

// An include's operand (or a header's name) as a file's identity: '\' and '/' are the same separator, and a leading
// "./" says nothing.  Folders are kept: one/common.inc and two/common.inc are different files.
std::string normalPath(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    size_t from = 0;   // skipped, then cut once: erasing pair by pair would move the rest of a long name every time
    while (p.size() - from > 2 && p.compare(from, 2, "./") == 0) from += 2;
    return from ? p.substr(from) : p;
}

// `s` ends with `f`, which is all of `s` or follows one of the characters in `after` ("": any character).
bool endsWithName(const std::string& s, const std::string& f, const char* after) {
    if (f.empty() || f.size() > s.size() || s.compare(s.size() - f.size(), f.size(), f) != 0) return false;
    return f.size() == s.size() || !*after || std::strchr(after, s[s.size() - f.size() - 1]) != nullptr;
}

// The files a listing names (SourceListing::files_): each by the path its include gave, and found by name and by how
// a header ends.  A header may name a file by its bare name only, so the files are also kept by their base names: a
// title that runs into the file name is matched against the known base names it ends with, in time that grows with
// the longest name, not with how many files there are.  Each path is in files_ once.
class FileNames {
public:
    explicit FileNames(std::vector<std::string>& files) : files_(files) {}

    int find(const std::string& f) const {
        const auto it = byName_.find(f);
        return it == byName_.end() ? -1 : it->second;
    }
    int add(const std::string& f) {
        const int i = find(f);
        if (i >= 0) return i;
        files_.push_back(f);
        enter((int)files_.size() - 1);
        return (int)files_.size() - 1;
    }
    void rename(int i, const std::string& f) {
        leave(i);
        files_[(size_t)i] = f;
        enter(i);
    }
    // The known files with base name `base`, in the order they were named.
    const std::vector<int>& withBase(const std::string& base) const {
        static const std::vector<int> none;
        if (base.empty()) return none;
        const auto it = byBase_.find(base);
        return it == byBase_.end() ? none : it->second;
    }
    // The longest known base name `s` ends with; `spaced`: only a name that is all of `s` or follows a space in it.
    // "": none.
    std::string longestSuffix(const std::string& s, bool spaced) const {
        size_t best = 0;
        uint64_t h = 0;
        const size_t n = std::min(s.size(), maxLen_);
        for (size_t len = 1; len <= n; len++) {   // the hash of the last `len` characters, read backwards
            const size_t at = s.size() - len;
            h = h * kMul + (unsigned char)s[at];
            if (spaced && at > 0 && s[at - 1] != ' ') continue;
            const auto range = byEnd_.equal_range(h);
            for (auto it = range.first; it != range.second; ++it)
                if (it->second.size() == len && s.compare(at, len, it->second) == 0) best = len;
        }
        return s.substr(s.size() - best);
    }

private:
    static constexpr uint64_t kMul = 1099511628211ull;
    static uint64_t hashOf(const std::string& f) {
        uint64_t h = 0;
        for (size_t i = f.size(); i-- > 0;) h = h * kMul + (unsigned char)f[i];
        return h;
    }
    void enter(int i) {
        const std::string& f = files_[(size_t)i];
        byName_[f] = i;
        const std::string base = baseName(f);
        std::vector<int>& same = byBase_[base];
        if (same.empty()) byEnd_.emplace(hashOf(base), base);
        same.push_back(i);
        maxLen_ = std::max(maxLen_, base.size());
    }
    void leave(int i) {
        const std::string& f = files_[(size_t)i];
        byName_.erase(f);
        const std::string base = baseName(f);
        const auto b = byBase_.find(base);
        if (b == byBase_.end()) return;
        b->second.erase(std::remove(b->second.begin(), b->second.end(), i), b->second.end());
        if (!b->second.empty()) return;
        byBase_.erase(b);
        const auto range = byEnd_.equal_range(hashOf(base));
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second != base) continue;
            byEnd_.erase(it);
            break;
        }
    }

    std::vector<std::string>& files_;
    std::unordered_map<std::string, int> byName_;
    std::unordered_map<std::string, std::vector<int>> byBase_;
    std::unordered_multimap<uint64_t, std::string> byEnd_;   // each base name once, by the hash of its characters
    size_t maxLen_ = 0;
};

}  // namespace

bool parseCodeHex(const std::string& hex, std::vector<uint8_t>& out) {
    out.clear();
    int hi = -1;
    for (char c : hex) {
        if (c == ' ') continue;
        const int d = hexDigit(c);
        if (d < 0) return false;
        if (hi < 0) {
            hi = d;
        } else {
            out.push_back((uint8_t)(hi * 16 + d));
            hi = -1;
        }
    }
    return hi < 0;
}

// ---- SourceListing ---------------------------------------------------------------------------------------------------

void SourceListing::clear() {
    files_.clear();
    shown_.clear();
    lines_.clear();
    codes_.clear();
    runs_.clear();
    index_.clear();
    index4_.clear();
    looseIndex_.clear();
    looseOffsets_.clear();
    wild_.clear();
    byLocation_.clear();
    byFile_.clear();
}

size_t SourceListing::codeBytes() const {
    size_t n = 0;
    for (const ListingRun& r : runs_) n += r.bytes.size();
    return n;
}

ListingParse SourceListing::parse(const char* text, size_t size, const std::string& name, size_t maxLines) {
    clear();
    if (!text || !size) return ListingParse::NotListing;

    int cur = -1;                        // the current file; -1 until the first line names one
    int guessed = -1;                    // the file named after the listing itself (no header named it yet)
    FileNames names(files_);
    auto findFile = [&names](const std::string& f) -> int { return names.find(f); };
    auto fileIndex = [&names](const std::string& f) -> int { return names.add(f); };
    auto current = [&]() -> uint32_t {
        if (cur < 0) cur = guessed = fileIndex(baseName(withExtension(name, ".s")));
        return (uint32_t)cur;
    };
    struct Include {
        int file;
        uint32_t line;
    };
    std::vector<Include> stack;          // the files an include line entered from, and that line's number
    std::vector<uint32_t> lastNumber;    // per file: the last line number seen in it
    auto last = [&lastNumber](uint32_t f) -> uint32_t& {
        if (lastNumber.size() <= f) lastNumber.resize(f + 1, 0);
        return lastNumber[f];
    };
    std::string pendingInclude;          // the previous line was an include: the next one may be its line 1
    uint32_t pendingLine = 0;
    auto enterPending = [&]() {
        stack.push_back({cur, pendingLine});
        cur = fileIndex(normalPath(pendingInclude));
        pendingInclude.clear();
    };
    // An included file of K lines included on line K: its last line K is numbered, and the includer's next line is
    // K + 1, which is also what the included file's next line would be.  The numbers cannot tell the two apart, so
    // the lines stay in the included file until the numbers drop back to K + 1 (it was the included file) or a page
    // header names the includer (it was the includer: the lines from `start` are moved back to it).
    struct Ambiguity {
        bool open = false;
        size_t start = 0;                // the first line that may be the includer's
        size_t depth = 0;                // stack.size() when it opened: stack[depth - 1] is the includer
        int included = -1;
    } amb;
    // rmac lists a line when it has read the next one, so a page header names the file of the line after the first
    // row on its page (a page that starts at an include line names the included file).  0: nothing pending; 1: the
    // header was just read, skip the next row; 2: the next row that starts a source line is in `headerName`.
    int headerState = 0;
    std::string headerName;
    // The header's title and file, and whether the columns say exactly where the file starts (parseHeader).  A file
    // the columns name but nothing else does yet is trusted; otherwise the known files whose base name is the longest
    // one the header ends with (after a space, when the columns named a file) are the candidates.  A header that
    // spells out a candidate's path names it (the longest such); one that gives only part of the path (a bare name)
    // names the one candidate it fits, else the file being listed or the nearest includer among them, else nothing:
    // includes in different folders may share a name.  A header whose title ran into the file and that ends with no
    // known file names nothing: its last word may be a piece of the name or run into the title.
    std::string headerField;
    bool headerExact = false;
    auto resolveHeader = [&](uint32_t file) {
        if (headerExact && findFile(headerName) >= 0) return;
        const std::string field = normalPath(headerField);
        const std::string base = names.longestSuffix(baseName(field), headerExact);   // "": no candidates
        int spelled = -1;    // the longest candidate the header spells out whole
        std::vector<int> fit;   // the candidates the header's name is part of
        for (int k : names.withBase(base)) {
            const std::string& f = files_[(size_t)k];
            const bool longer = spelled < 0 || f.size() > files_[(size_t)spelled].size();
            if (longer && endsWithName(field, f, headerExact ? "/ " : "")) spelled = k;
            if (!headerExact || endsWithName(f, headerName, "/")) fit.push_back(k);
        }
        auto fits = [&fit](int f) { return std::find(fit.begin(), fit.end(), f) != fit.end(); };
        int pick = spelled;
        if (pick < 0 && fit.size() == 1) pick = fit[0];
        if (pick < 0 && fits((int)file)) pick = (int)file;
        for (size_t k = stack.size(); pick < 0 && k-- > 0;)
            if (fits(stack[k].file)) pick = stack[k].file;
        if (pick >= 0) headerName = files_[(size_t)pick];
        else if (!headerExact || fit.size() > 1) headerName.clear();
    };
    auto applyHeader = [&](uint32_t& file) {
        resolveHeader(file);
        const int g = guessed;   // only the first header can rename the file named after the listing
        guessed = -1;
        if (headerName.empty()) return;
        const int f = findFile(headerName);
        if ((int)file == f) {
            if (amb.open && amb.included == f) amb.open = false;   // still in the included file
            return;
        }
        for (size_t k = stack.size(); k-- > 0;) {   // a file further up the include stack: its includes have ended
            if (stack[k].file != f) continue;
            if (amb.open && k + 1 == amb.depth) {
                for (size_t i = amb.start; i < lines_.size(); i++)
                    if ((int)lines_[i].file == amb.included) lines_[i].file = (uint32_t)f;
                last((uint32_t)f) = last((uint32_t)amb.included);
                last((uint32_t)amb.included) = stack[k].line;
            }
            if (k < amb.depth) amb.open = false;
            stack.resize(k);
            cur = f;
            file = (uint32_t)f;
            return;
        }
        // A file named only after the listing (rmac -lNAME): the header says what it really is.
        if (f < 0 && (int)file == g && stack.empty()) {
            names.rename(g, headerName);
            return;
        }
        cur = fileIndex(headerName);
        file = (uint32_t)cur;
    };
    bool skipSubtitle = false;
    size_t good = 0, bad = 0;
    size_t textLeft = kMaxTextBytes;

    size_t pos = 0;
    while (pos < size) {
        const char* nl = static_cast<const char*>(std::memchr(text + pos, '\n', size - pos));
        const size_t end = nl ? (size_t)(nl - text) : size;
        std::string line(text + pos, end - pos);
        pos = end + 1;
        // LF, CRLF, or a CRLF file that went through a second LF -> CRLF conversion (CR CR LF): every CR before the LF
        // is the line end, not a control character in the source.
        while (!line.empty() && line.back() == '\r') line.pop_back();
        size_t ff = 0;
        while (ff < line.size() && line[ff] == '\f') ff++;
        if (ff) line.erase(0, ff);
        if (skipSubtitle) {   // the line after a header is the subtitle, whatever it says
            skipSubtitle = false;
            continue;
        }
        if (line.find_first_not_of(' ') == std::string::npos) continue;
        // Control characters in the source are listed as ^X; anything else is not a listing.
        bool binary = false;
        for (char c : line)
            if ((unsigned char)c < 0x20 && c != '\t') binary = true;
        Row r;
        const bool row = !binary && parseRow(line, r);
        // A header with an empty title has the row's columns too (all blank), so a row only counts as one when it
        // carries a number, a location or bytes.
        std::string named, field;
        bool exact = false;
        if (!binary && (!row || (!r.numbered && !r.located && !r.equate)) && parseHeader(line, field, named, exact)) {
            if (!named.empty()) {
                headerName = normalPath(named);
                headerField = field;
                headerExact = exact;
                headerState = 1;
            }
            skipSubtitle = true;
            good++;
            continue;
        }
        if (!row) {
            bad++;
            continue;
        }
        good++;
        const bool afterHeader = headerState == 1;
        if (afterHeader) headerState = 2;

        // A row with bytes and nothing else: the previous line's next bytes.
        if (!r.numbered && !r.hasSource && !r.bytes.empty() && !codes_.empty()) {
            ListingCode& lastCode = codes_.back();
            ListingRun& run = runs_[lastCode.run];
            if (r.location == lastCode.location + lastCode.len && lastCode.pos + lastCode.len == run.bytes.size()) {
                run.bytes.insert(run.bytes.end(), r.bytes.begin(), r.bytes.end());
                run.known.insert(run.known.end(), r.known.begin(), r.known.end());
                lastCode.len += (uint32_t)r.bytes.size();
                continue;
            }
        }

        SourceLine sl;
        uint32_t file = current();
        sl.expanded = !r.numbered && r.hasSource && (r.tag == '@' || r.tag == '#');
        const bool plain = !r.numbered && r.hasSource && !sl.expanded;   // a line of the file listed with no number
        if (r.numbered) {
            const uint32_t prev = last(file);
            const bool follows = prev == 0 || r.number == prev + 1;
            if (!pendingInclude.empty() && !follows && r.number == 1) {
                enterPending();
            } else if (!stack.empty() && !follows && (r.number == stack.back().line + 1 || r.number <= prev)) {
                cur = stack.back().file;   // back in the file that included this one
                stack.pop_back();
                if (stack.size() < amb.depth) amb.open = false;
            } else if (!stack.empty() && follows && prev != 0 && r.number == stack.back().line + 1 && !amb.open) {
                amb.open = true;
                amb.start = lines_.size();
                amb.depth = stack.size();
                amb.included = cur;
            }
            pendingInclude.clear();
            file = (uint32_t)cur;
        } else if (plain && !pendingInclude.empty()) {
            // The line after an include, listed without a number: rmac leaves the number out when the next line's
            // number is the same, so this is line 1 of the included file and the next line is line 1 of another
            // include.
            enterPending();
            file = (uint32_t)cur;
            last(file) = 0;
        }
        if (headerState == 2 && !afterHeader && (r.numbered || r.hasSource)) {
            headerState = 0;
            applyHeader(file);
        }
        if (r.numbered) {
            last(file) = r.number;
            sl.line = r.number;
        } else {
            sl.line = last(file);
            // A line of the file itself with no number: rmac prints the number only when the line counter has moved
            // on by the time the line is listed, which it has not for the last line of a file (end of input, or an
            // include ending where the includer's next line has the same number), nor for an include line whose
            // included file starts on the same number (an include on line 1).  It is the line after the last.
            if (plain) sl.line = ++last(file);
        }
        if (r.numbered || plain) {
            const std::string inc = includedName(r.source);
            if (!inc.empty()) {
                pendingInclude = inc;
                pendingLine = sl.line;
            }
        }
        if (lines_.size() >= maxLines) {
            clear();
            return ListingParse::TooLarge;
        }
        if (stack.size() > kMaxIncludeDepth) {
            clear();
            return ListingParse::TooDeep;
        }
        sl.file = file;
        sl.tag = r.tag;
        sl.text = expandTabs(r.source, std::min(kMaxSourceCols, textLeft));
        while (!sl.text.empty() && sl.text.back() == ' ') sl.text.pop_back();
        textLeft -= sl.text.size();
        lines_.push_back(std::move(sl));

        if (r.bytes.empty()) continue;
        ListingCode c;
        c.source = (uint32_t)lines_.size() - 1;
        c.location = r.location;
        c.len = (uint32_t)r.bytes.size();
        const bool joins = !runs_.empty() && runs_.back().location + runs_.back().bytes.size() == (uint64_t)r.location;
        if (!joins) {
            ListingRun run;
            run.location = r.location;
            runs_.push_back(std::move(run));
        }
        ListingRun& run = runs_.back();
        c.run = (uint32_t)runs_.size() - 1;
        c.pos = (uint32_t)run.bytes.size();
        run.bytes.insert(run.bytes.end(), r.bytes.begin(), r.bytes.end());
        run.known.insert(run.known.end(), r.known.begin(), r.known.end());
        codes_.push_back(c);
    }

    if (good == 0 || bad > good) {
        clear();
        return ListingParse::NotListing;
    }
    // Each file is shown by its base name, or by its whole path where another file has the same base name.
    std::unordered_map<std::string, unsigned> bases;
    for (const std::string& f : files_) bases[baseName(f)]++;
    shown_.reserve(files_.size());
    for (const std::string& f : files_) shown_.push_back(bases[baseName(f)] > 1 ? f : baseName(f));
    buildIndex();
    return codes_.empty() ? ListingParse::NoCode : ListingParse::Ok;
}

std::vector<size_t> SourceListing::around(size_t at, size_t span) const {
    std::vector<size_t> show;
    if (at >= lines_.size()) return show;
    const std::vector<uint32_t>& same = byFile_[lines_[at].file];
    const size_t k = (size_t)(std::lower_bound(same.begin(), same.end(), (uint32_t)at) - same.begin());
    for (size_t i = k - std::min(k, span); i < same.size() && i <= k + span; i++) show.push_back(same[i]);
    return show;
}

void SourceListing::buildIndex() {
    index_.clear();
    index4_.clear();
    looseIndex_.clear();
    looseOffsets_.clear();
    wild_.clear();
    byLocation_.clear();
    for (size_t i = 0; i < codes_.size(); i++) {
        const ListingCode& c = codes_[i];
        const ListingRun& r = runs_[c.run];
        byLocation_.emplace_back(c.location, (uint32_t)i);
        if (c.len >= 4 && r.known[c.pos] && r.known[c.pos + 1] && r.known[c.pos + 2] && r.known[c.pos + 3]) {
            index4_.emplace_back((uint32_t)r.bytes[c.pos] << 24 | (uint32_t)r.bytes[c.pos + 1] << 16 |
                                     (uint32_t)r.bytes[c.pos + 2] << 8 | r.bytes[c.pos + 3],
                                 (uint32_t)i);
            continue;
        }
        if (c.len >= 2 && r.known[c.pos] && r.known[c.pos + 1]) {
            index_.emplace_back((uint16_t)((r.bytes[c.pos] << 8) | r.bytes[c.pos + 1]), (uint32_t)i);
            continue;
        }
        // Every known byte of a code must agree, so its first one picks the memory it can match.
        uint32_t k = 0;
        while (k < c.len && !r.known[c.pos + k]) k++;
        if (k == c.len) {
            wild_.push_back((uint32_t)i);
            continue;
        }
        looseIndex_.emplace_back((k << 8) | r.bytes[c.pos + k], (uint32_t)i);
        looseOffsets_.push_back(k);
    }
    std::sort(index_.begin(), index_.end());
    std::sort(index4_.begin(), index4_.end());
    std::sort(looseIndex_.begin(), looseIndex_.end());
    std::sort(looseOffsets_.begin(), looseOffsets_.end());
    looseOffsets_.erase(std::unique(looseOffsets_.begin(), looseOffsets_.end()), looseOffsets_.end());
    std::sort(byLocation_.begin(), byLocation_.end());
    byFile_.assign(files_.size(), {});
    for (size_t i = 0; i < lines_.size(); i++) byFile_[lines_[i].file].push_back((uint32_t)i);
}

SourceHit SourceListing::match(const uint8_t* mem, size_t before, size_t after, uint32_t addr, size_t rowLen) const {
    SourceHit h;
    if (!mem || after == 0 || codes_.empty()) return h;
    // The places that agree best, without keeping them: how many, the first, and the ones at `addr`; each also among
    // the codes that cover the whole disassembled row (`len >= rowLen`), which win a tie.
    struct Best {
        unsigned n = 0, atN = 0;
        uint32_t first = 0, at = 0;
        void add(uint32_t ci, bool here) {
            if (!n++) first = ci;
            if (here && !atN++) at = ci;
        }
    };
    unsigned best = 0;
    Best all, whole;
    auto consider = [&](uint32_t ci) {
        h.examined++;
        const ListingCode& c = codes_[ci];
        const ListingRun& r = runs_[c.run];
        if (c.len > after) return;   // the memory we have does not hold the whole instruction
        unsigned score = 0;
        for (uint32_t k = 0; k < c.len; k++) {
            if (!r.known[c.pos + k]) continue;
            if (r.bytes[c.pos + k] != mem[k]) return;
            score++;
        }
        // What follows it.  A code shorter than the instruction disassembled here ends inside that instruction: the
        // bytes after it are the rest of the instruction, where the right line may have a relocation ("xx", no
        // score), so a shorter code would outscore it with them.  They are not context for it.
        for (size_t k = c.len; c.len >= rowLen && k < after && c.pos + k < r.bytes.size(); k++) {
            if (!r.known[c.pos + k]) continue;
            if (r.bytes[c.pos + k] != mem[k]) break;
            score++;
        }
        for (size_t k = 1; k <= before && k <= c.pos; k++) {                    // what precedes it
            const size_t at = c.pos - k;
            if (!r.known[at]) continue;
            if (r.bytes[at] != *(mem - k)) break;
            score++;
        }
        if (score == 0 || score < best) return;
        if (score > best) {
            best = score;
            all = Best();
            whole = Best();
        }
        const bool here = c.location == addr;
        all.add(ci, here);
        if (rowLen > 0 && c.len >= rowLen) whole.add(ci, here);
    };
    // The codes the listing puts at `addr` first, so a word the listing holds in more places than are compared is
    // still found where the listing's own address settles it; then at most kMaxPlaces codes of each first word.
    auto lo = std::lower_bound(byLocation_.begin(), byLocation_.end(), std::make_pair(addr, (uint32_t)0));
    unsigned here = 0;
    for (auto it = lo; it != byLocation_.end() && it->first == addr; ++it) {
        if (here++ == kMaxPlaces) {
            h.more = true;
            break;
        }
        consider(it->second);
    }
    auto bucket = [&](auto from, auto to) {
        unsigned n = 0;
        for (auto it = from; it != to; ++it) {
            if (codes_[it->second].location == addr) continue;   // compared above
            if (n++ == kMaxPlaces) {
                h.more = true;
                return;
            }
            consider(it->second);
        }
    };
    if (after >= 2) {
        const uint16_t key = (uint16_t)((mem[0] << 8) | mem[1]);
        auto from = std::lower_bound(index_.begin(), index_.end(), std::make_pair(key, (uint32_t)0));
        auto to = std::upper_bound(from, index_.end(), std::make_pair(key, UINT32_MAX));
        bucket(from, to);
    }
    // Codes whose own first four bytes are known agree only with the same four in memory: the rest of the first word's
    // codes are not compared (nor counted), so only codes with all four bytes alike are bounded as repeated code.
    if (after >= 4) {
        const uint32_t key = (uint32_t)mem[0] << 24 | (uint32_t)mem[1] << 16 | (uint32_t)mem[2] << 8 | mem[3];
        auto from = std::lower_bound(index4_.begin(), index4_.end(), std::make_pair(key, (uint32_t)0));
        auto to = std::upper_bound(from, index4_.end(), std::make_pair(key, UINT32_MAX));
        bucket(from, to);
    }
    for (uint32_t k : looseOffsets_) {
        if (k >= after) break;
        const uint32_t key = (k << 8) | mem[k];
        auto from = std::lower_bound(looseIndex_.begin(), looseIndex_.end(), std::make_pair(key, (uint32_t)0));
        auto to = std::upper_bound(from, looseIndex_.end(), std::make_pair(key, UINT32_MAX));
        bucket(from, to);
    }
    // Codes with no known byte of their own (a table of `dc.l label`) agree with any memory, so they are bounded the
    // same way: past kMaxPlaces of them only the address settles a match.
    unsigned nWild = 0;
    for (uint32_t ci : wild_) {
        if (codes_[ci].location == addr) continue;   // compared above
        if (nWild++ == kMaxPlaces) {
            h.more = true;
            break;
        }
        consider(ci);
    }
    if (best < kMinScore || all.n == 0) return h;
    h.score = best;
    h.candidates = all.n;
    // A tie between codes that end where the disassembled instruction ends and codes that end inside it: the ones that
    // agree with the instruction's length.
    const Best& pick = all.n > 1 && whole.n > 0 ? whole : all;
    if (pick.n == 1 && !h.more) {
        h.code = (int)pick.first;
        return h;
    }
    // The same bytes in several places, or places left uncompared: the listing's own address decides, when exactly one
    // of them is here.
    if (pick.atN == 1) h.code = (int)pick.at;
    return h;
}

std::vector<SourceHit> SourceListing::matchRows(const std::vector<CodeRow>& rows) const {
    std::vector<SourceHit> out(rows.size());
    if (codes_.empty()) return out;
    // The rows' bytes laid end to end, split into segments where a row does not follow the one before it.
    struct Segment {
        size_t start, end;
    };
    std::vector<Segment> segs;
    std::vector<uint8_t> buf, b;
    std::vector<size_t> off(rows.size(), 0);
    std::vector<int> segOf(rows.size(), -1);
    bool open = false;
    uint32_t next = 0;
    for (size_t i = 0; i < rows.size(); i++) {
        if (!parseCodeHex(rows[i].hex, b) || b.empty()) {
            open = false;
            continue;
        }
        // The 68000's bus is 24 bits: the disassembly wraps from $FFFFFE to 0 (cpu_view's disasmForward).
        if (!open || ((rows[i].addr ^ next) & kBusMask) != 0) segs.push_back({buf.size(), buf.size()});
        off[i] = buf.size();
        buf.insert(buf.end(), b.begin(), b.end());
        segs.back().end = buf.size();
        segOf[i] = (int)segs.size() - 1;
        next = rows[i].addr + (uint32_t)b.size();
        open = true;
    }
    for (size_t i = 0; i < rows.size(); i++) {
        if (segOf[i] < 0) continue;
        const Segment& sg = segs[(size_t)segOf[i]];
        const size_t len = (i + 1 < rows.size() && segOf[i + 1] == segOf[i] ? off[i + 1] : sg.end) - off[i];
        out[i] = match(buf.data() + off[i], off[i] - sg.start, sg.end - off[i], rows[i].addr, len);
    }
    return out;
}

const SourceLine* SourceListing::lineOf(const SourceHit& h) const {
    if (h.code < 0 || (size_t)h.code >= codes_.size()) return nullptr;
    return &lines_[codes_[(size_t)h.code].source];
}

std::string SourceListing::where(const SourceLine& l) const {
    std::string s = l.file < shown_.size() ? shown_[l.file] : std::string("?");
    char n[16];
    std::snprintf(n, sizeof n, ":%u", (unsigned)l.line);
    return s + n;
}

std::string SourceListing::where(const SourceHit& h) const {
    const SourceLine* l = lineOf(h);
    return l ? where(*l) : std::string();
}

// ---- ListingStore ----------------------------------------------------------------------------------------------------

namespace {

bool defaultReader(const std::string& path, std::vector<unsigned char>& out) {
    out.clear();
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::u8path(path);
    if (!std::filesystem::is_regular_file(p, ec) || ec) return false;
    const uintmax_t size = std::filesystem::file_size(p, ec);
    if (ec || size > kMaxFileBytes) return false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.resize((size_t)size);
    if (size && !f.read(reinterpret_cast<char*>(out.data()), (std::streamsize)size)) {
        out.clear();
        return false;
    }
    return true;
}

}  // namespace

void ListingStore::setContent(const std::string& path) {
    if (path == contentPath_) return;
    contentPath_ = path;
    // A pinned listing (--listing) goes with one game: the one loaded when it was given, or else the first to load.
    // It stays across that game's reloads; it goes when that game is unloaded or another loads.  Given before any game,
    // it waits (across a first load that failed) for the first game that loads.
    if (pinned_) {
        if (path.empty()) pinned_ = pinnedFor_.empty();
        else if (pinnedFor_.empty()) pinnedFor_ = path;
        else if (path != pinnedFor_) pinned_ = false;
    }
    if (!pinned_) {
        pickedPath_.clear();
        pinnedFor_.clear();
    }
    stale_ = true;
}

void ListingStore::setPicked(const std::string& path, bool pinned) {
    pickedPath_ = path;
    pinned_ = pinned && !path.empty();
    pinnedFor_ = pinned_ ? contentPath_ : std::string();
    stale_ = true;
}

void ListingStore::dropPicked() {
    if (pinned_ || pickedPath_.empty()) return;
    pickedPath_.clear();
    stale_ = true;
}

ListingParse ListingStore::read(const std::string& path, bool& readable) {
    std::vector<unsigned char> bytes;
    readable = reader ? reader(path, bytes) : defaultReader(path, bytes);
    if (!readable) {
        listing_.clear();
        return ListingParse::NotListing;
    }
    return listing_.parse(reinterpret_cast<const char*>(bytes.data()), bytes.size(), path);
}

void ListingStore::load() {
    stale_ = false;
    generation_++;
    listing_.clear();
    sourcePath_.clear();
    auto adopted = [this](const std::string& path) {
        sourcePath_ = path;
        char line[96];
        std::snprintf(line, sizeof line, "%zu source lines, %zu bytes of code from ", listing_.lines().size(), listing_.codeBytes());
        setStatus(line + baseName(path), false);
    };
    if (contentPath_.empty()) {   // a picked listing, even a pending --listing, is for a game: none is shown without one
        setStatus("No game is loaded", false);
        return;
    }
    bool readable = false;
    if (!pickedPath_.empty()) {
        const ListingParse r = read(pickedPath_, readable);
        if (r == ListingParse::Ok) adopted(pickedPath_);
        else if (!readable) setStatus("Could not read " + baseName(pickedPath_), true);
        else if (r == ListingParse::NoCode) setStatus(baseName(pickedPath_) + " lists no code", true);
        else if (r == ListingParse::TooLarge) setStatus(baseName(pickedPath_) + " has too many lines to load", true);
        else if (r == ListingParse::TooDeep) setStatus(baseName(pickedPath_) + " nests includes too deeply to load", true);
        else setStatus(baseName(pickedPath_) + " is not an rmac listing (rmac -l)", true);
        if (r != ListingParse::Ok) listing_.clear();
        return;
    }
    for (const char* ext : {".lst", ".prn", ".LST", ".PRN"}) {
        const std::string beside = withExtension(contentPath_, ext);
        if (beside == contentPath_) continue;
        if (read(beside, readable) == ListingParse::Ok) {
            adopted(beside);
            return;
        }
    }
    listing_.clear();
    setStatus("No listing. Assemble with rmac -l and load the .prn or .lst", false);
}

bool ListingStore::ensure() {
    if (stale_) load();
    return !listing_.empty();
}

}  // namespace vj
