#pragma once

#include <cstdint>
#include <string>

namespace mpvx {

// Error: syntax error, invalid value or duplicate; the default is kept.
// Warning: value clamped to cfg::range / snapped to its step, or a renamed key (cfg::was).
// Info: unknown key kept in passthrough. The UI counts only Error and Warning (spec §3.6).
enum class Severity : uint8_t { Info, Warning, Error };

struct ConfigProblem {
    uint32_t line{0};    // 1-based
    uint32_t column{0};  // 1-based, counts UTF-8 code points
    std::string key;     // "section.key", or "" for syntax errors outside a key
    std::string message;
    Severity severity{Severity::Error};

    friend bool operator==(const ConfigProblem&, const ConfigProblem&) = default;
};

} // namespace mpvx
