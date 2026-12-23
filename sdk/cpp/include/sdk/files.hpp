#pragma once

// Small files that a program keeps for itself.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx::sdk {

// Replaces `file` completely or not at all, also if the power fails. Only its owner can read it.
// Creates missing folders.
[[nodiscard]] bool write_private_file(const std::filesystem::path& file, std::string_view data);

// nullopt if it can't be read, or is longer than `max`.
[[nodiscard]] std::optional<std::string> read_file(const std::filesystem::path& file, std::size_t max = std::size_t{64} << 20);

} // namespace mpvx::sdk
