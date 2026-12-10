// The user's overlay sets (#1272), kept in <data folder>/recording-overlays.ini the way the encoder presets are (record_presets.h): one
// "key=value" line each, through vj::Config.  Keys (a set's name has no '.', so the first dot after "overlay." ends it):
//   overlay.<set>.items=N                       marks the set; N items
//   overlay.<set>.watch=PATH                    the watched file
//   overlay.<set>.var.<NAME>=VALUE              a static variable
//   overlay.<set>.item.<I>.<field>=VALUE        field: name kind enabled anchor x y size text stats image font color background padding opacity
// Text values are escaped (\\ \n \r \t, \s for a space at either end) so a multi-line text survives Config's one-line, trimmed values.
// Loading never trusts the file: a file over 1 MiB is not read; unknown keys are ignored; a number that is not finite, an unknown anchor or
// kind, a colour that does not parse, a name that is not storable, or a count over the limits is replaced by the default (or skipped), and
// each such repair is listed in loadProblems().  Whatever is loaded then goes through sanitizedSet().
#pragma once

#include <string>
#include <vector>

#include "record/overlay_types.h"

namespace vj::rec {

std::string escapeOverlayText(const std::string& s);
std::string unescapeOverlayText(const std::string& s);
std::string colorToHex(uint32_t argb);              // "#RRGGBBAA"
bool parseHexColor(const std::string& s, uint32_t& argb);   // "#RRGGBB" or "#RRGGBBAA"
// "" when `name` can name a set, else why not.
std::string overlaySetNameProblem(const std::string& name);

class OverlayStore {
public:
    explicit OverlayStore(const std::string& file);
    std::vector<std::string> names() const;   // sorted
    const OverlaySet* find(const std::string& name) const;   // valid until the next save / remove / duplicate / reload
    bool save(const OverlaySet& s, std::string& err);   // the set, made safe; replaces a set of that name
    bool remove(const std::string& name);
    std::string duplicate(const std::string& name);     // "<name> copy", "<name> copy 2", ...; "" on failure
    void reload();
    const std::vector<std::string>& loadProblems() const { return problems_; }
private:
    std::string file_;
    std::vector<OverlaySet> sets_;
    std::vector<std::string> problems_;
    bool refused_ = false;   // reload() refused the file (too big): save() and remove() leave it alone
};

}  // namespace vj::rec
