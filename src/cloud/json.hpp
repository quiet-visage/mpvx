#pragma once

// The only header that includes glaze (docs/google-drive-spec.md §9.2). Included only by
// src/cloud/*.cpp, never by another header, so the ~650 MB / 5 s compile cost stays in a few TUs.
//
// Every read goes through json::read (kWireRead: unknown keys ignored, type mismatches rejected).
// A test greps src/cloud for direct glaze read calls.

#include "mpvx/cloud.hpp"

#include <glaze/glaze.hpp>

#include <string>
#include <string_view>

namespace mpvx::cloud::json {

inline constexpr glz::opts kWireRead{.error_on_unknown_keys = false};
inline constexpr glz::opts kWireWrite{};

template <class T>
[[nodiscard]] Result<T> read(std::string_view body) {
    T out{};
    const std::string buf(body);  // glaze wants a null-terminated buffer
    if (auto ec = glz::read<kWireRead>(out, buf)) {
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

} // namespace mpvx::cloud::json
