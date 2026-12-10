// The recording keys: start / stop and pause (#1277).  F12 and Shift+F12 unless the user chose others (Settings > Recording).
// Pure: no window, no App.  Keys are SDL key codes (the key a press produces, as SDL_KeyboardEvent::key) with a set of modifiers.
//
// Why this is not the controller remapping (remap.h): a binding there is one scancode or pad button with no modifiers, so it cannot
// say Shift+F12; and the bindings there are per device layer and belong to the game's controls.  These are the app's own keys,
// like F5 / F7 / F8 (handleHotkey), so they are kept as two config keys and matched where those are.
#pragma once

#include <cstdint>
#include <string>

namespace vj::rec {

enum HotMod : unsigned { kHotShift = 1, kHotCtrl = 2, kHotAlt = 4, kHotGui = 8 };

struct HotKey {
    uint32_t key = 0;   // an SDL_Keycode; 0 = none
    unsigned mods = 0;  // HotMod bits (left and right keys alike)
    bool valid() const { return key != 0; }
    bool operator==(const HotKey& o) const { return key == o.key && mods == o.mods; }
    bool operator!=(const HotKey& o) const { return !(*this == o); }
};

HotKey defaultRecordToggleKey();   // F12
HotKey defaultRecordPauseKey();    // Shift+F12

// The HotMod bits of an SDL_Keymod value (SDL_KeyboardEvent::mod): left and right Shift / Ctrl / Alt / Gui each count once;
// Caps Lock, Num Lock and the like do not count.
unsigned hotModsFromSdl(uint16_t sdlMod);

// "Shift+F12", "Ctrl+Alt+R": the modifiers in the order Shift, Ctrl, Alt, Gui, then SDL's name for the key.  What is stored in
// config.ini ("Gui" is stored; hotKeyLabel says Cmd, Win or Super).  "" for an invalid key.
std::string hotKeyToString(const HotKey& k);
// The reverse; false (k untouched) for anything that is not a known key name with known modifiers.  Case does not matter.
bool parseHotKey(const std::string& s, HotKey& k);
// For the screen: like hotKeyToString with the Gui key named for this OS.
std::string hotKeyLabel(const HotKey& k);

// True when a key press is this key: the same key, and exactly these modifiers (so F12 does not also fire on Shift+F12).
bool hotKeyMatches(const HotKey& k, uint32_t keycode, uint16_t sdlMod);

// Why `k` cannot be a recording key, one plain sentence; "" when it can.  `other`: the recording's other key (they must differ).
// A key must be a function key, or carry Ctrl, Alt or Cmd (a plain letter would be taken from the game's own keys), and must not be one
// the app already uses.  The match is exact on modifiers (Ctrl+F12 is not F12).
std::string hotKeyProblem(const HotKey& k, const HotKey& other);
// What the app already uses `k` for ("fullscreen", "save state", ...), "" when nothing: as handleHotkey matches (its F-keys whatever else
// is held, its Ctrl/Cmd shortcuts with any extra modifier), the library zoom, and the native menu's key equivalents.
std::string hotKeyReservedFor(const HotKey& k);

// The config keys and what they hold: the string form of the key, "" meaning the default.
extern const char* const kRecordToggleKeySetting;   // "record.key.toggle"
extern const char* const kRecordPauseKeySetting;    // "record.key.pause"
// The key a setting value stands for: the default for "" and for a value that cannot be read or may not be used.
HotKey recordKeyFromSetting(const std::string& value, const HotKey& fallback);

// Both keys from their settings: each as recordKeyFromSetting says; when the two come out the same, both are the defaults.
void recordKeysFromSettings(const std::string& toggleValue, const std::string& pauseValue, HotKey& toggle, HotKey& pause);

}  // namespace vj::rec
