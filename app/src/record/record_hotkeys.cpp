#include "record/record_hotkeys.h"

#include <SDL3/SDL.h>

#include <cctype>
#include <string>
#include <vector>

namespace vj::rec {

const char* const kRecordToggleKeySetting = "record.key.toggle";
const char* const kRecordPauseKeySetting = "record.key.pause";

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

bool isFunctionKey(uint32_t k) { return k >= SDLK_F1 && k <= SDLK_F24; }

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

std::string hotKeyReservedFor(const HotKey& k)
{
    struct Use {
        uint32_t key;
        unsigned mods;
        const char* what;
    };
    // handleHotkey's own keys, the keys the controller profiles bind by default (F2 keypad overlay, F3 controls help, F4 TV menu), Tab
    // (fast-forward), F10 (debugger step) and the Ctrl / Cmd shortcuts.
    static const Use kUses[] = {
        {SDLK_F1, 0, "the menu bar"},        {SDLK_F2, 0, "the keypad overlay"}, {SDLK_F3, 0, "the controls help"},
        {SDLK_F4, 0, "the TV menu"},         {SDLK_F5, 0, "save state"},         {SDLK_F6, 0, "the state slot"},
        {SDLK_F6, kHotShift, "the state slot"}, {SDLK_F7, 0, "load state"},      {SDLK_F8, 0, "pause"},
        {SDLK_F9, 0, "the debugger"},        {SDLK_F10, 0, "the debugger"},      {SDLK_F11, 0, "fullscreen"},
        {SDLK_ESCAPE, 0, "leaving fullscreen"}, {SDLK_TAB, 0, "fast-forward"},   {SDLK_RETURN, kHotAlt, "fullscreen"},
        {SDLK_O, kHotCtrl, "open a game"},   {SDLK_O, kHotGui, "open a game"},   {SDLK_R, kHotCtrl, "reset"},
        {SDLK_R, kHotGui, "reset"},          {SDLK_L, kHotCtrl, "the library"},  {SDLK_L, kHotGui, "the library"},
        {SDLK_N, kHotCtrl, "a new window"},  {SDLK_N, kHotGui, "a new window"},  {SDLK_COMMA, kHotCtrl, "Settings"},
        {SDLK_COMMA, kHotGui, "Settings"},   {SDLK_T, kHotCtrl | kHotShift, "TV mode"}, {SDLK_T, kHotGui | kHotShift, "TV mode"},
        {SDLK_W, kHotGui, "closing the game"}, {SDLK_Q, kHotGui, "quitting"},    {SDLK_Q, kHotCtrl, "quitting"},
    };
    for (const Use& u : kUses)
        if (u.key == k.key && u.mods == k.mods) return u.what;
    return {};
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
                   ) + " with the key, so it is not also typed into the game.";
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
