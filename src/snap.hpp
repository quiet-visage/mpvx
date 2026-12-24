#pragma once

// Numbers of settings that move in steps: of mpvx's own ones and of those of plugins.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mpvx::schema {

constexpr int decimals_of(double x) noexcept {
    double p = 1.0;
    for (int d = 0; d < 9; ++d, p *= 10.0) {
        const double scaled = x * p;
        const double r = scaled < 0 ? -static_cast<double>(static_cast<int64_t>(-scaled + 0.5))
                                    : static_cast<double>(static_cast<int64_t>(scaled + 0.5));
        const double diff = scaled - r;
        if (diff < 1e-9 && diff > -1e-9) return d;
    }
    return 9;
}

// Clamp to [min, max] and snap to min + k * step, rounded to the step's decimals so that
// 0.25 + 15 * 0.05 is exactly 1.0. Idempotent: snap(snap(v)) == snap(v).
inline double snap(double v, double min, double max, double step) noexcept {
    v = std::clamp(v, min, max);
    if (step > 0.0) {
        const double k = std::round((v - min) / step);
        v = min + k * step;
        const int d = std::max(decimals_of(step), decimals_of(min));
        const double p = std::pow(10.0, d);
        v = std::round(v * p) / p;
        v = std::clamp(v, min, max);
    }
    return v;
}

} // namespace mpvx::schema
