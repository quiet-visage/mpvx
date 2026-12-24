#pragma once

// What the user agrees to before a plugin may run (docs/plugin-system-spec.md §7.2, §12.2).

#include "plugin/manifest.hpp"

#include <string>
#include <vector>

namespace mpvx::plugin {

// Everything in the manifest that needs approval: its permissions, and the servers it can make mpvx
// contact or open, which are a way to send data out (H-21). Sorted, as kept in plugins.json.
[[nodiscard]] std::vector<std::string> approval_of(const Manifest& m);
[[nodiscard]] bool covers(const std::vector<std::string>& approved, const std::vector<std::string>& needed);

// One sentence per permission. `added`: not covered by `approved`; with nothing approved so far,
// none is marked.
[[nodiscard]] std::vector<PermissionLine> permission_lines(const Manifest& m, const std::vector<std::string>& approved);

// Folders and programs that `m` would get, although nobody has chosen them for it: `values` has something for such a
// setting that was chosen when it was of another kind, or for an earlier installation. `before`: the version that the
// user has now, or nullptr.
[[nodiscard]] std::vector<PermissionLine> grant_lines(const Manifest& m, const Manifest* before, const PluginSettings& values);

} // namespace mpvx::plugin
