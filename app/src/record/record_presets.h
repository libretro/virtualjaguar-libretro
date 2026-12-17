// Recording presets, the user's preset file, and output file naming (#1261).
#pragma once

#include <ctime>
#include <string>
#include <vector>

#include "record/record_types.h"

namespace vj::rec {

struct Preset {
    std::string name;
    bool builtin = false;
    std::string container;       // "mp4" "mkv" "mov" "webm" "images"
    std::string videoEncoder;    // "auto-h264" "auto-hevc" or an ffmpeg encoder name
    int quality = 20;            // CRF-like, lower is better
    int bitrateKbps = 0;         // > 0 overrides quality
    std::string speed;           // "" = encoder default
    std::string pixFmt;          // "yuv420p" "yuv444p" "bgr0" ...
    int scaleMultiple = 0;       // N: integer upscale; 0 = off
    int minLines = 0;            // integer upscale until height >= this; 0 = off
    bool scaleSmooth = false;    // false = nearest neighbour
    double fps = 0;              // 0 = the game's
    std::string audioCodec = "aac";
    int audioKbps = 192;
    std::string imageFormat = "png";   // container "images" only
    std::string extraArgs;
};

const std::vector<Preset>& builtinPresets();

// The user's presets, kept in one ini file (vj::Config has no sections, so every key is
// "preset.<name>.<field>"; the field is whatever follows the LAST dot, so names may contain dots).
class PresetStore {
public:
    explicit PresetStore(const std::string& file);
    std::vector<Preset> all() const;   // built-ins first, then the user's presets by name
    // Valid until the next save / duplicate / remove on this store.
    const Preset* find(const std::string& name) const;
    // Copies a preset to "<name> copy", "<name> copy 2", ...; returns the new name, "" if there is no such preset or the save failed.
    std::string duplicate(const std::string& name);
    bool save(const Preset& p, std::string& err);   // rejects a built-in's name and names that cannot be stored
    bool remove(const std::string& name);           // false for a built-in or an unknown name
private:
    std::vector<Preset> cache_;
    std::string file_;
    void reload();
};

// Strips / \ : * ? " < > | and control characters, trims dots and spaces from both ends, caps at 120 bytes on a
// UTF-8 boundary; "" -> "Virtual Jaguar".  (A game called "CON" is not a problem: the name is always followed by the date and time.)
std::string safeFileStem(const std::string& gameName);
// "<folder>/<stem> YYYY-MM-DD HH.MM.SS.<ext>" in local time; container "images" has no extension (it is a folder).
// A path that already exists gets " (2)", " (3)", ... before the extension.
// --record FILE against the preset: FILE with no extension gets the container's appended; one that names another container is an error
// ("--record: FILE ends in .x but the preset writes .y"); a FILE that ends in / or \\ names a folder ("--record: FILE names a folder;
// give a file name"), which only an image-sequence preset takes.  An image-sequence preset takes FILE as the folder name: no check.
// `windowsNames`: also refuse a file name Windows reads as a device ("--record: NUL is a reserved file name on Windows; pick another
// name"); on by default only where the app runs on Windows.
#ifdef _WIN32
constexpr bool kHostIsWindows = true;
#else
constexpr bool kHostIsWindows = false;
#endif
bool applyContainerExtension(std::string& file, const Preset& p, std::string& err, bool windowsNames = kHostIsWindows);
// True for a file name Windows reads as a device, not a file: CON, PRN, AUX, NUL, COM1-9, LPT1-9 (COM0 and LPT0 are not on Microsoft's list; and COM¹ COM² COM³ and LPT¹ LPT² LPT³),
// CONIN$ and CONOUT$, in any case, with or without an extension ("nul.txt"), trailing spaces ignored.
bool isWindowsReservedName(const std::string& fileName);
std::string outputPath(const std::string& folder, const std::string& gameName, const Preset& p, std::time_t now);

}  // namespace vj::rec
