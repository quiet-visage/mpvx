#pragma once

// Keymap & dispatch (docs/configuration-ui-spec.md §8).
//
// Every user-facing action is one enumerator of Action, annotated with its label, group,
// context, repeat policy and default chords. The default keymap, the [keybinds] codec, the
// Keybinds page rows and the compile-time conflict check are all generated from it.

#include "mpvx/reflect.hpp"

#include <array>
#include <cstdint>
#include <expected>
#include "mpvx/compat.hpp"
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx {

// --- Chords ---------------------------------------------------------------------------------

enum class Mods : uint8_t { None = 0, Ctrl = 1, Alt = 2, Shift = 4, Super = 8 };

constexpr Mods operator|(Mods a, Mods b) noexcept {
    return static_cast<Mods>(std::to_underlying(a) | std::to_underlying(b));
}
constexpr Mods operator&(Mods a, Mods b) noexcept {
    return static_cast<Mods>(std::to_underlying(a) & std::to_underlying(b));
}
constexpr bool has(Mods set, Mods m) noexcept { return (set & m) != Mods::None; }

// Trivial (no member initializers) so constexpr compat::inplace_vector can hold it; KeyChord{}
// value-initializes to "no key".
struct KeyChord {
    char32_t key;  // normalized: lowercase ASCII letter, printable char, or Slint Key code point
    Mods mods;

    // 21-bit scalar << 4 | mods: one integer per chord for the sorted dispatch tables.
    [[nodiscard]] constexpr uint32_t packed() const noexcept {
        return (static_cast<uint32_t>(key) << 4) | std::to_underlying(mods);
    }
    [[nodiscard]] constexpr bool valid() const noexcept { return key != 0; }
    friend constexpr bool operator==(KeyChord, KeyChord) = default;
};

// Slint Key code points (slint::platform::key_codes) for the named keys.
namespace keys {
inline constexpr char32_t Backspace = 0x08;
inline constexpr char32_t Tab = 0x09;
inline constexpr char32_t Enter = 0x0a;
inline constexpr char32_t Escape = 0x1b;
inline constexpr char32_t Backtab = 0x19;
inline constexpr char32_t Delete = 0x7f;
inline constexpr char32_t Space = 0x20;
inline constexpr char32_t Up = 0xf700;
inline constexpr char32_t Down = 0xf701;
inline constexpr char32_t Left = 0xf702;
inline constexpr char32_t Right = 0xf703;
inline constexpr char32_t F1 = 0xf704;  // F1..F24 are consecutive
inline constexpr char32_t F24 = 0xf71b;
inline constexpr char32_t Insert = 0xf727;
inline constexpr char32_t Home = 0xf729;
inline constexpr char32_t End = 0xf72b;
inline constexpr char32_t PageUp = 0xf72c;
inline constexpr char32_t PageDown = 0xf72d;
// Modifier-only key events (no chord): Shift, Control, Alt, AltGr, CapsLock, ShiftR,
// ControlR, Meta, MetaR.
inline constexpr char32_t FirstModifier = 0x10;
inline constexpr char32_t LastModifier = 0x18;
} // namespace keys

enum class ChordError : uint8_t {
    Empty,
    MissingKey,
    UnknownModifier,
    DuplicateModifier,
    UnknownKey,
    ShiftWithCharacter,  // "Shift+/": the character already encodes Shift; bind "?" instead
    ModifierOnly,
};

[[nodiscard]] constexpr std::string_view chord_error_message(ChordError e) noexcept {
    switch (e) {
        case ChordError::Empty: return "empty key name";
        case ChordError::MissingKey: return "missing key after the modifiers";
        case ChordError::UnknownModifier: return "unknown modifier";
        case ChordError::DuplicateModifier: return "modifier given twice";
        case ChordError::UnknownKey: return "unknown key name";
        case ChordError::ShiftWithCharacter: return "Shift is part of the character; bind the shifted character instead";
        case ChordError::ModifierOnly: return "a modifier alone is not a shortcut";
    }
    return "invalid key";
}

namespace detail {

struct KeyName {
    char32_t code;
    std::string_view name;   // file spelling
    std::string_view label;  // keycap
    std::string_view a11y;   // screen-reader name
};

// One name table shared by the consteval bind(), parse_chord() and format_chord(), so the
// defaults, the file format and the UI always use the same spelling (§8.5).
inline constexpr KeyName kNamedKeys[] = {
    {keys::Space, "Space", "Space", "Space"},
    {keys::Escape, "Esc", "Esc", "Escape"},
    {keys::Enter, "Enter", "Enter", "Enter"},
    {keys::Tab, "Tab", "Tab", "Tab"},
    {keys::Backspace, "Backspace", "Backspace", "Backspace"},
    {keys::Delete, "Del", "Del", "Delete"},
    {keys::Insert, "Ins", "Ins", "Insert"},
    {keys::Home, "Home", "Home", "Home"},
    {keys::End, "End", "End", "End"},
    {keys::PageUp, "PgUp", "PgUp", "Page up"},
    {keys::PageDown, "PgDn", "PgDn", "Page down"},
    {keys::Left, "Left", "←", "Left arrow"},
    {keys::Right, "Right", "→", "Right arrow"},
    {keys::Up, "Up", "↑", "Up arrow"},
    {keys::Down, "Down", "↓", "Down arrow"},
};

// Accepted when reading, never written.
inline constexpr std::pair<std::string_view, char32_t> kKeyAliases[] = {
    {"Escape", keys::Escape}, {"Return", keys::Enter},     {"Delete", keys::Delete},  {"Insert", keys::Insert},
    {"PageUp", keys::PageUp}, {"PageDown", keys::PageDown}, {"←", keys::Left},         {"→", keys::Right},
    {"↑", keys::Up},          {"↓", keys::Down},           {"Plus", U'+'},            {"Comma", U','},
};

constexpr char ascii_lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

constexpr bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

// Decodes exactly one UTF-8 code point; 0 if `s` is not a single valid code point.
constexpr char32_t single_code_point(std::string_view s) noexcept {
    if (s.empty()) return 0;
    const auto b0 = static_cast<unsigned char>(s[0]);
    std::size_t len = b0 < 0x80 ? 1 : (b0 & 0xE0) == 0xC0 ? 2 : (b0 & 0xF0) == 0xE0 ? 3 : (b0 & 0xF8) == 0xF0 ? 4 : 0;
    if (len == 0 || s.size() != len) return 0;
    char32_t cp = len == 1 ? b0 : len == 2 ? (b0 & 0x1F) : len == 3 ? (b0 & 0x0F) : (b0 & 0x07);
    for (std::size_t i = 1; i < len; ++i) {
        const auto b = static_cast<unsigned char>(s[i]);
        if ((b & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b & 0x3F);
    }
    constexpr char32_t kMin[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < kMin[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return cp;
}

constexpr bool is_function_key(char32_t c) noexcept { return c >= keys::F1 && c <= keys::F24; }
constexpr bool is_modifier_code(char32_t c) noexcept { return c >= keys::FirstModifier && c <= keys::LastModifier; }

constexpr bool is_named_key(char32_t c) noexcept {
    if (is_function_key(c)) return true;
    for (const KeyName& k : kNamedKeys) {
        if (k.code == c) return true;
    }
    return false;
}

constexpr bool is_ascii_letter(char32_t c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Printable characters that may be bound: not a control character, not a named key, not in
// the Slint private-use key range.
constexpr bool is_bindable_character(char32_t c) noexcept {
    return c > 0x20 && c != 0x7f && !(c >= 0x80 && c < 0xa0) && !(c >= 0xf700 && c <= 0xf8ff) && c <= 0x10FFFF &&
           !(c >= 0xD800 && c <= 0xDFFF);
}

} // namespace detail

// Parses the display grammar "Mod+Mod+Key" (Ctrl, Alt, Shift, Super; any order and case on
// read). Named keys per §3.5.2; arrow glyphs are accepted too.
[[nodiscard]] constexpr std::expected<KeyChord, ChordError> parse_chord(std::string_view s) noexcept {
    using namespace detail;
    if (s.empty()) return std::unexpected(ChordError::Empty);
    auto find_plus = [](std::string_view sv, std::size_t from) noexcept -> std::size_t {
        for (std::size_t i = from; i < sv.size(); ++i) {
            if (sv[i] == '+') return i;
        }
        return std::string_view::npos;
    };
    Mods mods = Mods::None;
    std::size_t off = 0;
    for (;;) {
        const auto plus = find_plus(s, off);
        if (plus == std::string_view::npos || plus == off || plus + 1 > s.size()) break;
        if (plus + 1 == s.size()) {
            // "Ctrl+" -> missing key; "+" handled below (plus == off).
            const std::string_view head = s.substr(off, plus - off);
            if (iequals(head, "ctrl") || iequals(head, "alt") || iequals(head, "shift") || iequals(head, "super")) {
                return std::unexpected(ChordError::MissingKey);
            }
            break;
        }
        const std::string_view head = s.substr(off, plus - off);
        Mods m = Mods::None;
        if (iequals(head, "ctrl") || iequals(head, "control")) m = Mods::Ctrl;
        else if (iequals(head, "alt")) m = Mods::Alt;
        else if (iequals(head, "shift")) m = Mods::Shift;
        else if (iequals(head, "super") || iequals(head, "meta")) m = Mods::Super;
        else return std::unexpected(ChordError::UnknownModifier);
        if (has(mods, m)) return std::unexpected(ChordError::DuplicateModifier);
        mods = mods | m;
        off = plus + 1;
    }
    s = s.substr(off);
    if (s.empty()) return std::unexpected(ChordError::MissingKey);

    char32_t key = 0;
    for (const KeyName& k : kNamedKeys) {
        if (iequals(s, k.name)) key = k.code;
    }
    for (const auto& [name, code] : kKeyAliases) {
        if (key == 0 && (iequals(s, name) || s == name)) key = code;
    }
    if (key == 0 && s.size() >= 2 && s.size() <= 3 && (s[0] == 'F' || s[0] == 'f')) {
        int n = 0;
        bool digits = true;
        for (std::size_t i = 1; i < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') digits = false;
            else n = n * 10 + (s[i] - '0');
        }
        if (digits && n >= 1 && n <= 24 && s[1] != '0') key = keys::F1 + static_cast<char32_t>(n - 1);
    }
    if (key == 0) {
        if (iequals(s, "ctrl") || iequals(s, "alt") || iequals(s, "shift") || iequals(s, "super")) {
            return std::unexpected(ChordError::ModifierOnly);
        }
        const char32_t cp = single_code_point(s);
        if (cp == 0) {
            return std::unexpected(s.find('+') != std::string_view::npos ? ChordError::UnknownModifier
                                                                          : ChordError::UnknownKey);
        }
        if (!is_bindable_character(cp)) return std::unexpected(ChordError::UnknownKey);
        if (is_ascii_letter(cp)) {
            key = static_cast<char32_t>(ascii_lower(static_cast<char>(cp)));
        } else {
            if (has(mods, Mods::Shift)) return std::unexpected(ChordError::ShiftWithCharacter);
            key = cp;
        }
    }
    return KeyChord{key, mods};
}

// --- Actions --------------------------------------------------------------------------------

enum class Group : uint8_t {
    Playback   [[=cfg::label("Playback")]],
    Seeking    [[=cfg::label("Seeking")]],
    Volume     [[=cfg::label("Volume")]],
    Tracks     [[=cfg::label("Tracks")]],
    Loop       [[=cfg::label("Loop")]],
    Window     [[=cfg::label("Window")]],
    Library    [[=cfg::label("Library")]],
    MiniPlayer [[=cfg::label("Mini Player")]],
    Playlists  [[=cfg::label("Playlists")]],
    General    [[=cfg::label("General")]],
};

// Where an action is active (§8.4). Settings has fixed keys only and no bindable actions.
enum class Ctx : uint8_t {
    Global   [[=cfg::label("Global")]],
    Player   [[=cfg::label("Player")]],
    Picker   [[=cfg::label("Library")]],
    Mini     [[=cfg::label("Mini Player")]],
    Settings [[=cfg::label("Settings")]],
};
inline constexpr std::size_t kContextCount = 5;
using ContextMask = uint8_t;
constexpr ContextMask ctx_bit(Ctx c) noexcept { return static_cast<ContextMask>(1u << std::to_underlying(c)); }

// Two contexts overlap if both can be active at once, so a chord must not mean two things.
constexpr bool contexts_overlap(Ctx a, Ctx b) noexcept {
    if (a == b || a == Ctx::Global || b == Ctx::Global) return true;
    return (a == Ctx::Picker && b == Ctx::Mini) || (a == Ctx::Mini && b == Ctx::Picker);
}

enum class Repeat : uint8_t { Ignore, Allow };

struct Bind {
    KeyChord chord;
};

consteval Bind bind(std::string_view s) {
    const auto c = parse_chord(s);
    if (!c) {
        switch (c.error()) {
            case ChordError::Empty: throw "empty key name";
            case ChordError::MissingKey: throw "missing key";
            case ChordError::UnknownModifier: throw "unknown modifier";
            case ChordError::DuplicateModifier: throw "duplicate modifier";
            case ChordError::UnknownKey: throw "unknown key";
            case ChordError::ShiftWithCharacter: throw "Shift with a character";
            case ChordError::ModifierOnly: throw "modifier only";
        }
    }
    return Bind{*c};
}

// One enumerator per Keybinds row (§3.5.3). The file key is the snake_case identifier.
// Player defaults follow mpv's default input.conf.
enum class Action : uint16_t {
    // Playback
    PlayPause    [[=cfg::label("Play / Pause"), =Group::Playback, =Ctx::Player, =bind("Space"), =bind("P")]],
    Stop         [[=cfg::label("Stop"), =Group::Playback, =Ctx::Player]],
    Previous     [[=cfg::label("Previous"), =Group::Playback, =Ctx::Player, =bind("<")]],
    Next         [[=cfg::label("Next"), =Group::Playback, =Ctx::Player, =bind(">"), =bind("Enter")]],
    SpeedUp      [[=cfg::label("Speed up"), =Group::Playback, =Ctx::Player, =Repeat::Allow, =bind("]")]],
    SpeedDown    [[=cfg::label("Speed down"), =Group::Playback, =Ctx::Player, =Repeat::Allow, =bind("[")]],
    ResetSpeed   [[=cfg::label("Reset speed"), =Group::Playback, =Ctx::Player, =bind("Backspace")]],
    // A setting, not a player command, so it works from the library too (playlists spec §6).
    ToggleAutoplay [[=cfg::label("Toggle autoplay"), =Group::Playback, =Ctx::Global]],
    ShowQueue      [[=cfg::label("Show Up Next"), =Group::Playback, =Ctx::Player, =bind("F8")]],  // §3.9
    // Seeking
    SeekBackward [[=cfg::label("Seek backward"), =Group::Seeking, =Ctx::Player, =Repeat::Allow, =bind("Left")]],
    SeekForward  [[=cfg::label("Seek forward"), =Group::Seeking, =Ctx::Player, =Repeat::Allow, =bind("Right")]],
    // Volume
    VolumeUp     [[=cfg::label("Volume up"), =Group::Volume, =Ctx::Player, =Repeat::Allow, =bind("0"), =bind("*")]],
    VolumeDown   [[=cfg::label("Volume down"), =Group::Volume, =Ctx::Player, =Repeat::Allow, =bind("9"), =bind("/")]],
    ToggleMute   [[=cfg::label("Toggle mute"), =Group::Volume, =Ctx::Player, =bind("M")]],
    // Tracks
    CycleSubtitles       [[=cfg::label("Cycle subtitles"), =Group::Tracks, =Ctx::Player, =bind("J")]],
    CycleAudioTrack      [[=cfg::label("Cycle audio track"), =Group::Tracks, =Ctx::Player, =bind("#")]],
    LoadExternalSubtitle [[=cfg::label("Load external subtitle"), =Group::Tracks, =Ctx::Player]],
    // Loop
    CycleAbLoop   [[=cfg::label("Cycle A/B loop"), =Group::Loop, =Ctx::Player, =bind("L")]],
    ClearAbLoop   [[=cfg::label("Clear A/B loop"), =Group::Loop, =Ctx::Player]],
    CycleLoopMode [[=cfg::label("Cycle loop mode"), =Group::Loop, =Ctx::Player, =bind("Shift+L")]],
    // Window
    ToggleFullscreen [[=cfg::label("Toggle fullscreen"), =Group::Window, =Ctx::Player, =bind("F"), =bind("F11")]],
    ToggleMaximize   [[=cfg::label("Toggle maximize"), =Group::Window, =Ctx::Global]],
    Minimize         [[=cfg::label("Minimize"), =Group::Window, =Ctx::Global]],
    Back             [[=cfg::label("Back"), =Group::Window, =Ctx::Global, =bind("Esc")]],
    // Library
    ToggleSidebar  [[=cfg::label("Toggle sidebar"), =Group::Library, =Ctx::Picker, =bind("Ctrl+B")]],
    FocusSearch    [[=cfg::label("Focus search"), =Group::Library, =Ctx::Picker, =bind("/"), =bind("Ctrl+F")]],
    NavigateUp     [[=cfg::label("Navigate up"), =Group::Library, =Ctx::Picker, =bind("Backspace")]],
    RefreshLibrary [[=cfg::label("Refresh library"), =Group::Library, =Ctx::Picker]],
    OpenFile       [[=cfg::label("Open file"), =Group::Library, =Ctx::Global]],
    OpenFolder     [[=cfg::label("Open folder"), =Group::Library, =Ctx::Picker]],
    OpenUrl        [[=cfg::label("Open URL"), =Group::Library, =Ctx::Global]],
    // Keyboard focus in the library grid (docs/glass-visual-language-ui-spec.md §11.1).
    // Arrows are free in Picker: the player binds them only in Ctx::Player.
    FocusLeft       [[=cfg::label("Focus left"), =Group::Library, =Ctx::Picker, =Repeat::Allow, =bind("Left")]],
    FocusRight      [[=cfg::label("Focus right"), =Group::Library, =Ctx::Picker, =Repeat::Allow, =bind("Right")]],
    FocusUp         [[=cfg::label("Focus up"), =Group::Library, =Ctx::Picker, =Repeat::Allow, =bind("Up")]],
    FocusDown       [[=cfg::label("Focus down"), =Group::Library, =Ctx::Picker, =Repeat::Allow, =bind("Down")]],
    ActivateFocused [[=cfg::label("Play focused video"), =Group::Library, =Ctx::Picker, =bind("Enter")]],
    FocusedMenu     [[=cfg::label("Focused video menu"), =Group::Library, =Ctx::Picker, =bind("Shift+F10")]],
    FocusUpNext     [[=cfg::label("Focus Up Next"), =Group::Library, =Ctx::Picker, =bind("Home")]],
    // Mini Player
    MiniPlayPause    [[=cfg::label("Play / Pause (mini)"), =Group::MiniPlayer, =Ctx::Mini, =bind("Space"), =bind("P")]],
    PauseAndMinimize [[=cfg::label("Pause and minimize"), =Group::MiniPlayer, =Ctx::Mini, =bind("Ctrl+W")]],
    MiniShowQueue    [[=cfg::label("Show Up Next (mini)"), =Group::MiniPlayer, =Ctx::Mini, =bind("F8")]],
    // Playlists (docs/playlists-queue-spec.md §5.5, §6). One context per action, so the mini
    // player has its own twins, like MiniPlayPause. All contiguous: one Keybinds group.
    AddToPlaylist          [[=cfg::label("Add to playlist"), =Group::Playlists, =Ctx::Player, =bind("Ctrl+P")]],
    QuickAddToPlaylist     [[=cfg::label("Quick add to playlist"), =Group::Playlists, =Ctx::Player, =bind("Ctrl+Shift+P")]],
    MiniAddToPlaylist      [[=cfg::label("Add to playlist (mini)"), =Group::Playlists, =Ctx::Mini, =bind("Ctrl+P")]],
    MiniQuickAddToPlaylist [[=cfg::label("Quick add to playlist (mini)"), =Group::Playlists, =Ctx::Mini, =bind("Ctrl+Shift+P")]],
    // General
    OpenSettings [[=cfg::label("Open settings"), =Group::General, =Ctx::Global, =bind("Ctrl+,")]],
    MediaInfo    [[=cfg::label("Media info"), =Group::General, =Ctx::Player, =bind("I")]],
    Quit         [[=cfg::label("Quit"), =Group::General, =Ctx::Player, =bind("Q"), =bind("Shift+Q")]],
};

inline constexpr std::size_t kActionCount = enum_count<Action>();
inline constexpr std::size_t kMaxBindings = 2;

using Bindings = compat::inplace_vector<KeyChord, kMaxBindings>;  // no heap

struct ActionMeta {
    Action action;
    const char* key;          // file key: snake_case identifier
    const char* label;
    Group group;
    const char* group_label;
    Ctx ctx;
    const char* ctx_label;
    Repeat repeat;
    std::span<const KeyChord> defaults;
};

namespace detail {

consteval ActionMeta make_action_meta(std::meta::info e) {
    const auto label = annotation_of<cfg::label>(e);
    const auto group = annotation_of<Group>(e);
    const auto ctx = annotation_of<Ctx>(e);
    const std::string id(std::meta::identifier_of(e));
    if (!label) throw std::define_static_string("Action without cfg::label: " + id);
    if (!group) throw std::define_static_string("Action without a Group: " + id);
    if (!ctx) throw std::define_static_string("Action without a Ctx: " + id);
    std::vector<KeyChord> chords;
    for (std::meta::info a : std::meta::annotations_of(e)) {
        if (std::meta::remove_cvref(std::meta::type_of(a)) == ^^Bind) chords.push_back(std::meta::extract<Bind>(a).chord);
    }
    if (chords.size() > kMaxBindings) throw std::define_static_string("more than 2 default chords: " + id);
    std::size_t gi = 0;
    for (std::meta::info g : std::meta::enumerators_of(^^Group)) {
        if (gi++ == std::to_underlying(*group)) {
            ActionMeta m{};
            m.group_label = annotation_of<cfg::label>(g)->v;
            std::size_t ci = 0;
            for (std::meta::info c : std::meta::enumerators_of(^^Ctx)) {
                if (ci++ == std::to_underlying(*ctx)) m.ctx_label = annotation_of<cfg::label>(c)->v;
            }
            m.key = snake_case(std::meta::identifier_of(e));
            m.label = label->v;
            m.group = *group;
            m.ctx = *ctx;
            m.repeat = annotation_of<Repeat>(e).value_or(Repeat::Ignore);
            m.defaults = std::define_static_array(chords);
            return m;
        }
    }
    throw "unreachable";
}

consteval std::array<ActionMeta, kActionCount> build_action_table() {
    std::array<ActionMeta, kActionCount> out{};
    std::size_t i = 0;
    for (std::meta::info e : std::meta::enumerators_of(^^Action)) {
        out[i] = make_action_meta(e);
        out[i].action = static_cast<Action>(i);
        if (std::meta::extract<Action>(e) != out[i].action) throw "Action enumerators must be 0..N-1 in order";
        ++i;
    }
    return out;
}

} // namespace detail

inline constexpr std::array<ActionMeta, kActionCount> kActions = detail::build_action_table();

[[nodiscard]] constexpr const ActionMeta& action_meta(Action a) noexcept { return kActions[std::to_underlying(a)]; }

[[nodiscard]] constexpr std::optional<Action> action_from_key(std::string_view key) noexcept {
    for (const ActionMeta& m : kActions) {
        if (key == m.key) return m.action;
    }
    return std::nullopt;
}

// --- Keymap ---------------------------------------------------------------------------------

namespace detail {
constexpr std::array<Bindings, kActionCount> default_bindings() {
    std::array<Bindings, kActionCount> out{};
    for (std::size_t i = 0; i < kActionCount; ++i) {
        for (KeyChord c : kActions[i].defaults) out[i].push_back(c);
    }
    return out;
}
} // namespace detail

struct Keymap {
    std::array<Bindings, kActionCount> bindings = detail::default_bindings();  // indexed by Action

    [[nodiscard]] static constexpr Keymap defaults() noexcept { return Keymap{}; }
    [[nodiscard]] constexpr const Bindings& operator[](Action a) const noexcept { return bindings[std::to_underlying(a)]; }
    [[nodiscard]] constexpr Bindings& operator[](Action a) noexcept { return bindings[std::to_underlying(a)]; }

    // The action (other than `except`) that holds `chord` in a context overlapping `ctx`.
    [[nodiscard]] constexpr std::optional<Action> conflict(KeyChord chord, Ctx ctx,
                                                           std::optional<Action> except = std::nullopt) const noexcept {
        for (const ActionMeta& m : kActions) {
            if (except && m.action == *except) continue;
            if (!contexts_overlap(m.ctx, ctx)) continue;
            for (KeyChord c : bindings[std::to_underlying(m.action)]) {
                if (c == chord) return m.action;
            }
        }
        return std::nullopt;
    }

    friend constexpr bool operator==(const Keymap&, const Keymap&) = default;
};

// No two actions in overlapping contexts share a chord, and no action lists a chord twice.
[[nodiscard]] constexpr bool keymap_conflict_free(const Keymap& k) noexcept {
    for (const ActionMeta& m : kActions) {
        const Bindings& b = k[m.action];
        for (std::size_t i = 0; i < b.size(); ++i) {
            for (std::size_t j = i + 1; j < b.size(); ++j) {
                if (b[i] == b[j]) return false;
            }
            if (k.conflict(b[i], m.ctx, m.action)) return false;
        }
    }
    return true;
}

static_assert(keymap_conflict_free(Keymap::defaults()), "two default keybinds conflict in overlapping contexts");

// --- Display & normalization ------------------------------------------------------------------

struct KeyCapText {
    std::string label;  // "Ctrl", "B", "←", "Space"
    std::string a11y;   // "Control", "B", "Left arrow"
    bool wide{false};   // Space
};
using ChordCaps = compat::inplace_vector<KeyCapText, 5>;

[[nodiscard]] ChordCaps format_chord_caps(KeyChord c);
[[nodiscard]] std::string format_chord(KeyChord c);       // "Ctrl+B": file spelling and hints
[[nodiscard]] std::string chord_a11y(KeyChord c);         // "Control plus B"

// Slint KeyEvent -> chord (§8.6). nullopt for modifier-only or unusable events.
[[nodiscard]] std::optional<KeyChord> normalize_key(std::string_view text, bool ctrl, bool alt, bool shift,
                                                    bool meta) noexcept;

// Name for search: matches "ctrl+b", "space", "f11" (lowercase file spelling).
[[nodiscard]] std::string chord_search_text(KeyChord c);

// --- Dispatcher ---------------------------------------------------------------------------------

class KeyDispatcher {
public:
    KeyDispatcher();
    void rebuild(const Keymap& keymap);  // on load and on every edit
    // Binary search per active context, in resolution order Mini -> Picker | Player -> Global.
    // No allocation, no locks; GUI thread only. Returns nullopt for an auto-repeat of an
    // action without Repeat::Allow.
    [[nodiscard]] std::optional<Action> resolve(KeyChord chord, ContextMask active, bool repeat) const noexcept;

private:
    struct Entry {
        uint32_t packed;
        Action action;
    };
    std::array<std::vector<Entry>, kContextCount> tables_;
};

// Active contexts for the current view (§8.4).
[[nodiscard]] constexpr ContextMask active_contexts(bool player_view, bool mini_active, bool settings_open) noexcept {
    if (settings_open) return ctx_bit(Ctx::Global) | ctx_bit(Ctx::Settings);
    ContextMask m = ctx_bit(Ctx::Global);
    if (player_view) {
        m |= ctx_bit(Ctx::Player);
    } else {
        m |= ctx_bit(Ctx::Picker);
        if (mini_active) m |= ctx_bit(Ctx::Mini);
    }
    return m;
}

} // namespace mpvx
