#pragma once

// Refresh tokens and client secrets of Google accounts (docs/google-drive-spec.md §4.6). The store
// itself is shared with the plugins.
//
// kind: "gdrive-refresh" (key = permissionId) | "gdrive-client-secret" (key = client_id)

#include "mpvx/cloud.hpp"
#include "plugin/secret_store.hpp"

#include <filesystem>
#include <format>
#include <memory>
#include <string_view>

namespace mpvx::cloud {

using plugin::DbusSecretStore;
using plugin::FileSecretStore;
using plugin::SecretStore;

inline constexpr std::string_view kSecretRefresh = "gdrive-refresh";
inline constexpr std::string_view kSecretClient = "gdrive-client-secret";

// The store to use: the keyring when available, else the file (`fallback` = true). Migrates file
// secrets into the keyring once it becomes available, then deletes the file.
[[nodiscard]] inline std::shared_ptr<SecretStore> open_secret_store(const std::filesystem::path& state_dir, bool force_file, bool& fallback) {
    const std::filesystem::path file = state_dir / "cloud-secrets.json";
    const plugin::OpenedSecretStore opened = plugin::open_secret_store(file, force_file);
    fallback = !opened.keyring;
    if (opened.keyring) {
        plugin::move_secrets(file, *opened.keyring, [](const SecretStore::Item& it) { return std::format("mpvx: Google Drive ({})", it.key); });
    }
    return opened.store;
}

} // namespace mpvx::cloud
