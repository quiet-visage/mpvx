#pragma once

// C++26 static reflection utilities (docs/configuration-ui-spec.md §7.3, §7.5).
//
// GCC note: std::meta::type_of(annotation) yields `const T`, so annotation lookups always
// compare remove_cvref(type_of(a)) against ^^T. annotation_of<T>() is the one place that
// does this; use it instead of comparing annotation types by hand.

#include <meta>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace mpvx::cfg {

// Annotation values must be structural types, so strings are stored as pointers to
// static storage created by std::define_static_string (§2.1).
struct text {
    const char* v;
    consteval text(std::string_view s) : v(std::define_static_string(s)) {}
};
struct label : text { using text::text; };
struct help : text { using text::text; };
struct unit : text { using text::text; };
struct name : text { using text::text; };  // file spelling override: AutoSafe -> "auto-safe"
struct was : text { using text::text; };   // migration alias: old "section.key"
struct placeholder : text { using text::text; };  // hint shown in an empty Text input
struct group : text { using text::text; };        // sub-heading a row is listed under on its page
struct range {
    double min;
    double max;
    double step;
};
// Extra check for a string field (Text kind). Returns false and sets `msg` to reject a value.
// Function pointers are structural, so this can be an annotation value.
struct validate {
    bool (*fn)(std::string_view value, std::string& msg);
};
struct languages {};  // vector<string> of ISO 639 codes -> LanguageList
struct roots {};      // vector<string> of library root URIs (local paths, gdrive://) -> RootList
struct danger {};
struct state {};      // persisted to state.toml, never shown in Settings
struct custom {};     // section member with its own codec (e.g. [keybinds]); skipped by the field walk
struct action {      // member type for a Settings button (never stored in the file)
    friend constexpr bool operator==(action, action) = default;
};
// Platforms a field exists on (docs/android-port-spec.md §3.4); default: all. Elsewhere the field
// is neither shown in Settings nor read from or written to config.toml (a key already in the
// file is kept as is), and the member keeps its default.
struct platforms {
    bool desktop = true;
    bool android = true;
};
inline constexpr platforms android_only{.desktop = false, .android = true};
inline constexpr platforms desktop_only{.desktop = true, .android = false};

} // namespace mpvx::cfg

namespace mpvx {

// --- Annotation access -------------------------------------------------------------------

template <typename T>
consteval std::optional<T> annotation_of(std::meta::info r) {
    for (std::meta::info a : std::meta::annotations_of(r)) {
        if (std::meta::remove_cvref(std::meta::type_of(a)) == ^^T) {
            return std::meta::extract<T>(a);
        }
    }
    return std::nullopt;
}

template <typename T>
consteval bool has_annotation(std::meta::info r) {
    return annotation_of<T>(r).has_value();
}

// --- Names ------------------------------------------------------------------------------

// "CycleAudioTrack" -> "cycle_audio_track", "R16_9" -> "r16_9".
consteval const char* snake_case(std::string_view id) {
    std::string out;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        if (c >= 'A' && c <= 'Z') {
            if (i > 0 && id[i - 1] != '_') out.push_back('_');
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return std::define_static_string(out);
}

// File / display spelling of an enumerator: its cfg::name annotation, else its identifier.
consteval const char* enumerator_file_name(std::meta::info e) {
    if (auto n = annotation_of<cfg::name>(e)) return n->v;
    return std::define_static_string(std::meta::identifier_of(e));
}

// --- Enums ------------------------------------------------------------------------------

template <typename E>
    requires std::is_enum_v<E>
consteval std::size_t enum_count() {
    return std::meta::enumerators_of(^^E).size();
}

template <typename E>
    requires std::is_enum_v<E>
constexpr std::string_view enum_name(E e) noexcept {
    template for (constexpr std::meta::info en : std::define_static_array(std::meta::enumerators_of(^^E))) {
        if (e == [:en:]) {
            constexpr const char* n = enumerator_file_name(en);
            return n;
        }
    }
    return {};
}

// Index of an enumerator in declaration order (0..enum_count-1), or enum_count if invalid.
template <typename E>
    requires std::is_enum_v<E>
constexpr std::size_t enum_index(E e) noexcept {
    std::size_t i = 0;
    template for (constexpr std::meta::info en : std::define_static_array(std::meta::enumerators_of(^^E))) {
        if (e == [:en:]) return i;
        ++i;
    }
    return enum_count<E>();
}

template <typename E>
    requires std::is_enum_v<E>
constexpr std::optional<E> enum_from_index(std::size_t index) noexcept {
    std::size_t i = 0;
    template for (constexpr std::meta::info en : std::define_static_array(std::meta::enumerators_of(^^E))) {
        if (i == index) return [:en:];
        ++i;
    }
    return std::nullopt;
}

// Accepts the cfg::name spelling and the identifier (both case-sensitive).
template <typename E>
    requires std::is_enum_v<E>
constexpr std::optional<E> enum_from_name(std::string_view s) noexcept {
    template for (constexpr std::meta::info en : std::define_static_array(std::meta::enumerators_of(^^E))) {
        constexpr std::string_view file = enumerator_file_name(en);
        constexpr std::string_view ident = std::meta::identifier_of(en);
        if (s == file || s == ident) return [:en:];
    }
    return std::nullopt;
}

// True if E is declared with a value for every enumerator in declaration order 0..n-1.
template <typename E>
    requires std::is_enum_v<E>
constexpr bool enum_valid(E e) noexcept {
    return enum_index(e) < enum_count<E>();
}

namespace detail {

consteval bool enum_name_sets_match(std::meta::info a, std::meta::info b) {
    auto ea = std::meta::enumerators_of(a);
    auto eb = std::meta::enumerators_of(b);
    if (ea.size() != eb.size()) return false;
    for (std::meta::info x : ea) {
        bool found = false;
        for (std::meta::info y : eb) {
            if (std::meta::identifier_of(x) == std::meta::identifier_of(y)) found = true;
        }
        if (!found) return false;
    }
    return true;
}

consteval std::meta::info find_enumerator(std::meta::info e, std::string_view id) {
    for (std::meta::info x : std::meta::enumerators_of(e)) {
        if (std::meta::identifier_of(x) == id) return x;
    }
    return std::meta::info{};
}

} // namespace detail

// Cast between two enums with identical enumerator names (e.g. mpvx::LoopMode <-> Slint
// LoopMode). Fails to compile if the name sets differ, so the two can never drift.
template <typename To, typename From>
    requires std::is_enum_v<To> && std::is_enum_v<From>
constexpr To enum_cast(From f) noexcept {
    static_assert(detail::enum_name_sets_match(^^From, ^^To),
                  "enum_cast: enumerator names differ between the two enums");
    template for (constexpr std::meta::info x : std::define_static_array(std::meta::enumerators_of(^^From))) {
        if (f == [:x:]) {
            constexpr std::meta::info y = detail::find_enumerator(^^To, std::meta::identifier_of(x));
            return [:y:];
        }
    }
    return To{};
}

} // namespace mpvx
