#pragma once

// The only header of mpvx's own that includes glaze (docs/google-drive-spec.md §9.2). Include it in
// .cpp files only: it costs about 700 MB and several seconds of compile time in each.
//
// Every read goes through these functions: unknown keys are ignored, a wrong type is refused.

#include "sdk/error.hpp"

#include <glaze/glaze.hpp>

#include <format>
#include <string>
#include <string_view>

namespace mpvx::sdk::json {

inline constexpr glz::opts kWireRead{.error_on_unknown_keys = false};
// Without this, glaze writes control characters as they are, which isn't valid JSON.
struct WriteOpts : glz::opts {
    bool escape_control_characters = true;
};
inline constexpr WriteOpts kWireWrite{};

// For text from a plugin or its package: also checks what it skips, and refuses anything after
// the value. glaze stops at 256 levels of nesting either way.
struct StrictOpts : glz::opts {
    bool validate_skipped = true;
    bool validate_trailing_whitespace = true;
};
inline constexpr StrictOpts kStrictRead{glz::opts{.error_on_unknown_keys = false}};

template <auto Opts = kWireRead, class T>
[[nodiscard]] glz::error_ctx read_into(T& out, std::string_view body) {
    const std::string buf(body);  // glaze wants a null-terminated buffer
    return glz::read<Opts>(out, buf);
}

template <class T>
[[nodiscard]] Result<T> read(std::string_view body) {
    T out{};
    if (auto ec = read_into(out, body)) {
        // The message names the error and offset only, never payload bytes (tokens, §10.1).
        return fail(ErrorCode::Parse, std::format("json: {} at byte {}", glz::format_error(ec.ec), ec.count));
    }
    return out;
}

template <class T>
[[nodiscard]] std::string write(const T& value) {
    std::string out;
    (void)glz::write<kWireWrite>(value, out);
    return out;
}

} // namespace mpvx::sdk::json
