#pragma once

// What mpvx's own Google Drive left behind (docs/plugin-system-spec.md §13.3). Google Drive was a part of
// mpvx before it became a plugin. Before that plugin runs for the first time, it gets a copy of the
// accounts, sign-ins and unfinished transfers. The originals stay, so that an older mpvx still works.
// This can go two releases after the split.

#include "mpvx/plugin.hpp"
#include "plugin/secrets.hpp"

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

// Whether this plugin takes the place of mpvx's own Google Drive. Nobody has reviewed an unlisted one,
// so it must not get the user's sign-ins just because it chose this ID.
[[nodiscard]] bool succeeds_drive(PluginOrigin origin, std::string_view id) noexcept;

struct LegacyDrive {
    std::filesystem::path state, cache;                // mpvx's own folders
    std::filesystem::path plugin_state, plugin_cache;  // the plugin's /state and /cache
};
[[nodiscard]] bool has_legacy_drive(const std::filesystem::path& state);

struct LegacyTransfers {
    bool unfinished{false};  // some would go on by themselves
};
// Blocking. Can be interrupted and repeated: what the plugin has already stays as it is. On an error, a
// text for the user.
[[nodiscard]] std::expected<LegacyTransfers, std::string> copy_legacy_drive(const LegacyDrive& d);

// Where the sign-ins are: in the keyring, and in this file where there was none.
[[nodiscard]] std::vector<Secrets::Adopted> legacy_drive_secrets();
[[nodiscard]] std::filesystem::path legacy_drive_secrets_file(const std::filesystem::path& state);

} // namespace mpvx::plugin
