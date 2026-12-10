// Overlay variables (#1272): the ${name} substitution, the values an overlay can show, and the watched "mailbox" file.
//
// Substitution is one pass over the text and nothing else:
//   $$        a literal $
//   ${name}   the value of `name`, when it has one (inserted as it is: a value is never scanned again, so nothing nests)
//   ${name}   an unknown name stays as written, ${name}
//   a $ followed by anything else is a literal $ ("${" with no name or no closing brace too)
// A name is 1 to 48 of A-Z a-z 0-9 _ . -.  There is no expansion of environment variables, files, commands or arithmetic: the only values
// that exist are the ones listed here.  The result is cut at kOverlayMaxTextBytes on a UTF-8 boundary.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "record/overlay_types.h"

namespace vj::rec {

bool validVarName(const std::string& n);

using VarLookup = std::function<bool(const std::string& name, std::string& value)>;
// `unknown`, when given, collects the names that stayed literal (once each, in order of first appearance).
std::string substituteVars(const std::string& text, const VarLookup& lookup, std::vector<std::string>* unknown = nullptr);
// The names `text` refers to that `known` does not accept.  (The editor's warning.)
std::vector<std::string> unknownVarNames(const std::string& text, const std::function<bool(const std::string&)>& known);

// One value cut to `maxBytes` on a UTF-8 boundary, with control characters (but not \n when `keepNewline`) turned into spaces.
std::string cleanValue(const std::string& v, size_t maxBytes, bool keepNewline);
// Valid UTF-8 or the bytes that are not become U+FFFD.
std::string validUtf8(const std::string& s);

// The watched file's text -> name/value pairs, in order, the last of a repeated name winning.  One "name=value" per line; blank lines and
// lines starting with # are skipped; a line whose name is not valid is skipped; the value is the rest of the line without its edge blanks,
// with \n a new line and \\ a backslash; a CR before the line end is dropped.  A last line with no line end is `partial` (it may be half
// written): it is read like the others only when `acceptPartial`.  At most kWatchMaxEntries names, values cut at kOverlayMaxValueBytes.
std::map<std::string, std::string> parseValueFile(const std::string& text, bool acceptPartial);

// The values an overlay can show.  Any thread may call any member.
//   app        set by the app (fps, title, ...): the UI thread, about ten times a second
//   statics    the set's own table
//   external   the watched file's, replaced whole by each change
// A name is looked up in that order of PRIORITY: app, external, statics.  (The frame, time, date and dropped counters are the engine's own
// and come before all three.)
class OverlayValues {
public:
    void setApp(const std::string& name, const std::string& value);
    void setStatics(const std::vector<std::pair<std::string, std::string>>& v);
    void setExternal(std::map<std::string, std::string> v);
    bool lookup(const std::string& name, std::string& out) const;
    bool known(const std::string& name) const;
private:
    mutable std::mutex m_;
    std::map<std::string, std::string> app_, statics_, external_;
};

// Polls a file for `name=value` lines and hands each new content to OverlayValues::setExternal.  Safe against a writer that replaces the
// file (rename over it: the old or the new content, never a mix), truncates and rewrites it in place (an empty or short read keeps the
// last values for kHoldPolls polls, then clears them), or is half way through a line (a last line with no line end is taken only once two
// reads in a row agree).  A file bigger than kWatchMaxBytes is ignored (the values stay).  A path that does not exist is "no values".
// pollOnce() is what the thread runs, about every intervalMs; tests call it directly.
class ValueWatcher {
public:
    static constexpr int kHoldPolls = 10;
    ValueWatcher(std::string path, std::shared_ptr<OverlayValues> out, int intervalMs = 100);
    ~ValueWatcher();
    ValueWatcher(const ValueWatcher&) = delete;
    ValueWatcher& operator=(const ValueWatcher&) = delete;
    void start();
    void stop();
    void pollOnce();
    std::string status() const;   // "" or a plain sentence ("The file is bigger than 64 KiB")
private:
    void run();
    std::string path_;
    std::shared_ptr<OverlayValues> out_;
    int intervalMs_;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::mutex wm_;
    std::condition_variable_any cv_;   // (so stop() does not wait out the interval)
    mutable std::mutex sm_;
    std::string status_;
    std::string lastText_;             // the previous read (for the partial-line rule)
    bool haveLast_ = false;
    int emptyPolls_ = 0;
};

}  // namespace vj::rec
