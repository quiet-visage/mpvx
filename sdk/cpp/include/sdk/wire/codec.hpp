#pragma once

// Between the wire structs and JSON (docs/plugin-system-spec.md §5.6, §27.5). Include it in .cpp
// files only: it brings in glaze.

#include "mpvx/plugin.hpp"
#include "sdk/json.hpp"

#include <format>
#include <map>
#include <meta>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mpvx::plugin::wire {

struct DecodeOpts : sdk::json::StrictOpts {
    constexpr DecodeOpts() : sdk::json::StrictOpts(sdk::json::kStrictRead) { error_on_missing_keys = true; }
};
inline constexpr DecodeOpts kDecode{};
// Absent members are written as null: for events whose members may be null but are always there.
struct NullsOpts : sdk::json::WriteOpts {
    constexpr NullsOpts() { skip_null_members = false; }
};
inline constexpr NullsOpts kWithNulls{};

namespace detail {

template <class T>
inline constexpr bool is_optional = false;
template <class T>
inline constexpr bool is_optional<std::optional<T>> = true;
template <class T>
inline constexpr bool is_vector = false;
template <class T>
inline constexpr bool is_vector<std::vector<T>> = true;
template <class T>
inline constexpr bool is_map = false;
template <class K, class V>
inline constexpr bool is_map<std::map<K, V>> = true;

} // namespace detail

// Whether any string in the message contains U+0000. mpvx hands strings to C interfaces, which
// would see a shorter one (§5.1).
template <class T>
[[nodiscard]] constexpr bool contains_nul(const T& v) {
    if constexpr (std::is_same_v<T, std::string>) {
        return v.contains('\0');
    } else if constexpr (detail::is_optional<T>) {
        return v && contains_nul(*v);
    } else if constexpr (detail::is_vector<T>) {
        for (const auto& x : v) {
            if (contains_nul(x)) return true;
        }
        return false;
    } else if constexpr (detail::is_map<T>) {
        for (const auto& [k, x] : v) {
            if (contains_nul(k) || contains_nul(x)) return true;
        }
        return false;
    } else if constexpr (std::is_same_v<T, glz::raw_json>) {
        return false;  // not read yet
    } else if constexpr (std::is_class_v<T> && std::is_aggregate_v<T>) {
        bool found = false;
        template for (constexpr auto m : std::define_static_array(
                          std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()))) {
            found = found || contains_nul(v.[:m:]);
        }
        return found;
    } else {
        return false;
    }
}

// Reads `params` or a `result`. Members that aren't optional must be there.
template <class T>
[[nodiscard]] Result<T> decode(std::string_view raw) {
    Result<T> out{std::in_place};
    if (raw.empty()) raw = "{}";
    if (const auto ec = sdk::json::read_into<kDecode>(*out, raw)) {
        out = fail(ErrorCode::InvalidParams, std::format("{} at byte {}", glz::format_error(ec.ec), ec.count));
    } else if (contains_nul(*out)) {
        out = fail(ErrorCode::InvalidParams, "a text contains U+0000");
    }
    return out;
}

template <class T>
[[nodiscard]] Json encode(const T& v) {
    return sdk::json::write(v);
}
template <class T>
[[nodiscard]] Json encode_with_nulls(const T& v) {
    Json out;
    (void)glz::write<kWithNulls>(v, out);
    return out;
}

} // namespace mpvx::plugin::wire
