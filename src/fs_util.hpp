#pragma once

// Small file-system helpers shared by mpvx_core (private header).

#include <filesystem>
#include <string_view>

namespace mpvx {

// Atomic, durable replace (docs/configuration-ui-spec.md §7.4): write `<target>.tmp`, fsync it,
// rename it over the target, then fsync the directory, so a crash can never leave a truncated
// file. If `target` is a symlink (dotfile managers), the link's target is replaced and the
// link itself is preserved. Keeps the existing file's permission bits.
// `durable = false` skips both fsyncs: the replace is still atomic and survives a *process*
// crash (the page cache does), but not a power loss. Used for the renderer crash sentinel,
// which is written on every start-up (docs/glass-visual-language-ui-spec.md §3.2).
[[nodiscard]] bool write_file_atomic(const std::filesystem::path& target, std::string_view data,
                                     bool durable = true);

} // namespace mpvx
