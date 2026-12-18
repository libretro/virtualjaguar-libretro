// Source lines from rmac listings (app/src/debug/source_listing.*, #1313): the listing's columns, includes, macro
// expansions and page headers (tests/fixtures/listing), then code found by its bytes after it was relocated and copied
// to GPU RAM, ambiguity, the disassembly rows, and the store.  No window, no core.
#include "source_listing.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace vj;

static int g_fail = 0, g_checks = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        g_checks++;                                                                \
        if (!(cond)) {                                                             \
            g_fail++;                                                              \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                          \
    } while (0)

using Bytes = std::vector<uint8_t>;

static std::string fixturePath(const char* name) { return std::string(VJ_LISTING_FIXTURES) + "/" + name; }

static std::string fixture(const char* name) {
    std::string out;
    if (FILE* f = std::fopen(fixturePath(name).c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        std::fclose(f);
    }
    if (out.empty()) std::fprintf(stderr, "FAIL missing fixture %s\n", name);
    CHECK(!out.empty());
    return out;
}

static ListingParse parse(SourceListing& l, const std::string& text, const std::string& name) {
    return l.parse(text.data(), text.size(), name);
}

// The code whose listing location is `loc`, or null.
static const ListingCode* codeAt(const SourceListing& l, uint32_t loc) {
    for (const ListingCode& c : l.codes())
        if (c.location == loc) return &c;
    return nullptr;
}

static std::string whereAt(const SourceListing& l, uint32_t loc) {
    const ListingCode* c = codeAt(l, loc);
    return c ? l.where(l.lines()[c->source]) : std::string("(none)");
}

// ---- the listing's columns -------------------------------------------------------------------------------------------

static void testParse() {
    SourceListing l;
    CHECK(parse(l, fixture("game.prn"), "/src/game.prn") == ListingParse::Ok);
    CHECK(l.files().size() == 2 && l.files()[0] == "game.s" && l.files()[1] == "jaguar.inc");
    // 39 lines of game.s, 4 of jaguar.inc, one macro expansion
    CHECK(l.lines().size() == 44);
    CHECK(l.runs().size() == 2);                       // ds.l leaves a hole between the 68000 code and the GPU code
    CHECK(l.runs()[0].location == 0x00 && l.runs()[0].bytes.size() == 0x3C);
    CHECK(l.runs()[1].location == 0x4C && l.runs()[1].bytes.size() == 0x20);
    CHECK(l.codeBytes() == 0x5C);

    CHECK(whereAt(l, 0x00) == "game.s:9");
    CHECK(whereAt(l, 0x10) == "game.s:12");
    CHECK(l.lines()[codeAt(l, 0x10)->source].text == ".copy:  move.l  (a0)+,(a1)+");   // tabs expanded
    // the relocated bytes are wildcards
    const ListingCode* jsr = codeAt(l, 0x16);
    CHECK(jsr && jsr->len == 6);
    if (jsr) {
        const ListingRun& r = l.runs()[jsr->run];
        CHECK(r.known[jsr->pos] && r.known[jsr->pos + 1] && !r.known[jsr->pos + 2] && !r.known[jsr->pos + 5]);
        CHECK(r.bytes[jsr->pos] == 0x4E && r.bytes[jsr->pos + 1] == 0xB9);
    }
    // a macro expansion is the line that invoked it
    const ListingCode* mac = codeAt(l, 0x1C);
    CHECK(mac && l.lines()[mac->source].expanded && l.lines()[mac->source].tag == '@' && l.where(l.lines()[mac->source]) == "game.s:15");
    CHECK(mac && l.lines()[mac->source].text == "        move.w  #$1234,BG");
    // ten bytes per row: the string's last four are on a row of their own
    const ListingCode* msg = codeAt(l, 0x2E);
    CHECK(msg && msg->len == 14 && whereAt(l, 0x2E) == "game.s:20");
    CHECK(!codeAt(l, 0x38));
    // after the page break, the header names game.s again
    CHECK(whereAt(l, 0x4C) == "game.s:25");
    CHECK(whereAt(l, 0x5A) == "game.s:30");
    CHECK(whereAt(l, 0x6A) == "game.s:38");
    // the include: lines 1-4 of jaguar.inc, then back to line 3 of game.s
    int incLines = 0;
    for (const SourceLine& s : l.lines())
        if (s.file == 1) incLines++;
    CHECK(incLines == 4);
    bool backAt3 = false, equ = false, end = false;
    for (const SourceLine& s : l.lines()) {
        if (s.file == 0 && s.line == 3 && s.text == "        .68000") backAt3 = true;
        if (s.file == 1 && s.line == 3 && s.text.find("BG") == 0) equ = true;
        if (s.file == 0 && s.line == 39 && s.text == "; the end") end = true;   // no number printed: the one after 38
    }
    CHECK(backAt3);
    CHECK(equ);
    CHECK(end);

    // An include whose last line is listed without a number (its number is the includer's next one), then a nop.
    const std::string quirk =
        "    1                                   \t.include \"a.inc\"\n"
        "    1                                   ; a1\n"
        "                                        ; a2\n"
        "    2  00000000  4E71                   \tnop\n"
        "    3  00000002  4E75                   \trts\n";
    SourceListing q;
    CHECK(parse(q, quirk, "/p/x.lst") == ListingParse::Ok && q.files().size() == 2);
    CHECK(q.lines().size() == 5 && q.where(q.lines()[2]) == "a.inc:2" && q.where(q.lines()[3]) == "x.s:2");
    CHECK(whereAt(q, 0x02) == "x.s:3");

    // -l*: the same lines without headers; the file is named after the listing
    SourceListing p;
    CHECK(parse(p, fixture("game-nopage.lst"), "C:\\work\\game-nopage.lst") == ListingParse::Ok);
    CHECK(p.lines().size() == l.lines().size() && p.codes().size() == l.codes().size() && p.codeBytes() == l.codeBytes());
    CHECK(p.files().size() == 2 && p.files()[0] == "game-nopage.s" && p.files()[1] == "jaguar.inc");
    CHECK(whereAt(p, 0x10) == "game-nopage.s:12" && whereAt(p, 0x4C) == "game-nopage.s:25");

    // CRLF line ends read the same, and so do CR CR LF ones (a CRLF file converted to CRLF again).  Built from the
    // fixture's LF form whatever line ends the checkout gave it.
    std::string lf, crlf, crcrlf;
    for (char c : fixture("game.prn"))
        if (c != '\r') lf += c;
    for (char c : lf) {
        if (c == '\n') crlf += '\r', crcrlf += "\r\r";
        crlf += c;
        crcrlf += c;
    }
    SourceListing w;
    CHECK(parse(w, crlf, "game.prn") == ListingParse::Ok && w.lines().size() == l.lines().size() && whereAt(w, 0x58) == "game.s:29");
    CHECK(codeAt(w, 0x10) && w.lines()[codeAt(w, 0x10)->source].text == ".copy:  move.l  (a0)+,(a1)+");
    SourceListing w2;
    CHECK(parse(w2, crcrlf, "game.prn") == ListingParse::Ok && w2.lines().size() == l.lines().size() && whereAt(w2, 0x58) == "game.s:29");
    CHECK(w2.codes().size() == l.codes().size() && w2.codeBytes() == l.codeBytes());
}

// ---- which file a line is in: includes and page headers, as rmac numbers and pages them -----------------------------

// A listing row at rmac's columns: number (0: none), location (-1: none), bytes as hex, tag, source.
static std::string row(unsigned num, long loc, const char* hex, char tag, const char* src) {
    std::string img(40, ' ');
    char b[24];
    if (num) {
        std::snprintf(b, sizeof b, "%5u", num);
        img.replace(0, 5, b);
    }
    if (loc >= 0) {
        std::snprintf(b, sizeof b, "%08lX", (unsigned long)(loc & 0xFFFFFFFF));
        img.replace(7, 8, b);
    }
    img.replace(17, std::strlen(hex), hex);
    img[38] = tag;
    return img + src + "\n";
}

// A page: form feed, blank line, the header naming `file`, the subtitle, a blank line.
static std::string page(const char* file, int n) {
    char b[200];
    std::snprintf(b, sizeof b, "%-40s%-20s Page %-4d    %s %s        RMAC 2.2.25 (Unix)", "", file, n, "7:42:10 pm",
                  "17-Dec-2026");
    return std::string(n > 1 ? "\f" : "") + "\n" + b + "\n\n\n";
}

static std::string whereLoc(const SourceListing& l, uint32_t loc) { return whereAt(l, loc); }

static void testIncludes() {
    // Codex: a page that starts at line 1 of an included file names that file before its first row.  The include
    // must still be entered from game.s, and game.s resumed after it.
    {
        std::string text = fixture("game.prn");
        std::string lf;
        for (char c : text)
            if (c != '\r') lf += c;
        const size_t at = lf.find("    1                                   ; two registers");
        CHECK(at != std::string::npos);
        lf.insert(at, page("jaguar.inc", 2));
        SourceListing l;
        CHECK(parse(l, lf, "game.prn") == ListingParse::Ok);
        CHECK(whereLoc(l, 0x00) == "game.s:9" && whereLoc(l, 0x4C) == "game.s:25");
        int incLines = 0;
        for (const SourceLine& s : l.lines())
            if (s.file < l.files().size() && l.files()[s.file] == "jaguar.inc") incLines++;
        CHECK(incLines == 4);
    }
    // ...and a page that starts at the include line itself names the included file too (rmac has read its line 1
    // when it lists the include line): the include line is still game.s's.
    {
        std::string lf;
        for (char c : fixture("game.prn"))
            if (c != '\r') lf += c;
        const size_t at = lf.find("    2                                   \t.include");
        CHECK(at != std::string::npos);
        lf.insert(at, page("jaguar.inc", 2));
        SourceListing l;
        CHECK(parse(l, lf, "game.prn") == ListingParse::Ok);
        CHECK(whereLoc(l, 0x00) == "game.s:9");
        bool incLine = false;
        for (const SourceLine& s : l.lines())
            if (s.text.find(".include") != std::string::npos) incLine = l.where(s) == "game.s:2";
        CHECK(incLine);
    }
    // Qodo: an include on line 2 of a file of 2 lines.  Its last line is numbered (the includer's next line is 3), and
    // the includer's 3 is what the included file's next line would be.  The next page's header names x.s: the lines
    // from 3 on were x.s's.
    {
        const std::string text = page("x.s", 1) +
                                 row(1, -1, "", ' ', "; x") +
                                 row(2, -1, "", ' ', "\t.include\t\"two.inc\"") +
                                 row(1, -1, "", ' ', "; two 1") +
                                 row(2, -1, "", ' ', "; two 2") +
                                 row(3, 0x00, "4E71", ' ', "\tnop") +
                                 row(4, 0x02, "4E75", ' ', "\trts") +
                                 page("x.s", 2) +
                                 row(5, 0x04, "4E71", ' ', "\tnop") +
                                 row(6, 0x06, "4E75", ' ', "\trts") +
                                 row(0, -1, "", ' ', "; the end");
        SourceListing l;
        CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.files().size() == 2);
        CHECK(whereLoc(l, 0x00) == "x.s:3" && whereLoc(l, 0x02) == "x.s:4" && whereLoc(l, 0x04) == "x.s:5");
        CHECK(whereLoc(l, 0x06) == "x.s:6" && l.where(l.lines().back()) == "x.s:7");
        CHECK(l.where(l.lines()[3]) == "two.inc:2");
        // ...but a longer included file goes through the same numbers and then drops back: those lines stay its own
        // (here a header settles it first).
        const std::string longer = page("x.s", 1) +
                                   row(1, -1, "", ' ', "; x") +
                                   row(2, -1, "", ' ', "\t.include\t\"four.inc\"") +
                                   row(1, -1, "", ' ', "; four 1") +
                                   row(2, -1, "", ' ', "; four 2") +
                                   page("four.inc", 2) +   // names the file of four 4, the line after the first row
                                   row(3, 0x00, "4E71", ' ', "\tnop") +
                                   row(4, 0x02, "4E75", ' ', "\trts") +
                                   row(3, 0x04, "4E71", ' ', "\tnop") +
                                   row(0, 0x06, "4E75", ' ', "\trts");
        SourceListing m;
        CHECK(parse(m, longer, "x.prn") == ListingParse::Ok);
        CHECK(whereLoc(m, 0x00) == "four.inc:3" && whereLoc(m, 0x02) == "four.inc:4" && whereLoc(m, 0x04) == "x.s:3");
        CHECK(whereLoc(m, 0x06) == "x.s:4");
        // ...and so do they when the include is the includer's last line (nothing ever drops back)
        const std::string lastInclude = row(1, -1, "", ' ', "; x") +
                                        row(2, -1, "", ' ', "\t.include\t\"four.inc\"") +
                                        row(1, -1, "", ' ', "; four 1") +
                                        row(2, -1, "", ' ', "; four 2") +
                                        row(3, 0x00, "4E71", ' ', "\tnop") +
                                        row(0, 0x02, "4E75", ' ', "\trts");
        SourceListing e;
        CHECK(parse(e, lastInclude, "x.lst") == ListingParse::Ok);
        CHECK(whereLoc(e, 0x00) == "four.inc:3" && whereLoc(e, 0x02) == "four.inc:4");
    }
    // An include on line 1: rmac lists it without a number (it has read the included line 1 by then), and the first
    // page's header names the included file.  The listing's own name names the includer; an include on the first
    // line of an included file is listed the same way.
    {
        const std::string text = page("jaguar.inc", 1) +
                                 row(0, -1, "", ' ', "\t.include\t\"jaguar.inc\"") +
                                 row(0, -1, "", ' ', "\t.include\t\"regs.inc\"") +
                                 row(1, -1, "", ' ', "; regs") +
                                 row(2, -1, "", ' ', "; regs end") +
                                 row(2, -1, "", ' ', "; jaguar 2") +
                                 row(0, -1, "", ' ', "; jaguar end") +
                                 row(2, 0x00, "4E71", ' ', "\tnop") +
                                 row(0, 0x02, "4E75", ' ', "\trts");
        SourceListing l;
        CHECK(parse(l, text, "/p/main.prn") == ListingParse::Ok && l.lines().size() == 8);
        static const char* const want[8] = {"main.s:1",    "jaguar.inc:1", "regs.inc:1",   "regs.inc:2",
                                            "jaguar.inc:2", "jaguar.inc:3", "main.s:2",     "main.s:3"};
        for (size_t i = 0; i < 8 && i < l.lines().size(); i++) CHECK(l.where(l.lines()[i]) == want[i]);
    }
    // Qodo: a quoted include name with spaces is one name, through the include and the page header that names it
    // (the header's name from column 40, or a known file its last words end with when the title runs past its column).
    {
        const std::string text = page("x.s", 1) +
                                 row(1, -1, "", ' ', "; x") +
                                 row(2, -1, "", ' ', "\t.include\t\"my regs.inc\"\t; with a space") +
                                 row(1, -1, "", ' ', "; regs 1") +
                                 row(2, 0x00, "4E71", ' ', "\tnop") +
                                 page("my regs.inc", 2) +
                                 row(3, 0x02, "4E71", ' ', "\tnop") +
                                 row(4, 0x04, "4E71", ' ', "\tnop") +
                                 row(3, 0x06, "4E75", ' ', "\trts") +
                                 row(0, -1, "", ' ', "; the end");
        SourceListing l;
        CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.files().size() == 2);
        CHECK(l.files().size() == 2 && l.files()[1] == "my regs.inc");
        CHECK(whereLoc(l, 0x00) == "my regs.inc:2" && whereLoc(l, 0x02) == "my regs.inc:3");
        CHECK(whereLoc(l, 0x04) == "my regs.inc:4" && whereLoc(l, 0x06) == "x.s:3");
        // a title wider than its 40 columns: the header's last word alone ("regs.inc") is not the file
        std::string longTitle = text;
        const std::string want = page("my regs.inc", 2);
        char b[200];
        std::snprintf(b, sizeof b, "\f\n%s my regs.inc Page 2       7:42:10 pm 17-Dec-2026        RMAC 2.2.25 (Unix)\n\n\n",
                      "A title that is longer than forty columns of the header");
        longTitle.replace(longTitle.find(want), want.size(), b);
        SourceListing t;
        CHECK(parse(t, longTitle, "x.prn") == ListingParse::Ok && t.files().size() == 2);
        CHECK(whereLoc(t, 0x02) == "my regs.inc:3" && whereLoc(t, 0x06) == "x.s:3");
        // the operand forms: single quotes, a ';' inside the quotes, a label first, no quotes, no closing quote
        const char* const forms[5][2] = {{"\t.include\t'a b.inc'", "a b.inc"},
                                         {"\tinclude \"c;d.inc\" ; comment", "c;d.inc"},
                                         {"lbl:\t.include\t\"e f.inc\"", "e f.inc"},
                                         {"\t.INCLUDE\tplain.inc ; comment", "plain.inc"},
                                         {"\t.include \"open name.inc  ; comment", "open name.inc"}};
        for (const auto& f : forms) {
            const std::string one = row(1, -1, "", ' ', "; x") + row(2, -1, "", ' ', f[0]) + row(1, -1, "", ' ', "; in 1") +
                                    row(2, 0x00, "4E71", ' ', "\tnop") + row(3, 0x02, "4E75", ' ', "\trts");
            SourceListing o;
            CHECK(parse(o, one, "x.lst") == ListingParse::Ok && o.files().size() == 2 && whereLoc(o, 0x00) == std::string(f[1]) + ":2");
        }
    }
    // rmac -lNAME: the first header names the source, whatever the listing is called
    {
        const std::string text = page("game.s", 1) + row(1, -1, "", ' ', "; one") + row(2, 0x00, "4E71", ' ', "\tnop") +
                                 row(3, 0x02, "4E75", ' ', "\trts") + row(0, -1, "", ' ', "; end");
        SourceListing l;
        CHECK(parse(l, text, "out.lst") == ListingParse::Ok && l.files().size() == 1 && l.files()[0] == "game.s");
        CHECK(whereLoc(l, 0x00) == "game.s:2");
    }
}

// A page as rmac writes it with a title: "%-40s%-20s Page", so a title past 40 columns runs into the file's name.
static std::string titledPage(const char* title, const char* file, int n) {
    char b[400];
    std::snprintf(b, sizeof b, "%-40s%-20s Page %-4d    %s %s        RMAC 2.2.25 (Unix)", title, file, n, "7:42:10 pm",
                  "17-Dec-2026");
    return std::string(n > 1 ? "\f" : "") + "\n" + b + "\n\n\n";
}

// Qodo: a title wider than its 40 columns.  rmac prints the file right after it with no space, so the header's last
// word is a guess (a piece of a name with spaces, or the title's last word and the name run together): it names a file
// only when it ends with one already known, and never renames the first file to a piece of its name.
static void testHeaderTitles() {
    const char* const title = "Long title wider than forty columns of header";   // 45 columns, no trailing space
    const std::string body = row(1, -1, "", ' ', "; one") + row(2, 0x00, "4E71", ' ', "\tnop") +
                             row(3, 0x02, "4E75", ' ', "\trts") + row(0, -1, "", ' ', "; end");
    {
        // the first header, a source name with spaces, nothing else naming it: the listing's own name stays
        SourceListing l;
        CHECK(parse(l, titledPage(title, "my game.s", 1) + body, "x.prn") == ListingParse::Ok);
        CHECK(l.files().size() == 1 && l.files()[0] == "x.s" && whereLoc(l, 0x00) == "x.s:2");
        // the listing named after the source: the header ends with that name, run into the title or not
        SourceListing m;
        CHECK(parse(m, titledPage(title, "my game.s", 1) + body, "/w/my game.prn") == ListingParse::Ok);
        CHECK(m.files().size() == 1 && m.files()[0] == "my game.s" && whereLoc(m, 0x00) == "my game.s:2");
        // a title that fits: the name from column 40, whole, also when it is wider than its 20 columns
        SourceListing f;
        CHECK(parse(f, titledPage("Short title", "a long source name with spaces.s", 1) + body, "x.prn") == ListingParse::Ok);
        CHECK(f.files().size() == 1 && f.files()[0] == "a long source name with spaces.s");
        // Qodo: a title of exactly 40 columns leaves no space before the file, but " Page " at column 60 says the
        // title and the file both fit their columns: the file is all of column 40 on, spaces and all
        const char* const forty = "Exactly forty columns of title text here";
        CHECK(std::strlen(forty) == 40);
        SourceListing e;
        CHECK(parse(e, titledPage(forty, "my game.s", 1) + body, "x.prn") == ListingParse::Ok);
        CHECK(e.files().size() == 1 && e.files()[0] == "my game.s" && whereLoc(e, 0x00) == "my game.s:2");
        SourceListing g;
        CHECK(parse(g, titledPage("Short title", "my game.s", 1) + body, "x.prn") == ListingParse::Ok);
        CHECK(g.files().size() == 1 && g.files()[0] == "my game.s" && whereLoc(g, 0x00) == "my game.s:2");
    }
    {
        // a page that starts in an included file, its name run into the title: the known name it ends with
        const std::string text = titledPage(title, "x.s", 1) +
                                 row(1, -1, "", ' ', "; x") +
                                 row(2, -1, "", ' ', "\t.include\t\"my regs.inc\"") +
                                 row(1, -1, "", ' ', "; regs 1") +
                                 row(2, 0x00, "4E71", ' ', "\tnop") +
                                 titledPage(title, "my regs.inc", 2) +
                                 row(3, 0x02, "4E71", ' ', "\tnop") +
                                 row(4, 0x04, "4E71", ' ', "\tnop") +
                                 titledPage(title, "x.s", 3) +
                                 row(3, 0x06, "4E75", ' ', "\trts") +
                                 row(4, 0x08, "4E75", ' ', "\trts") +
                                 row(0, -1, "", ' ', "; the end");
        SourceListing l;
        CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.files().size() == 2);
        CHECK(l.files()[0] == "x.s" && l.files()[1] == "my regs.inc");
        CHECK(whereLoc(l, 0x00) == "my regs.inc:2" && whereLoc(l, 0x04) == "my regs.inc:4");
        CHECK(whereLoc(l, 0x06) == "x.s:3" && whereLoc(l, 0x08) == "x.s:4");
    }
}

// Qodo: a listing with many distinct includes.  Each name is looked up by its name, not against every name before it;
// the first file renamed by its header stays found under its new name.
static void testManyIncludes() {
    const unsigned n = 20000;
    std::string text = page("main.s", 1) + row(1, -1, "", ' ', "; main");
    char inc[64];
    for (unsigned i = 0; i < n; i++) {
        std::snprintf(inc, sizeof inc, "\tinclude\t\"part %u.inc\"", i);
        text += row(i + 2, -1, "", ' ', inc);
        text += row(1, (long)i * 2, "4E71", ' ', "\tnop");
    }
    text += row(n + 2, (long)n * 2, "4E75", ' ', "\trts");
    text += page("main.s", 2);
    text += row(n + 3, (long)n * 2 + 2, "4E75", ' ', "\trts");
    text += row(0, -1, "", ' ', "; end");
    SourceListing l;
    CHECK(parse(l, text, "out.lst") == ListingParse::Ok && l.files().size() == n + 1 && l.files()[0] == "main.s");
    CHECK(whereLoc(l, 0x00) == "part 0.inc:1" && whereLoc(l, (n - 1) * 2) == "part 19999.inc:1");
    CHECK(whereLoc(l, n * 2) == "main.s:20002" && whereLoc(l, n * 2 + 2) == "main.s:20003");
}

// Qodo: a page header that names no known file looks through the include stack, so includes nested ever deeper and
// then page after page of new names cost depth x headers on a synchronous load.  Nesting deeper than
// SourceListing::kMaxIncludeDepth is refused (nothing kept); shallower nesting still loads.
static std::string deepListing(unsigned depth, unsigned headers) {
    std::string text = row(1, -1, "", ' ', "\tinclude\t\"d0.inc\"");
    char b[64];
    for (unsigned i = 1; i <= depth; i++) {
        std::snprintf(b, sizeof b, "\tinclude\t\"d%u.inc\"", i);
        text += row(1, -1, "", ' ', b);
    }
    for (unsigned i = 0; i < headers; i++) {
        std::snprintf(b, sizeof b, "h%u.s", i);
        text += page(b, (int)i + 2) + row(1, (long)i * 2, "4E71", ' ', "\tnop");
    }
    return text;
}

static void testDeepIncludes() {
    SourceListing l;
    CHECK(parse(l, deepListing(4000, 4000), "out.lst") == ListingParse::TooDeep && l.empty() && l.lines().empty() &&
          l.files().empty());
    CHECK(parse(l, deepListing(SourceListing::kMaxIncludeDepth - 1, 50), "out.lst") == ListingParse::Ok &&
          l.codes().size() == 50);
}

// Qodo: the context panel (cpu_ui.cpp) shows the lines of the same file around a line.  around() finds them through a
// per-file index, so a long include in between costs nothing per frame, and the lines past it are still found.
static void testAround() {
    std::string text = page("a.s", 1) + row(1, 0, "4E71", ' ', "\tnop") + row(2, -1, "", ' ', "\tinclude\t\"big.inc\"");
    for (unsigned i = 0; i < 50000; i++) text += row(i + 1, -1, "", ' ', "; big");
    text += row(3, 2, "4E71", ' ', "\tnop") + row(4, 4, "4E75", ' ', "\trts");
    SourceListing l;
    CHECK(parse(l, text, "a.lst") == ListingParse::Ok);
    const ListingCode* c0 = codeAt(l, 0);
    const ListingCode* c2 = codeAt(l, 2);
    const ListingCode* c4 = codeAt(l, 4);
    CHECK(c0 && c2 && c4 && whereAt(l, 2) == "a.s:3" && whereAt(l, 4) == "a.s:4");
    if (!c0 || !c2 || !c4) return;
    const size_t inc = c0->source + 1;
    CHECK(l.where(l.lines()[inc]) == "a.s:2");
    CHECK((l.around(c0->source, 3) == std::vector<size_t>{c0->source, inc, c2->source, c4->source}));
    CHECK((l.around(c2->source, 1) == std::vector<size_t>{inc, c2->source, c4->source}));
    CHECK((l.around(inc + 1, 1) == std::vector<size_t>{inc + 1, inc + 2}));   // the first line of big.inc
    CHECK(l.around(l.lines().size(), 3).empty());
}

// Every line in the file of the code at `loc` has `mark` in its text: the context panel (cpu_ui.cpp) shows the lines
// around a code that are in the same file, so no line of another file may share its index.
static bool sameFileLinesHave(const SourceListing& l, uint32_t loc, const char* mark) {
    const ListingCode* c = codeAt(l, loc);
    if (!c) return false;
    const uint32_t file = l.lines()[c->source].file;
    for (const SourceLine& s : l.lines())
        if (s.file == file && s.text.find(mark) == std::string::npos) return false;
    return true;
}

// Qodo: includes in different folders with the same name are different files.  A page header that names one by its
// path, or by its bare name while it is the file being listed, settles on it; a bare name that fits both while
// neither is open names nothing.
static void testSameNamedIncludes() {
    {
        const std::string text = page("x.s", 1) +
                                 row(1, -1, "", ' ', "; x") +
                                 row(2, -1, "", ' ', "\t.include\t\"one/common.inc\"\t; x") +
                                 row(1, -1, "", ' ', "; one 1") +
                                 row(2, 0x00, "4E71", ' ', "\tnop\t; one") +
                                 page("/src/one/common.inc", 2) +
                                 row(3, 0x02, "4E71", ' ', "\tnop\t; one") +
                                 row(4, 0x04, "4E75", ' ', "\trts\t; one") +
                                 row(3, -1, "", ' ', "\t.include\t\"./two/common.inc\"\t; x") +
                                 row(1, -1, "", ' ', "; two 1") +
                                 row(2, 0x06, "4E71", ' ', "\tnop\t; two") +
                                 page("common.inc", 3) +
                                 row(3, 0x08, "4E71", ' ', "\tnop\t; two") +
                                 row(4, 0x0A, "4E75", ' ', "\trts\t; two") +
                                 row(4, 0x0C, "4E71", ' ', "\tnop\t; x") +
                                 page("common.inc", 4) +
                                 row(5, 0x0E, "4E71", ' ', "\tnop\t; x") +
                                 row(6, 0x10, "4E75", ' ', "\trts\t; x") +
                                 row(0, -1, "", ' ', "; x end");
        SourceListing l;
        CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.files().size() == 3);
        CHECK(l.files().size() == 3 && l.files()[1] == "one/common.inc" && l.files()[2] == "two/common.inc");
        CHECK(whereLoc(l, 0x00) == "one/common.inc:2" && whereLoc(l, 0x04) == "one/common.inc:4");
        CHECK(whereLoc(l, 0x06) == "two/common.inc:2" && whereLoc(l, 0x0A) == "two/common.inc:4");
        CHECK(whereLoc(l, 0x0C) == "x.s:4" && whereLoc(l, 0x10) == "x.s:6");
        CHECK(sameFileLinesHave(l, 0x04, "one") && sameFileLinesHave(l, 0x0A, "two"));
        CHECK(sameFileLinesHave(l, 0x10, "x"));
    }
    // a bare name that fits one known file names it, wherever it was included from
    {
        const std::string text = page("x.s", 1) +
                                 row(1, -1, "", ' ', "; x") +
                                 row(2, -1, "", ' ', "\t.include\t\"inc\\regs.inc\"") +
                                 row(1, -1, "", ' ', "; regs 1") +
                                 row(2, 0x00, "4E71", ' ', "\tnop\t; regs") +
                                 page("regs.inc", 2) +
                                 row(3, 0x02, "4E71", ' ', "\tnop\t; regs") +
                                 row(4, 0x04, "4E75", ' ', "\trts\t; regs") +
                                 row(3, 0x06, "4E75", ' ', "\trts\t; x") +
                                 row(0, -1, "", ' ', "; x end");
        SourceListing l;
        CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.files().size() == 2);
        CHECK(l.files().size() == 2 && l.files()[1] == "inc/regs.inc");
        CHECK(whereLoc(l, 0x00) == "regs.inc:2" && whereLoc(l, 0x04) == "regs.inc:4" && whereLoc(l, 0x06) == "x.s:3");
        CHECK(sameFileLinesHave(l, 0x04, "regs"));
    }
}

static void testNotListings() {
    SourceListing l;
    CHECK(parse(l, "", "x.lst") == ListingParse::NotListing);
    CHECK(parse(l, "hello world\nthis is not a listing\n", "x.lst") == ListingParse::NotListing && l.empty());
    std::string bin("\x01\x50\x00\x03\x00\x00\x00\x00\xFF\xFE", 10);
    CHECK(parse(l, bin, "x.cof") == ListingParse::NotListing);
    // a source file is not a listing
    CHECK(parse(l, fixture("game.s"), "game.s") == ListingParse::NotListing);
    // the listing's columns, but nothing emitted
    const std::string onlyEqu =
        "    1           =00F02110               G_PC\tequ\t$F02110\n"
        "    2                                   ; nothing else\n";
    CHECK(parse(l, onlyEqu, "regs.lst") == ListingParse::NoCode && l.empty() && l.lines().size() == 2);
    // bytes with no location, or a broken byte pair, do not fit
    CHECK(parse(l, "    1            4E75                   rts\n", "x.lst") == ListingParse::NotListing);
    CHECK(parse(l, "    1  00000000  4E7                    rts\n", "x.lst") == ListingParse::NotListing);
}

// Qodo: a source line that mentions a page of RMAC is no page header: it stays a line, and the row after it is not
// skipped as a subtitle.  Only the header's own shape (" Page N" from column 60, ending "RMAC x.y.z (platform)") is one.
static void testHeaderLookalikes() {
    const std::string text = row(1, 0x00, "4E71", ' ', "\tnop") +
                             row(0, -1, "", '@', "\t; Page 2 of the RMAC manual") +
                             row(2, 0x02, "4E71", ' ', "\tnop") +
                             row(0, -1, "", '@', "\t; the header of each listing page reads Page 3 then RMAC 2") +
                             row(3, 0x04, "4E75", ' ', "\trts") +
                             row(0, -1, "", '@', "\t; a header ends Page 4    RMAC 2.2.25 (Unix)") +
                             row(4, 0x06, "4E75", ' ', "\trts");
    SourceListing l;
    CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.lines().size() == 7 && l.codes().size() == 4);
    CHECK(whereLoc(l, 0x02) == "x.s:2" && whereLoc(l, 0x04) == "x.s:3" && whereLoc(l, 0x06) == "x.s:4");
    CHECK(l.lines().size() == 7 && l.lines()[1].text == "        ; Page 2 of the RMAC manual" && l.lines()[1].expanded);
    // the real header still is one, page after page
    SourceListing p;
    CHECK(parse(p, page("game.s", 1) + text + page("game.s", 2) + row(5, 0x08, "4E71", ' ', "\tnop"), "out.lst") ==
          ListingParse::Ok);
    CHECK(p.lines().size() == 8 && p.files().size() == 1 && p.files()[0] == "game.s" && whereLoc(p, 0x08) == "game.s:5");
}

// Qodo: an unnumbered comment row with " Page N" past column 60 and the assembler's name after it is still no header:
// only the whole header (page number, time, date, then "RMAC x.y.z (platform)") is one, so the comment stays a line
// and the code row after it is not skipped as a subtitle.
static void testHeaderLookalikesWide() {
    const std::string text = row(1, 0x00, "4E71", ' ', "\tnop") +
                             row(0, -1, "", '@', "\t; see the listing header, it reads Page 3 of the Macro Assembler") +
                             row(2, 0x02, "4E71", ' ', "\tnop") +
                             row(0, -1, "", '@', "\t; every listing page header is Page 4    RMAC 2.2.25 (Unix)") +
                             row(3, 0x04, "4E75", ' ', "\trts");
    SourceListing l;
    CHECK(parse(l, text, "x.prn") == ListingParse::Ok && l.lines().size() == 5 && l.codes().size() == 3);
    CHECK(whereLoc(l, 0x02) == "x.s:2" && whereLoc(l, 0x04) == "x.s:3");
    // a real header (titled or not) still is one
    SourceListing p;
    CHECK(parse(p, page("game.s", 1) + text + page("game.s", 2) + row(4, 0x06, "4E71", ' ', "\tnop"), "out.lst") ==
          ListingParse::Ok);
    CHECK(p.lines().size() == 6 && p.files().size() == 1 && whereLoc(p, 0x06) == "game.s:4");
}

// Qodo: every row whose location does not follow the last costs a line, a code and a run of its own, so a listing of
// tiny rows is capped: past the cap it is refused whole, not kept in part.
static void testLineCap() {
    std::string text;
    for (unsigned i = 0; i < 101; i++) text += row(i + 1, (long)i * 4, "4E71", ' ', "");
    SourceListing l;
    CHECK(l.parse(text.data(), text.size(), "x.lst", 100) == ListingParse::TooLarge && l.empty() && l.lines().empty() &&
          l.runs().empty() && l.files().empty());
    const size_t oneRow = text.size() / 101;
    CHECK(l.parse(text.data(), text.size() - oneRow, "x.lst", 100) == ListingParse::Ok && l.lines().size() == 100 &&
          l.runs().size() == 100);
    // a row's further bytes add to its line, not a line of their own
    const std::string cont =
        row(1, 0x00, "4E714E714E714E714E71", ' ', "\tdcb.w\t10,$4E71") + row(0, 0x0A, "4E714E714E714E714E71", ' ', "");
    CHECK(l.parse(cont.data(), cont.size(), "x.lst", 1) == ListingParse::Ok && l.lines().size() == 1 && l.codeBytes() == 20);
    CHECK(SourceListing::kMaxLines == (1u << 20));
}

// ---- code found by its bytes -----------------------------------------------------------------------------------------

struct Machine {
    Bytes text;   // the 68000 code as linked at $802000 (fixups filled in)
    Bytes gpu;    // GPU RAM at $F03000 after the copy, with what was there before in front
    static constexpr uint32_t kText = 0x802000, kGpu = 0xF03000;
    static constexpr size_t kGpuPad = 16;
};

static Machine machine(const SourceListing& l) {
    Machine m;
    m.text = l.runs()[0].bytes;
    m.text.resize(0x3C + 16, 0);   // ds.l 4
    const Bytes& g = l.runs()[1].bytes;
    m.text.insert(m.text.end(), g.begin(), g.end());
    auto put32 = [&m](size_t at, uint32_t v) {
        for (int i = 0; i < 4; i++) m.text[at + i] = (uint8_t)(v >> (24 - 8 * i));
    };
    put32(0x02, Machine::kText + 0x4C);   // move.l #gpu_code,a0
    put32(0x18, Machine::kText + 0x28);   // jsr init
    m.gpu.assign(Machine::kGpuPad, 0);
    m.gpu.insert(m.gpu.end(), g.begin(), g.end());
    return m;
}

static SourceHit at(const SourceListing& l, const Bytes& mem, size_t off, uint32_t addr) {
    return l.match(mem.data() + off, off, mem.size() - off, addr);
}

static void testMatch() {
    SourceListing l;
    CHECK(parse(l, fixture("game.prn"), "game.prn") == ListingParse::Ok);
    const Machine m = machine(l);

    // the 68000 code where it was linked: the listing says 0, memory says $802000
    SourceHit h = at(l, m.text, 0x10, Machine::kText + 0x10);
    CHECK(h.found() && l.where(h) == "game.s:12" && h.candidates == 1);
    h = at(l, m.text, 0x00, Machine::kText);
    CHECK(h.found() && l.where(h) == "game.s:9");                // its own bytes differ from the listing's xx
    h = at(l, m.text, 0x16, Machine::kText + 0x16);
    CHECK(h.found() && l.where(h) == "game.s:14");               // jsr init
    h = at(l, m.text, 0x1C, Machine::kText + 0x1C);
    CHECK(h.found() && l.lineOf(h)->expanded && l.where(h) == "game.s:15");
    h = at(l, m.text, 0x2C, Machine::kText + 0x2C);
    CHECK(h.found() && l.where(h) == "game.s:19");               // a lone rts, placed by what is around it

    // the GPU code copied to GPU RAM: no address agrees, the bytes do
    for (uint32_t k = 0; k < 6; k++) {
        static const uint32_t offs[6] = {0, 6, 8, 10, 12, 14};
        static const char* const want[6] = {"game.s:25", "game.s:26", "game.s:27", "game.s:28", "game.s:29", "game.s:30"};
        h = at(l, m.gpu, Machine::kGpuPad + offs[k], Machine::kGpu + offs[k]);
        CHECK(h.found() && l.where(h) == want[k]);
    }
    // ...and in the cartridge copy it came from (the same lines)
    h = at(l, m.text, 0x4C, Machine::kText + 0x4C);
    CHECK(h.found() && l.where(h) == "game.s:25");

    // the same code twice: with only its own bytes to go on, both fit
    const Bytes dup(m.text.begin() + 0x5C, m.text.begin() + 0x64);
    h = l.match(dup.data(), 0, dup.size(), 0x80205C);
    CHECK(!h.found() && h.candidates == 2 && h.score == 8);
    // ...the listing's own address settles it (an absolute build)
    h = l.match(dup.data(), 0, dup.size(), 0x64);
    CHECK(h.found() && l.where(h) == "game.s:36");
    // ...and so does what is around it
    h = at(l, m.text, 0x5C, Machine::kText + 0x5C);
    CHECK(h.found() && l.where(h) == "game.s:33");
    h = at(l, m.text, 0x64, Machine::kText + 0x64);
    CHECK(h.found() && l.where(h) == "game.s:36");

    // too little to go on: a lone RTS or NOP matches nothing
    const Bytes rts = {0x4E, 0x75};
    h = l.match(rts.data(), 0, rts.size(), 0x2C);
    CHECK(!h.found() && h.candidates == 0);
    // code that differs from the listing (patched, or another build) is not claimed
    Bytes patched = m.text;
    patched[0x13] ^= 0xFF;   // dbra's displacement
    h = at(l, patched, 0x12, Machine::kText + 0x12);
    CHECK(!h.found());
    h = at(l, patched, 0x10, Machine::kText + 0x10);
    CHECK(h.found() && l.where(h) == "game.s:12");   // the line before still matches (its context stops at the patch)
    // not an instruction start in the listing (the middle of lea)
    h = at(l, m.text, 0x08, Machine::kText + 0x08);
    CHECK(!h.found());
    // nothing readable
    CHECK(!l.match(nullptr, 0, 0, 0).found());
    CHECK(!l.match(m.text.data(), 0, 0, 0).found());
    // an instruction the window cuts short is not matched against the whole line
    h = l.match(m.text.data() + 0x06, 0, 4, Machine::kText + 6);
    CHECK(!h.found());
}

static void testRows() {
    SourceListing l;
    CHECK(parse(l, fixture("game.prn"), "game.prn") == ListingParse::Ok);
    // the CPU debugger's GPU tab at $F03000: the disassembler's bytes, words apart
    std::vector<CodeRow> rows = {
        {0xF03000, "9801 0058 00F0"}, {0xF03006, "8C02"}, {0xF03008, "0822"}, {0xF0300A, "BC22"},
        {0xF0300C, "D7A0"},           {0xF0300E, "E400"}, {0xF03010, "0000"}, {0xF03012, ""},
        {0xF03020, "4E75"},
    };
    std::vector<SourceHit> hits = l.matchRows(rows);
    CHECK(hits.size() == rows.size());
    static const char* const want[6] = {"game.s:25", "game.s:26", "game.s:27", "game.s:28", "game.s:29", "game.s:30"};
    for (size_t i = 0; i < 6; i++) CHECK(hits[i].found() && l.where(hits[i]) == want[i]);
    CHECK(!hits[6].found() && !hits[7].found() && !hits[8].found());   // past the code, no bytes, a lone rts elsewhere
    // a row that does not follow the one above starts new context: dup2's rts alone is ambiguous with dup1's
    rows = {{0x802060, "5242"}, {0x802062, "4E75"}, {0x900000, "343C 5555"}, {0x900004, "5242"}, {0x900006, "4E75"}};
    hits = l.matchRows(rows);
    CHECK(!hits[0].found() && hits[0].candidates == 2);   // 5242 4E75 fits both blocks
    CHECK(!hits[2].found() && hits[2].candidates == 2);
    // bad hex is no bytes
    rows = {{0x802010, "22D8"}, {0x802012, "51C8 FFFG"}};
    hits = l.matchRows(rows);
    CHECK(!hits[1].found());
    // an empty listing answers nothing
    SourceListing none;
    CHECK(none.matchRows(rows).size() == 2 && !none.matchRows(rows)[0].found());

    Bytes b;
    CHECK(parseCodeHex("4EB9 0080 2340", b) && b.size() == 6 && b[0] == 0x4E && b[5] == 0x40);
    CHECK(!parseCodeHex("4EB", b) && !parseCodeHex("4G", b));
    CHECK(parseCodeHex("", b) && b.empty());
}

// Qodo: limits on what an untrusted listing can cost.  A source field of tabs is cut where rmac's own line image
// ends; lines whose first word holds a relocation are looked up by their first known byte, not scanned for every row.
static void testLimits() {
    SourceListing l;
    std::string text = row(1, 0, "4E71", ' ', "\tnop") + row(2, 2, "4E75", ' ', "") ;
    text.insert(text.size() - 1, std::string(1000000, '\t'));   // line 2's source: a million tabs
    CHECK(parse(l, text, "t.lst") == ListingParse::Ok && l.lines().size() == 2);
    CHECK(l.lines()[1].text.size() <= 1024);

    // Qodo: an include operand of two million "./" pairs is normalized in one pass, not one pair at a time (which moved
    // the rest of the name each time: quadratic, over a minute on this line)
    {
        std::string inc = "\t.include\t";
        for (int i = 0; i < 2000000; i++) inc += "./";
        inc += "deep.inc";
        const std::string t = row(1, -1, "", ' ', "; x") + row(2, -1, "", ' ', inc.c_str()) +
                              row(1, 0x00, "4E71", ' ', "\tnop") + row(3, 0x02, "4E75", ' ', "\trts");
        SourceListing d;
        CHECK(parse(d, t, "d.lst") == ListingParse::Ok && d.files().size() == 2 && d.files()[1] == "deep.inc");
        CHECK(whereLoc(d, 0x00) == "deep.inc:1" && whereLoc(d, 0x02) == "d.s:3");
    }

    // 20000 dc.b lines (one byte each, so no first word to index), then the code and a jump table of relocated longs
    std::string big;
    unsigned n = 1;
    uint32_t loc = 0;
    char hex[8];
    for (int i = 0; i < 20000; i++, loc++) {
        std::snprintf(hex, sizeof hex, "%02X", (unsigned)(i * 7) & 0xFF);
        big += row(n++, loc, hex, ' ', "\tdc.b\t1");
    }
    loc = (loc + 1) & ~1u;
    const uint32_t code = loc;
    big += row(n++, loc, "343C5555", ' ', "\tmove.w\t#$5555,d2"), loc += 4;
    big += row(n++, loc, "5242", ' ', "\taddq.w\t#1,d2"), loc += 2;
    big += row(n++, loc, "4E75", ' ', "\trts"), loc += 2;
    const uint32_t table = loc;
    for (int i = 0; i < 200; i++, loc += 4) big += row(n++, loc, "xxxxxxxx", ' ', "\tdc.l\tlabel");
    big += row(n++, loc, "4E714E71", ' ', "\tnop\n\tnop");
    SourceListing b;
    CHECK(parse(b, big, "big.lst") == ListingParse::Ok);
    const Bytes mem = {0x34, 0x3C, 0x55, 0x55, 0x52, 0x42, 0x4E, 0x75, 0x00, 0x80, 0x20, 0x00};
    SourceHit h = b.match(mem.data(), 0, mem.size(), 0x900000);
    CHECK(h.found() && b.codes()[(size_t)h.code].location == code);
    CHECK(h.examined < 300);   // the code's own word and the 200 table entries, not 20000 dc.b lines
    // a dc.b line is still found by its byte and what follows it (the bytes repeat every 256 lines: the listing's
    // own address picks one)
    const Bytes dcb = {0x07, 0x0E, 0x15, 0x1C};
    h = b.match(dcb.data(), 0, dcb.size(), 0x900001);
    CHECK(!h.found() && h.candidates > 1 && h.score == 4);
    h = b.match(dcb.data(), 0, dcb.size(), 1);
    CHECK(h.found() && b.codes()[(size_t)h.code].location == 1 && h.examined < 300);
    // and a relocated long by what is before it
    const Bytes jt = {0x34, 0x3C, 0x55, 0x55, 0x52, 0x42, 0x4E, 0x75, 0x00, 0x80, 0x20, 0x00};
    h = b.match(jt.data() + 8, 8, 4, 0x900008);
    CHECK(h.found() && b.codes()[(size_t)h.code].location == table);
}

// Qodo: one word repeated past kMaxPlaces (a table of the same longs) is compared at most kMaxPlaces times per
// instruction, the codes at the listing's own address first, and no tie is kept place by place: the address still
// settles a match there, anywhere else it is ambiguous, and code whose word is rarer is found as before.
static void testRepeatedCode() {
    const unsigned copies = 5000;
    std::string text;
    for (unsigned i = 0; i < copies; i++) text += row(i + 1, (long)i * 4, "20C020C1", ' ', "\tdc.l\t$20C020C1");
    const uint32_t code = copies * 4;
    text += row(copies + 1, code, "343C5555", ' ', "\tmove.w\t#$5555,d2");
    text += row(copies + 2, code + 4, "5242", ' ', "\taddq.w\t#1,d2");
    text += row(copies + 3, code + 6, "4E75", ' ', "\trts");
    SourceListing l;
    CHECK(parse(l, text, "rep.lst") == ListingParse::Ok && l.codes().size() == copies + 3);
    Bytes mem;
    for (int i = 0; i < 8; i++) mem.insert(mem.end(), {0x20, 0xC0, 0x20, 0xC1});
    const uint32_t late = 4800 * 4;   // past the first kMaxPlaces of the word, in listing order
    SourceHit h = l.match(mem.data() + 16, 16, 16, late);
    CHECK(h.found() && l.codes()[(size_t)h.code].location == late && h.more);
    CHECK(h.examined <= SourceListing::kMaxPlaces + 2);
    h = l.match(mem.data() + 16, 16, 16, 0x900000);
    CHECK(!h.found() && h.more && h.candidates > 1 && h.examined <= SourceListing::kMaxPlaces + 1);
    const Bytes own = {0x34, 0x3C, 0x55, 0x55, 0x52, 0x42, 0x4E, 0x75};
    h = l.match(own.data(), 0, own.size(), 0x900000);
    CHECK(h.found() && l.codes()[(size_t)h.code].location == code && !h.more && h.examined < 10);
    // a disassembly of such memory: every row is bounded the same way
    std::vector<CodeRow> rows;
    for (uint32_t a = 0; a < 64 * 4; a += 4) rows.push_back({0x900000 + a, "20C0 20C1"});
    const std::vector<SourceHit> hits = l.matchRows(rows);
    bool bounded = hits.size() == rows.size();
    for (const SourceHit& r : hits) bounded = bounded && !r.found() && r.more && r.examined <= SourceListing::kMaxPlaces + 1;
    CHECK(bounded);
}

// Qodo: many instructions share a first word (3000 move.w #imm,d2, each its own immediate).  The ones whose own second
// word differs from memory cannot match, so they are not among the kMaxPlaces compared: a copy of a late one is still
// found by its bytes, and only codes that hold the same four bytes are bounded as repeated code.
static void testSharedFirstWord() {
    const unsigned copies = 3000;
    std::string text;
    char hex[16];
    for (unsigned i = 0; i < copies; i++) {
        std::snprintf(hex, sizeof hex, "343C%04X", i);
        text += row(i + 1, (long)i * 4, hex, ' ', "\tmove.w\t#imm,d2");
    }
    SourceListing l;
    CHECK(parse(l, text, "imm.lst") == ListingParse::Ok && l.codes().size() == copies);
    const uint32_t late = 2500;
    const Bytes mem = {0x34, 0x3C, (uint8_t)(late >> 8), (uint8_t)late};
    SourceHit h = l.match(mem.data(), 0, mem.size(), 0x900000);
    CHECK(h.found() && l.codes()[(size_t)h.code].location == late * 4 && !h.more && h.examined < 10);
    // a two-byte window holds no second word: every code of the word is longer than it, and none matches
    h = l.match(mem.data(), 0, 2, 0x900000);
    CHECK(!h.found() && h.examined <= SourceListing::kMaxPlaces + 1);
}

// Codex: a large table of relocated longs (`dc.l label`, listed as xxxxxxxx) has no known byte to index, so each of its
// codes agrees with any memory. They are compared at most kMaxPlaces times per instruction too, the listing's own
// address first, and a search cut short reports `more`.
static void testWildTable() {
    const unsigned copies = 5000;
    std::string text;
    for (unsigned i = 0; i < copies; i++) text += row(i + 1, (long)i * 4, "xxxxxxxx", ' ', "\tdc.l\tlabel");
    SourceListing l;
    CHECK(parse(l, text, "wild.lst") == ListingParse::Ok && l.codes().size() == copies);
    const Bytes mem = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0};
    SourceHit h = l.match(mem.data(), 0, mem.size(), 0x900000);
    CHECK(h.more && h.examined <= SourceListing::kMaxPlaces + 1);
    std::vector<CodeRow> rows;
    for (uint32_t a = 0; a < 64 * 4; a += 4) rows.push_back({0x900000 + a, "1234 5678"});
    const std::vector<SourceHit> hits = l.matchRows(rows);
    bool bounded = hits.size() == rows.size();
    for (const SourceHit& r : hits) bounded = bounded && r.more && r.examined <= SourceListing::kMaxPlaces + 1;
    CHECK(bounded);
}

// Qodo: the 68000's disassembly wraps from $FFFFFE to 0; the rows on either side are still one run of memory.
static void testBusWrap() {
    SourceListing l;
    const std::string text = row(1, 0, "4E71", ' ', "\tnop") + row(2, 2, "4E75", ' ', "\trts") +
                             row(3, 4, "5678", ' ', "\tdc.w\t$5678");
    CHECK(parse(l, text, "w.lst") == ListingParse::Ok);
    const std::vector<CodeRow> rows = {{0xFFFFFE, "4E71"}, {0x000000, "4E75"}, {0x000002, "5678"}};
    const std::vector<SourceHit> hits = l.matchRows(rows);
    CHECK(hits.size() == 3 && hits[0].found() && l.where(hits[0]) == "w.s:1");   // alone, a nop is too little
    CHECK(hits[1].found() && l.where(hits[1]) == "w.s:2" && hits[1].score == 6);
}

// Qodo: a code shorter than the disassembled instruction ends inside it.  The six-byte move.l below has a relocated
// address (xx, no score) and an rts after it: 4 known bytes.  Elsewhere two dc.l lines hold the same bytes with the
// address filled in; the first is four bytes long, and the rest of the instruction followed by the rts would give it
// eight.  The bytes inside the instruction are no context for it, and a tie goes to the code that covers the row.
static void testShorterCode() {
    SourceListing l;
    const std::string text = row(1, 0, "2039xxxxxxxx", ' ', "\tmove.l\tlabel,d0") + row(2, 6, "4E75", ' ', "\trts") +
                             row(3, 0x100, "20390012", ' ', "\tdc.l\t$20390012") +
                             row(4, 0x104, "34564E75", ' ', "\tdc.l\t$34564E75");
    CHECK(parse(l, text, "r.lst") == ListingParse::Ok && l.codes().size() == 4);
    const std::vector<CodeRow> rows = {{0x802000, "2039 0012 3456"}, {0x802006, "4E75"}};
    const std::vector<SourceHit> hits = l.matchRows(rows);
    CHECK(hits.size() == 2 && hits[0].found() && l.where(hits[0]) == "r.s:1" && hits[0].score == 4);
    // with no row length (a bare window of memory) nothing changes: the longer run of known bytes still wins
    const Bytes mem = {0x20, 0x39, 0x00, 0x12, 0x34, 0x56, 0x4E, 0x75};
    const SourceHit bare = l.match(mem.data(), 0, mem.size(), 0x802000);
    CHECK(bare.found() && l.where(bare) == "r.s:3" && bare.score == 8);
    // a line that emits more than one instruction still matches the row of its first one, with what follows it
    SourceListing two;
    CHECK(parse(two, row(1, 0, "343C5555", ' ', "\tmove.w\t#$5555,d2") + row(2, 4, "52424E75", ' ', "\taddq.w\t#1,d2"),
                "t.lst") == ListingParse::Ok);
    const std::vector<SourceHit> h2 = two.matchRows({{0x900000, "343C 5555"}, {0x900004, "5242"}, {0x900006, "4E75"}});
    CHECK(h2[0].found() && two.where(h2[0]) == "t.s:1" && h2[1].found() && two.where(h2[1]) == "t.s:2");
}

// ---- the store -------------------------------------------------------------------------------------------------------

static void testStore() {
    std::map<std::string, std::string> files;
    files["/w/game.prn"] = fixture("game.prn");
    files["/w/other.lst"] = fixture("game-nopage.lst");
    files["/w/bad.lst"] = "not a listing\n";
    int reads = 0;
    ListingStore st;
    st.reader = [&](const std::string& path, std::vector<unsigned char>& out) {
        reads++;
        auto it = files.find(path);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    CHECK(st.stale() && !st.ensure() && !st.statusIsError() && st.status() == "No game is loaded");
    // beside the content: .lst first, then .prn
    st.setContent("/w/game.j64");
    CHECK(st.ensure() && st.sourcePath() == "/w/game.prn" && !st.statusIsError());
    CHECK(st.status().find("44 source lines") == 0 && st.status().find("game.prn") != std::string::npos);
    const uint64_t gen = st.generation();
    const int before = reads;
    CHECK(st.ensure() && reads == before && st.generation() == gen);   // read once
    st.invalidate();
    CHECK(st.ensure() && reads > before && st.generation() == gen + 1);
    // a content with no listing beside it
    st.setContent("/w/nothing.j64");
    CHECK(!st.ensure() && !st.statusIsError() && st.status().find("No listing") == 0);
    // picked by hand: wins, and goes with the content
    st.setPicked("/w/other.lst");
    CHECK(st.ensure() && st.sourcePath() == "/w/other.lst");
    st.setContent("/w/game.j64");
    CHECK(st.ensure() && st.sourcePath() == "/w/game.prn");
    // pinned (--listing): goes with the game it was given for, kept across its reloads and a failed load...
    st.setPicked("/w/other.lst", true);
    st.setContent("/w/game.j64");   // the same game again: unchanged
    CHECK(st.ensure() && st.sourcePath() == "/w/other.lst");
    st.dropPicked();
    CHECK(st.pickedPath() == "/w/other.lst");
    // ...but Qodo: a different game that loads uses its own listing, not the old game's
    st.setContent("/w/nothing.j64");
    CHECK(!st.ensure() && st.pickedPath().empty() && st.status().find("No listing") == 0);
    st.setContent("/w/game.j64");
    CHECK(st.ensure() && st.sourcePath() == "/w/game.prn");
    // Qodo: and when its game is unloaded (a load that failed and took the old game with it, or a no-content boot), no
    // game is shown with it, and the pin goes with that game
    st.setPicked("/w/other.lst", true);
    CHECK(st.ensure() && st.sourcePath() == "/w/other.lst");
    st.setContent("");
    CHECK(!st.ensure() && st.sourcePath().empty() && st.pickedPath().empty() && st.status() == "No game is loaded");
    st.setContent("/w/game.j64");
    CHECK(st.ensure() && st.sourcePath() == "/w/game.prn");
    // a file picked by hand with no game loaded is not shown either
    {
        ListingStore none;
        none.reader = st.reader;
        none.setPicked("/w/other.lst");
        CHECK(!none.ensure() && none.sourcePath().empty() && none.status() == "No game is loaded");
    }
    // pinned before any game (the command line): nothing to show yet, and it stays pending across a first load that
    // failed, so it belongs to the first game that loads
    ListingStore cli;
    cli.reader = st.reader;
    cli.setPicked("/w/other.lst", true);
    CHECK(!cli.ensure() && cli.sourcePath().empty() && cli.status() == "No game is loaded");
    cli.setContent("");
    CHECK(!cli.ensure() && cli.pickedPath() == "/w/other.lst");
    cli.setContent("/w/game.j64");
    CHECK(cli.ensure() && cli.sourcePath() == "/w/other.lst");
    cli.setContent("/w/nothing.j64");
    CHECK(!cli.ensure() && cli.pickedPath().empty());
    // a picked file that is not a listing, or not there: an error, and nothing to match
    st.setPicked("/w/bad.lst");
    CHECK(!st.ensure() && st.statusIsError() && st.status().find("not an rmac listing") != std::string::npos && st.empty());
    st.setPicked("/w/gone.lst");
    CHECK(!st.ensure() && st.statusIsError() && st.status().find("Could not read") == 0);
    st.dropPicked();
    CHECK(st.pickedPath().empty() && st.stale());

    // the default reader, from disk
    ListingStore disk;
    disk.setContent("/w/game.j64");
    disk.setPicked(fixturePath("game.prn"));
    CHECK(disk.ensure() && disk.listing().codes().size() == 24);
}

int main() {
    testParse();
    testNotListings();
    testIncludes();
    testHeaderTitles();
    testHeaderLookalikes();
    testHeaderLookalikesWide();
    testLineCap();
    testManyIncludes();
    testDeepIncludes();
    testAround();
    testSameNamedIncludes();
    testMatch();
    testRows();
    testLimits();
    testRepeatedCode();
    testSharedFirstWord();
    testWildTable();
    testBusWrap();
    testShorterCode();
    testStore();
    std::printf("debug_listing_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
