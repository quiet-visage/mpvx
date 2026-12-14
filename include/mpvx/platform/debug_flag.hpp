#pragma once
// Port: developer switches (docs/android-port-spec.md §5.6, C15).
// linux: environment variable MPVX_<NAME> (upper case)  android: system property debug.mpvx.<name>
// (set with `task android:prop`). `name` is lower_snake_case, e.g. "debug_snapshot".

#include <optional>
#include <string>
#include <string_view>

namespace mpvx::platform {

// The switch's value, or nullopt when it is not set. An empty value counts as set on Linux
// (`MPVX_X= mpvx`) and as unset on Android (system properties cannot hold an empty string).
[[nodiscard]] std::optional<std::string> debug_flag(std::string_view name);

} // namespace mpvx::platform
