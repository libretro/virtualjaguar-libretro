// See source_listing.h.  Every line comes from an untrusted file: columns are checked before they are read.
#include "source_listing.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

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

// The page header: "<title><file>  Page N  <time> <date>  RMAC x.y.z (platform)", the title padded to 40 columns.  `field`
// is everything before " Page " (title and file), `file` the file as far as the columns say: from column 40 when the
// title fits its column (a name with spaces stays whole), else the last word.  False for any other line.
bool parseHeader(const std::string& line, std::string& field, std::string& file) {
    const size_t page = line.find(" Page ");
    if (page == std::string::npos) return false;
    if (line.find("RMAC ", page) == std::string::npos && line.find("Macro Assembler", page) == std::string::npos) return false;
    size_t end = page;
    while (end > 0 && line[end - 1] == ' ') end--;
    size_t first = 0;
    while (first < end && line[first] == ' ') first++;
    field = line.substr(first, end - first);
    constexpr size_t kTitleCols = 40;
    if (end > kTitleCols && line[kTitleCols - 1] == ' ' && line[kTitleCols] != ' ') {
        file = line.substr(kTitleCols, end - kTitleCols);
        return true;
    }
    size_t start = end;
    while (start > 0 && line[start - 1] != ' ') start--;
    file = line.substr(start, end - start);
    return true;
}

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
    lines_.clear();
    codes_.clear();
    runs_.clear();
    index_.clear();
    looseIndex_.clear();
    looseOffsets_.clear();
    wild_.clear();
}

size_t SourceListing::codeBytes() const {
    size_t n = 0;
    for (const ListingRun& r : runs_) n += r.bytes.size();
    return n;
}

ListingParse SourceListing::parse(const char* text, size_t size, const std::string& name) {
    clear();
    if (!text || !size) return ListingParse::NotListing;

    int cur = -1;                        // the current file; -1 until the first line names one
    int guessed = -1;                    // the file named after the listing itself (no header named it yet)
    auto findFile = [this](const std::string& f) -> int {
        for (size_t i = 0; i < files_.size(); i++)
            if (files_[i] == f) return (int)i;
        return -1;
    };
    auto fileIndex = [&](const std::string& f) -> int {
        const int i = findFile(f);
        if (i >= 0) return i;
        files_.push_back(f);
        return (int)files_.size() - 1;
    };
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
        cur = fileIndex(baseName(pendingInclude));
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
    // The header's title and file.  When the columns' guess names no file yet, the longest known file the header ends
    // with (after a space) wins: a title past its 40 columns moves the name, so the guess holds part of the title or
    // only the name's last word.
    std::string headerField;
    auto resolveHeader = [&]() {
        if (findFile(headerName) >= 0) return;
        const std::string tail = baseName(headerField);
        size_t best = 0;
        for (const std::string& known : files_) {
            if (known.size() <= best || known.size() > tail.size()) continue;
            const size_t at = tail.size() - known.size();
            if (tail.compare(at, known.size(), known) == 0 && (at == 0 || tail[at - 1] == ' ')) {
                headerName = known;
                best = known.size();
            }
        }
    };
    auto applyHeader = [&](uint32_t& file) {
        resolveHeader();
        const int f = findFile(headerName);
        const int g = guessed;   // only the first header can rename the file named after the listing
        guessed = -1;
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
            files_[(size_t)g] = headerName;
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
        if (!binary && (!row || (!r.numbered && !r.located && !r.equate)) && parseHeader(line, field, named)) {
            if (!named.empty()) {
                headerName = baseName(named);
                headerField = field;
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
    buildIndex();
    return codes_.empty() ? ListingParse::NoCode : ListingParse::Ok;
}

void SourceListing::buildIndex() {
    index_.clear();
    looseIndex_.clear();
    looseOffsets_.clear();
    wild_.clear();
    for (size_t i = 0; i < codes_.size(); i++) {
        const ListingCode& c = codes_[i];
        const ListingRun& r = runs_[c.run];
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
    std::sort(looseIndex_.begin(), looseIndex_.end());
    std::sort(looseOffsets_.begin(), looseOffsets_.end());
    looseOffsets_.erase(std::unique(looseOffsets_.begin(), looseOffsets_.end()), looseOffsets_.end());
}

SourceHit SourceListing::match(const uint8_t* mem, size_t before, size_t after, uint32_t addr, size_t rowLen) const {
    SourceHit h;
    if (!mem || after == 0 || codes_.empty()) return h;
    unsigned best = 0;
    std::vector<uint32_t> tied;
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
        if (score > best) {
            best = score;
            tied.assign(1, ci);
        } else if (score == best && score > 0) {
            tied.push_back(ci);
        }
    };
    if (after >= 2) {
        const uint16_t key = (uint16_t)((mem[0] << 8) | mem[1]);
        auto lo = std::lower_bound(index_.begin(), index_.end(), std::make_pair(key, (uint32_t)0));
        for (auto it = lo; it != index_.end() && it->first == key; ++it) consider(it->second);
    }
    for (uint32_t k : looseOffsets_) {
        if (k >= after) break;
        const uint32_t key = (k << 8) | mem[k];
        auto lo = std::lower_bound(looseIndex_.begin(), looseIndex_.end(), std::make_pair(key, (uint32_t)0));
        for (auto it = lo; it != looseIndex_.end() && it->first == key; ++it) consider(it->second);
    }
    for (uint32_t ci : wild_) consider(ci);
    if (best < kMinScore || tied.empty()) return h;
    h.score = best;
    h.candidates = (unsigned)tied.size();
    // A tie between codes that end where the disassembled instruction ends and codes that end inside it: the ones that
    // agree with the instruction's length.
    if (tied.size() > 1 && rowLen > 0) {
        std::vector<uint32_t> whole;
        for (uint32_t ci : tied)
            if (codes_[ci].len >= rowLen) whole.push_back(ci);
        if (!whole.empty()) tied.swap(whole);
    }
    if (tied.size() == 1) {
        h.code = (int)tied[0];
        return h;
    }
    // The same bytes in several places: the listing's own address decides, when exactly one of them is here.
    int at = -1;
    for (uint32_t ci : tied) {
        if (codes_[ci].location != addr) continue;
        if (at >= 0) return h;
        at = (int)ci;
    }
    h.code = at;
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
    std::string s = l.file < files_.size() ? files_[l.file] : std::string("?");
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
    if (!pinned_) pickedPath_.clear();
    stale_ = true;
}

void ListingStore::setPicked(const std::string& path, bool pinned) {
    pickedPath_ = path;
    pinned_ = pinned && !path.empty();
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
    bool readable = false;
    if (!pickedPath_.empty()) {
        const ListingParse r = read(pickedPath_, readable);
        if (r == ListingParse::Ok) adopted(pickedPath_);
        else if (!readable) setStatus("Could not read " + baseName(pickedPath_), true);
        else if (r == ListingParse::NoCode) setStatus(baseName(pickedPath_) + " lists no code", true);
        else setStatus(baseName(pickedPath_) + " is not an rmac listing (rmac -l)", true);
        if (r != ListingParse::Ok) listing_.clear();
        return;
    }
    if (contentPath_.empty()) {
        setStatus("No game is loaded", false);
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
