#include "record/record_hotkeys.h"

#include <SDL3/SDL.h>

#include "platform/commands.h"

#include <cctype>
#include <string>
#include <vector>

namespace vj::rec {

const char* const kRecordToggleKeySetting = "record.key.toggle";
const char* const kRecordPauseKeySetting = "record.key.pause";
const char* const kRecordStreamKeySetting = "record.key.stream";

namespace {

std::string lower(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool isModifierKey(uint32_t k)
{
    return k == SDLK_LSHIFT || k == SDLK_RSHIFT || k == SDLK_LCTRL || k == SDLK_RCTRL || k == SDLK_LALT || k == SDLK_RALT ||
           k == SDLK_LGUI || k == SDLK_RGUI;
}

// F1..F12 and F13..F24 are two blocks of keycodes with other keys (arrows, Home, End, the keypad ...) between them.
bool isFunctionKey(uint32_t k) { return (k >= SDLK_F1 && k <= SDLK_F12) || (k >= SDLK_F13 && k <= SDLK_F24); }

}  // namespace

HotKey defaultRecordToggleKey() { return HotKey{SDLK_F12, 0}; }
HotKey defaultRecordPauseKey() { return HotKey{SDLK_F12, kHotShift}; }

unsigned hotModsFromSdl(uint16_t m)
{
    unsigned r = 0;
    if (m & SDL_KMOD_SHIFT) r |= kHotShift;
    if (m & SDL_KMOD_CTRL) r |= kHotCtrl;
    if (m & SDL_KMOD_ALT) r |= kHotAlt;
    if (m & SDL_KMOD_GUI) r |= kHotGui;
    return r;
}

namespace {

std::string withModifiers(const HotKey& k, const char* gui)
{
    std::string s;
    if (k.mods & kHotShift) s += "Shift+";
    if (k.mods & kHotCtrl) s += "Ctrl+";
    if (k.mods & kHotAlt) s += "Alt+";
    if (k.mods & kHotGui) s += std::string(gui) + "+";
    return s + SDL_GetKeyName((SDL_Keycode)k.key);
}

}  // namespace

std::string hotKeyToString(const HotKey& k) { return k.valid() ? withModifiers(k, "Gui") : std::string(); }

std::string hotKeyLabel(const HotKey& k)
{
    if (!k.valid()) return "none";
#if defined(__APPLE__)
    return withModifiers(k, "Cmd");
#elif defined(_WIN32)
    return withModifiers(k, "Win");
#else
    return withModifiers(k, "Super");
#endif
}

bool parseHotKey(const std::string& s, HotKey& out)
{
    HotKey k;
    std::string rest = s;
    // Modifiers: words before a '+'.  The key's own name may be "+" ("Ctrl++"), so only a '+' that is followed by something is a separator.
    for (;;) {
        const size_t plus = rest.find('+');
        if (plus == std::string::npos || plus == 0 || plus + 1 >= rest.size()) break;
        const std::string word = lower(rest.substr(0, plus));
        unsigned bit = 0;
        if (word == "shift") bit = kHotShift;
        else if (word == "ctrl" || word == "control") bit = kHotCtrl;
        else if (word == "alt" || word == "option") bit = kHotAlt;
        else if (word == "gui" || word == "cmd" || word == "win" || word == "super" || word == "meta") bit = kHotGui;
        else return false;
        if (k.mods & bit) return false;
        k.mods |= bit;
        rest.erase(0, plus + 1);
    }
    if (rest.empty()) return false;
    const SDL_Keycode code = SDL_GetKeyFromName(rest.c_str());
    if (code == SDLK_UNKNOWN || isModifierKey(code)) return false;
    k.key = code;
    out = k;
    return true;
}

bool hotKeyMatches(const HotKey& k, uint32_t keycode, uint16_t sdlMod)
{
    return k.valid() && k.key == keycode && k.mods == hotModsFromSdl(sdlMod);
}

namespace {

// The keys of the native menu bar (platform/commands.cpp), read from the menu model itself so a key added there is reserved here: each
// item's "cmd+alt+l"-style string, as the key and the modifiers it needs.  The primary modifier "cmd" is Cmd on macOS and Ctrl elsewhere,
// so both the Gui and the Ctrl form are reserved.  A native menu matches its modifiers exactly.
struct MenuKey {
    uint32_t key;
    unsigned mods;   // without the primary modifier
    std::string what;
};

void collectMenuKeys(const std::vector<platform::MenuItem>& items, std::vector<MenuKey>& out)
{
    for (const platform::MenuItem& m : items) {
        if (m.submenu) collectMenuKeys(m.sub, out);
        if (m.key.empty()) continue;
        MenuKey mk{0, 0, m.title};
        size_t at = 0;
        for (;;) {
            const size_t plus = m.key.find('+', at);
            const bool last = plus == std::string::npos || plus + 1 >= m.key.size();   // "cmd++" would end in the key '+'
            const std::string word = m.key.substr(at, last ? std::string::npos : plus - at);
            if (word == "shift") mk.mods |= kHotShift;
            else if (word == "alt") mk.mods |= kHotAlt;
            else if (word == "ctrl") mk.mods |= kHotCtrl;
            else if (word == "cmd") mk.mods |= 0x100;   // the primary modifier, resolved below
            else if (word.size() == 1) mk.key = (uint32_t)(unsigned char)word[0];
            if (last) break;
            at = plus + 1;
        }
        if (mk.key) out.push_back(std::move(mk));
    }
}

const std::vector<MenuKey>& menuKeys()
{
    static const std::vector<MenuKey> keys = [] {
        platform::MenuState s;   // everything switched on, so no item is left out
        s.gameLoaded = s.canLoadState = s.tvAvailable = s.recordingAvailable = s.toolsOn = true;
        std::vector<MenuKey> v;
        const platform::MenuBar bar = platform::buildMenuBar(s);
        collectMenuKeys(bar.app, v);
        collectMenuKeys(bar.menus, v);
        return v;
    }();
    return keys;
}

}  // namespace

std::string hotKeyReservedFor(const HotKey& k)
{
    // What handleHotkey does with a key press, mirrored: its F-key, Esc and Tab cases match on the key alone, whatever else is held
    // (Ctrl+F5 saves too); its Alt+Enter, Ctrl/Cmd+O R L N "," and Ctrl/Cmd+Shift+T match whatever *else* is held, so Ctrl+Shift+R
    // and Ctrl+Alt+O are taken as well.  The library's zoom (Ctrl/Cmd with 0, + or -) is mirrored the same way.
    struct AnyMods {
        uint32_t key;
        const char* what;
    };
    static const AnyMods kAny[] = {
        {SDLK_F1, "the menu bar"}, {SDLK_F2, "the keypad overlay"}, {SDLK_F3, "the controls help"}, {SDLK_F4, "the TV menu"},
        {SDLK_F5, "save state"},   {SDLK_F6, "the state slot"},     {SDLK_F7, "load state"},       {SDLK_F8, "pause"},
        {SDLK_F9, "the debugger"}, {SDLK_F10, "the debugger"},      {SDLK_F11, "fullscreen"},      {SDLK_ESCAPE, "leaving fullscreen"},
        {SDLK_TAB, "fast-forward"},
    };
    for (const AnyMods& u : kAny)
        if (u.key == k.key) return u.what;
    const bool primary = (k.mods & (kHotCtrl | kHotGui)) != 0;
    if (k.key == SDLK_RETURN && (k.mods & kHotAlt)) return "fullscreen";
    if (primary) {
        struct Named {
            uint32_t key;
            const char* what;
        };
        static const Named kPrimary[] = {
            {SDLK_O, "open a game"}, {SDLK_R, "reset"}, {SDLK_L, "the library"}, {SDLK_N, "a new window"}, {SDLK_COMMA, "Settings"},
            {SDLK_0, "the library zoom"}, {SDLK_KP_0, "the library zoom"}, {SDLK_EQUALS, "the library zoom"}, {SDLK_PLUS, "the library zoom"},
            {SDLK_KP_PLUS, "the library zoom"}, {SDLK_MINUS, "the library zoom"}, {SDLK_KP_MINUS, "the library zoom"},
        };
        for (const Named& u : kPrimary)
            if (u.key == k.key) return u.what;
        if (k.key == SDLK_T && (k.mods & kHotShift)) return "TV mode";
    }
    for (const MenuKey& m : menuKeys()) {
        if (m.key != k.key) continue;
        const unsigned want = m.mods & ~0x100u;
        if (m.mods & 0x100) {
            if (k.mods == (want | kHotGui) || k.mods == (want | kHotCtrl)) return m.what;
        } else if (k.mods == want) {
            return m.what;
        }
    }
    return {};
}

bool ConsumedKeys::holds(uint32_t scancode) const
{
    for (uint32_t s : held_)
        if (s == scancode) return true;
    return false;
}

bool ConsumedKeys::onDown(uint32_t scancode, bool repeat, bool consumedNow)
{
    if (repeat) return holds(scancode);
    onUp(scancode);   // a fresh press: whatever was held for this key is stale (its release was missed)
    if (consumedNow) held_.push_back(scancode);
    return consumedNow;
}

bool ConsumedKeys::onUp(uint32_t scancode)
{
    for (size_t i = 0; i < held_.size(); ++i)
        if (held_[i] == scancode) {
            held_.erase(held_.begin() + (std::ptrdiff_t)i);
            return true;
        }
    return false;
}

std::string hotKeyProblem(const HotKey& k, const HotKey& other)
{
    if (!k.valid()) return "Press a key.";
    if (isModifierKey(k.key)) return "Press a key together with the modifier, not the modifier alone.";
    if (!isFunctionKey(k.key) && !(k.mods & (kHotCtrl | kHotAlt | kHotGui)))
        return "Use a function key, or hold Ctrl, Alt or " + std::string(
#if defined(__APPLE__)
                   "Cmd"
#elif defined(_WIN32)
                   "Win"
#else
                   "Super"
#endif
                   ) + " with the key, so a key the game uses is not taken.";
    const std::string used = hotKeyReservedFor(k);
    if (!used.empty()) return hotKeyLabel(k) + " is already used for " + used + ".";
    if (k == other) return hotKeyLabel(k) + " is the other recording key.";
    return {};
}

HotKey recordKeyFromSetting(const std::string& value, const HotKey& fallback)
{
    HotKey k;
    if (value.empty() || !parseHotKey(value, k)) return fallback;
    // A stored key that the rules now refuse (or one the app has since taken) falls back, so a recording key never shadows another function.
    // (The "other key" rule is the caller's: the two settings are read together.)
    return hotKeyProblem(k, HotKey{}).empty() ? k : fallback;
}

HotKey streamKeyFromSetting(const std::string& value, const HotKey& toggle, const HotKey& pause)
{
    HotKey k;
    if (value.empty() || !parseHotKey(value, k)) return HotKey{};
    if (!hotKeyProblem(k, toggle).empty() || k == pause) return HotKey{};
    return k;
}

void recordKeysFromSettings(const std::string& toggleValue, const std::string& pauseValue, HotKey& toggle, HotKey& pause)
{
    toggle = recordKeyFromSetting(toggleValue, defaultRecordToggleKey());
    pause = recordKeyFromSetting(pauseValue, defaultRecordPauseKey());
    if (toggle == pause) {
        toggle = defaultRecordToggleKey();
        pause = defaultRecordPauseKey();
    }
}

}  // namespace vj::rec
