#pragma once

#include <cstdint>
#include <format>
#include <string>

namespace mpvx {

// "512 B", "12 KB", "340 MB", "1.4 GB", "2.0 TB" (binary units).
[[nodiscard]] inline std::string format_bytes(uint64_t bytes) {
    const double b = static_cast<double>(bytes);
    if (bytes >= (1ULL << 40)) return std::format("{:.1f} TB", b / static_cast<double>(1ULL << 40));
    if (bytes >= (1ULL << 30)) return std::format("{:.1f} GB", b / static_cast<double>(1ULL << 30));
    if (bytes >= (1ULL << 20)) return std::format("{:.0f} MB", b / static_cast<double>(1ULL << 20));
    if (bytes >= (1ULL << 10)) return std::format("{:.0f} KB", b / static_cast<double>(1ULL << 10));
    return std::format("{} B", bytes);
}

} // namespace mpvx
