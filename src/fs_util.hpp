#pragma once

// Small file-system helpers shared by mpvx_core (private header).

#include <filesystem>
#include <string_view>

namespace mpvx {

// Atomic, durable replace (docs/configuration-ui-spec.md §7.4): write `<target>.tmp`, fsync it,
// rename it over the target, then fsync the directory, so a crash can never leave a truncated
// file. If `target` is a symlink (dotfile managers), the link's target is replaced and the
// link itself is preserved. Keeps the existing file's permission bits.
[[nodiscard]] bool write_file_atomic(const std::filesystem::path& target, std::string_view data);

} // namespace mpvx
