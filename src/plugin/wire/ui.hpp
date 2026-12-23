#pragma once

// What a plugin shows in mpvx (docs/plugin-system-spec.md §10.4).

#include <string>

namespace mpvx::plugin::wire {

struct ToastParams {
    std::string text;
};

} // namespace mpvx::plugin::wire
