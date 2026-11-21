#include "mpvx/keymap.hpp"

#include <algorithm>
#include <format>

namespace mpvx {

namespace {

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

struct ModName {
    Mods mod;
    std::string_view label;
    std::string_view a11y;
};
constexpr ModName kModOrder[] = {
    {Mods::Ctrl, "Ctrl", "Control"},
    {Mods::Alt, "Alt", "Alt"},
    {Mods::Shift, "Shift", "Shift"},
    {Mods::Super, "Super", "Super"},
};

// File spelling of the key part, and its keycap label / a11y name.
struct KeyText {
    std::string name;
    std::string label;
    std::string a11y;
    bool wide{false};
};

KeyText key_text(char32_t key) {
    if (detail::is_function_key(key)) {
        const std::string f = std::format("F{}", static_cast<unsigned>(key - keys::F1 + 1));
        return {f, f, f, false};
    }
    for (const auto& k : detail::kNamedKeys) {
        if (k.code == key) return {std::string(k.name), std::string(k.label), std::string(k.a11y), key == keys::Space};
    }
    std::string s;
    if (key >= 'a' && key <= 'z') {
        s.push_back(static_cast<char>(key - 'a' + 'A'));
    } else {
        append_utf8(s, key);
    }
    return {s, s, s, false};
}

constexpr std::array<Ctx, kContextCount> kResolutionOrder = {Ctx::Mini, Ctx::Picker, Ctx::Player, Ctx::Settings,
                                                             Ctx::Global};

} // namespace

ChordCaps format_chord_caps(KeyChord c) {
    ChordCaps caps;
    for (const ModName& m : kModOrder) {
        if (has(c.mods, m.mod)) caps.push_back({std::string(m.label), std::string(m.a11y), false});
    }
    KeyText k = key_text(c.key);
    caps.push_back({std::move(k.label), std::move(k.a11y), k.wide});
    return caps;
}

std::string format_chord(KeyChord c) {
    std::string out;
    for (const ModName& m : kModOrder) {
        if (has(c.mods, m.mod)) {
            out += m.label;
            out += '+';
        }
    }
    out += key_text(c.key).name;
    return out;
}

std::string chord_a11y(KeyChord c) {
    std::string out;
    for (const KeyCapText& cap : format_chord_caps(c)) {
        if (!out.empty()) out += " plus ";
        out += cap.a11y;
    }
    return out;
}

std::string chord_search_text(KeyChord c) {
    std::string s = format_chord(c);
    for (char& ch : s) ch = detail::ascii_lower(ch);
    return s;
}

std::optional<KeyChord> normalize_key(std::string_view text, bool ctrl, bool alt, bool shift, bool meta) noexcept {
    char32_t cp = detail::single_code_point(text);
    if (cp == 0 || detail::is_modifier_code(cp)) return std::nullopt;
    switch (cp) {  // arrow glyphs typed on some layouts read as the arrow keys (as in the file)
        case U'←': cp = keys::Left; break;
        case U'→': cp = keys::Right; break;
        case U'↑': cp = keys::Up; break;
        case U'↓': cp = keys::Down; break;
        default: break;
    }
    if (cp == keys::Backtab) {
        cp = keys::Tab;
        shift = true;
    }
    // Some backends deliver Ctrl+letter as an ASCII control character.
    if (ctrl && cp >= 0x01 && cp <= 0x1a && cp != keys::Backspace && cp != keys::Tab && cp != keys::Enter) {
        cp = U'a' + (cp - 1);
    }
    Mods mods = Mods::None;
    if (ctrl) mods = mods | Mods::Ctrl;
    if (alt) mods = mods | Mods::Alt;
    if (meta) mods = mods | Mods::Super;
    if (detail::is_ascii_letter(cp)) {
        // Shift comes only from the modifier flag, so CapsLock never changes the match.
        cp = static_cast<char32_t>(detail::ascii_lower(static_cast<char>(cp)));
        if (shift) mods = mods | Mods::Shift;
    } else if (detail::is_named_key(cp)) {
        if (shift) mods = mods | Mods::Shift;
    } else if (!detail::is_bindable_character(cp)) {
        return std::nullopt;
    }
    // Other printable characters: the produced character already encodes Shift, and which
    // characters need Shift differs by layout, so Shift is dropped.
    return KeyChord{cp, mods};
}

KeyDispatcher::KeyDispatcher() {
    for (auto& t : tables_) t.reserve(64);
}

void KeyDispatcher::rebuild(const Keymap& keymap) {
    for (auto& t : tables_) t.clear();
    for (const ActionMeta& m : kActions) {
        for (KeyChord c : keymap[m.action]) {
            tables_[std::to_underlying(m.ctx)].push_back({c.packed(), m.action});
        }
    }
    for (auto& t : tables_) {
        std::ranges::sort(t, [](const Entry& a, const Entry& b) { return a.packed < b.packed; });
    }
}

std::optional<Action> KeyDispatcher::resolve(KeyChord chord, ContextMask active, bool repeat) const noexcept {
    const uint32_t key = chord.packed();
    for (Ctx ctx : kResolutionOrder) {
        if ((active & ctx_bit(ctx)) == 0) continue;
        const auto& t = tables_[std::to_underlying(ctx)];
        const auto it = std::ranges::lower_bound(t, key, {}, &Entry::packed);
        if (it == t.end() || it->packed != key) continue;
        if (repeat && action_meta(it->action).repeat != Repeat::Allow) return std::nullopt;
        return it->action;
    }
    return std::nullopt;
}

} // namespace mpvx
