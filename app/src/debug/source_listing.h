// Source-level debugging from rmac listings (#1313): which line of the program's source emitted the code at an
// address.  No ImGui and no core, so it unit-tests on text and bytes (app/tests/debug_listing_test.cpp, fixtures in
// app/tests/fixtures/listing).
//
// The listing is what `rmac -l` writes (rmac's listing.c; the default name is <source>.prn, `-lNAME` picks another,
// `-l*` leaves out the page headers).  One line per source line, at fixed columns:
//
//   0    0    1    1    2    2    3    3    4
//   0....5....0....5....0....5....0....5....0....
//   nnnnn  aaaaaaaa  dddddddddddddddddddd T source text
//          aaaaaaaa  dddd                       (the same line's next bytes: no number, no source)
//   nnnnn           =vvvvvvvv                   (equ / set)
//
// nnnnn is the line number in its file (left blank inside a macro or rept expansion), aaaaaaaa the location counter
// when the line emitted or reserved something, then the bytes it emitted in memory order -- two hex digits each, at
// most ten per row, "xx" for a byte a relocation fills in at link time -- and a tag: ' ', '@' a macro expansion,
// '#' a rept block, '.' a macro definition, '-' a line in a false conditional.  Pages start with a form feed, a header
// that names the file being assembled ("... game.s  Page 2  ...  RMAC 2.x.y (platform)"), a subtitle line and a blank
// line.
//
// The location is the section's own counter, not where the code runs: a relocatable object starts at 0, and GPU / DSP
// code assembled at $F03000 / $F1B000 sits somewhere in the cartridge or main RAM until the 68000 copies it there.  So
// code is found by its bytes, not by its address: the bytes of contiguous lines are kept as runs, and a window of
// memory around an address is compared with every place in the runs that starts with the same instruction word.  The
// place that agrees over the most known bytes wins ("xx" matches anything and counts for nothing); a tie is ambiguous
// (the same code assembled twice) unless the listing's own address settles it.  The codes at the address are compared
// first, then at most kMaxPlaces of those with the same first word: past that, only the address settles a match.
//
// Which file a line belongs to: an `include` line followed by a line 1 enters the included file, and the numbers
// dropping back to the include line's number + 1 return to the includer.  rmac lists a line once it has read the next
// one, so a line's number is printed only when the next line's number differs (an include on line 1, and the last
// line of a file, are listed without one), and a page header names the file of the line after the page's first row;
// the header settles which file that line is in.  A file is the path its include named, so includes in different
// folders with the same name stay apart; a header that names a file by its bare name settles on the one known file of
// that name, else on the file being listed or its nearest includer of that name, else names nothing.  The first file
// is named after the listing (`.s`) until the first header says otherwise (`-l*` has none).  A title wider than its 40
// columns runs into the file's name, so such a header names a file only when it ends with one already known.  One
// case stays open without a header: an include on line K of a file of K lines, where the includer's next line has the
// number the included file's next line would have; its lines stay in the included file until the numbers drop back or
// a header names the includer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace vj {

struct SourceLine {
    uint32_t file = 0;       // index into SourceListing::files()
    uint32_t line = 0;       // the line number in that file; an expansion has the number of the line that invoked it
    bool expanded = false;   // a macro or rept expansion line (the listing printed no number)
    char tag = ' ';
    std::string text;        // the source text, tabs expanded
};

// The bytes one source line emitted.
struct ListingCode {
    uint32_t source = 0;     // index into lines()
    uint32_t location = 0;   // the listing's location counter (section-relative for a relocatable object)
    uint32_t run = 0;        // index into runs()
    uint32_t pos = 0;        // where its bytes start in that run
    uint32_t len = 0;
};

// Bytes of lines that follow each other in memory.
struct ListingRun {
    uint32_t location = 0;          // the location counter of the first byte
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> known;     // 0: "xx" in the listing (a relocation): matches any byte
};

// Where an address came from.
struct SourceHit {
    int code = -1;           // index into codes(): the line whose bytes start at the address; -1: none (or ambiguous)
    unsigned candidates = 0; // places that agree as well as the best one (2 or more: the same code is in several places)
    unsigned score = 0;      // known bytes that agree around the address
    unsigned examined = 0;   // places compared to find it (the cost of the lookup)
    bool more = false;       // the instruction's first word is in more than kMaxPlaces places: not all were compared,
                             // so only the listing's own address can settle the match
    bool found() const { return code >= 0; }
};

// One disassembled instruction: its address and its bytes as hex ("4E75", "4EB9 0080 2340").
struct CodeRow {
    uint32_t addr = 0;
    std::string hex;
};

enum class ListingParse {
    Ok,          // lines and code
    NotListing,  // no line has the listing's columns
    NoCode,      // a listing, but nothing in it emitted a byte (only equates, or a listing of a data-less file)
    TooLarge,    // more source lines than SourceListing::kMaxLines: refused, nothing kept
    TooDeep,     // includes nested deeper than SourceListing::kMaxIncludeDepth: refused, nothing kept
};

class SourceListing {
public:
    // At most this many source lines are kept.  Each costs several times its few bytes of text (the line, its code and
    // a run of its own when its location does not follow the last), so a listing of a million tiny rows within the file
    // cap is refused rather than loaded; a Jaguar program, macro expansions and all, lists far fewer.
    static constexpr size_t kMaxLines = 1u << 20;
    // Includes nested deeper than this are refused: a page header naming no known file looks through the include stack,
    // so unbounded nesting and many such headers would cost depth x headers.  Real sources nest a few levels.
    static constexpr size_t kMaxIncludeDepth = 256;

    // `name` is the listing's own path: its stem names the source when no page header does.  Replaces everything.
    // `maxLines`: the cap on source lines (kMaxLines; a test passes a small one).
    ListingParse parse(const char* text, size_t size, const std::string& name, size_t maxLines = kMaxLines);
    void clear();

    // Each file by the path its include named ('\' read as '/', no leading "./"); the first by the listing's name or
    // its first page header.
    const std::vector<std::string>& files() const { return files_; }
    const std::vector<SourceLine>& lines() const { return lines_; }
    const std::vector<ListingCode>& codes() const { return codes_; }
    const std::vector<ListingRun>& runs() const { return runs_; }
    bool empty() const { return codes_.empty(); }
    size_t codeBytes() const;

    // Fewer known bytes than this never make a match: a lone RTS or NOP is everywhere.
    static constexpr unsigned kMinScore = 4;
    // At most this many places with the same first word (the same first two words for codes that know them; and this
    // many the listing puts at the address) are compared for one instruction, so a listing that repeats one word many
    // times (a table of dc.w 0) costs no more per row.
    static constexpr unsigned kMaxPlaces = 1024;

    // The instruction at `mem[0]`, whose address is `addr`: mem[-before .. after) are readable bytes of memory around it.
    // `rowLen`, when known, is the instruction's length as disassembled: a code shorter than it ends inside the
    // instruction, so it scores no bytes after its own and loses a tie to a code that covers the instruction.
    SourceHit match(const uint8_t* mem, size_t before, size_t after, uint32_t addr, size_t rowLen = 0) const;
    // A disassembly listing, top to bottom: every row is matched with the rows around it as its context (rows that do
    // not follow each other in memory, or have no bytes, split the context).  One hit per row.
    std::vector<SourceHit> matchRows(const std::vector<CodeRow>& rows) const;

    const SourceLine* lineOf(const SourceHit& h) const;
    // Indexes into lines(), in order: up to `span` lines of the same file before line `at`, `at`, and up to `span` after
    // (lines of other files in between, an include, are skipped).  Empty when `at` is past the end.
    std::vector<size_t> around(size_t at, size_t span) const;
    // "game.s:42" (the file's name without its folders, or with them where two files share that name), "" for no line.
    std::string where(const SourceHit& h) const;
    std::string where(const SourceLine& l) const;

private:
    void buildIndex();

    std::vector<std::string> files_;
    std::vector<std::string> shown_;   // per file, its name in where()
    std::vector<SourceLine> lines_;
    std::vector<ListingCode> codes_;
    std::vector<ListingRun> runs_;
    std::vector<std::pair<uint16_t, uint32_t>> index_;   // (first two bytes, code), sorted, unless index4_ holds it
    std::vector<std::pair<uint32_t, uint32_t>> index4_;  // (first four bytes, code), sorted: codes with all four known
    // Codes whose first two bytes are not both known: by their first known byte, (offset << 8 | byte, code) sorted,
    // and the offsets that occur.  `wild_`: codes with no known byte of their own (a dc.l of a label), which only what
    // is around them can place.
    std::vector<std::pair<uint32_t, uint32_t>> looseIndex_;
    std::vector<uint32_t> looseOffsets_;
    std::vector<uint32_t> wild_;
    std::vector<std::pair<uint32_t, uint32_t>> byLocation_;   // (location, code), sorted
    std::vector<std::vector<uint32_t>> byFile_;                // per file, its lines' indexes in lines_, in order
};

// The listing the session uses, shared by the CPU debugger and the command line.  Where it comes from, in order: a file
// chosen by hand (Symbols > Load listing..., or --listing), then a .lst or .prn with the content's name beside it.
// Nothing is read until ensure().  UI thread only.
class ListingStore {
public:
    // Reads a whole file; false when it is missing, not a regular file or implausibly large.  Empty: a plain binary read
    // with a 64 MiB cap (the Symbols window installs one that goes through the app's own file access).
    using Reader = std::function<bool(const std::string& path, std::vector<unsigned char>& out)>;
    Reader reader;

    // A changed path forgets a file picked by hand; a pinned one (--listing) only when its game is unloaded or another
    // game loads.  Nothing picked is read while no game is loaded ("").
    void setContent(const std::string& path);
    void setPicked(const std::string& path, bool pinned = false);   // pinned: for the game loaded now, or the next one
    void dropPicked();
    void invalidate() { stale_ = true; }        // the file may have changed (a rebuild): the next ensure() reads again
    bool ensure();                              // reads if stale; true when there is code to match
    bool stale() const { return stale_; }

    const SourceListing& listing() const { return listing_; }
    bool empty() const { return listing_.empty(); }
    const std::string& contentPath() const { return contentPath_; }
    const std::string& pickedPath() const { return pickedPath_; }
    const std::string& sourcePath() const { return sourcePath_; }   // where the current listing came from, "" for none
    const std::string& status() const { return status_; }
    bool statusIsError() const { return statusIsError_; }
    uint64_t generation() const { return generation_; }             // bumps on every read

private:
    ListingParse read(const std::string& path, bool& readable);
    void load();
    void setStatus(const std::string& m, bool err) {
        status_ = m;
        statusIsError_ = err;
    }

    std::string contentPath_, pickedPath_, sourcePath_;
    bool pinned_ = false;
    std::string pinnedFor_;   // the game a pinned pick belongs to, "" until one loads
    bool stale_ = true;
    SourceListing listing_;
    std::string status_;
    bool statusIsError_ = false;
    uint64_t generation_ = 0;
};

// The bytes of a hex string, spaces ignored ("4EB9 0080 2340"); false when it holds anything else or an odd digit.
bool parseCodeHex(const std::string& hex, std::vector<uint8_t>& out);

}  // namespace vj
