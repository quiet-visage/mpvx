// Linux debug switches (docs/android-port-spec.md §5.6): MPVX_<NAME> environment variables.
#if defined(__ANDROID__)
#error "src/platform/linux is not compiled for Android"
#endif

#include "mpvx/platform/debug_flag.hpp"

#include <cctype>
#include <cstdlib>

namespace mpvx::platform {

std::optional<std::string> debug_flag(std::string_view name) {
    std::string var = "MPVX_";
    for (const char c : name) var += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (const char* v = std::getenv(var.c_str())) return std::string(v);
    return std::nullopt;
}

} // namespace mpvx::platform
