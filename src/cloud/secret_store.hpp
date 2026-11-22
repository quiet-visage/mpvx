#pragma once

// Secret storage (docs/google-drive-spec.md §4.6). Refresh tokens and client secrets live only
// here and in memory — never in config.toml, cloud-accounts.json or logs.
//
// kind: "gdrive-refresh" (key = permissionId) | "gdrive-client-secret" (key = client_id)

#include "mpvx/cloud.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

struct sd_bus;

namespace mpvx::cloud {

inline constexpr std::string_view kSecretRefresh = "gdrive-refresh";
inline constexpr std::string_view kSecretClient = "gdrive-client-secret";

class SecretStore {
public:
    virtual ~SecretStore() = default;
    // NotFound when absent.
    [[nodiscard]] virtual Result<std::string> get(std::string_view kind, std::string_view key) = 0;
    [[nodiscard]] virtual Result<void> put(std::string_view kind, std::string_view key, std::string_view secret,
                                           std::string_view label) = 0;
    [[nodiscard]] virtual Result<void> erase(std::string_view kind, std::string_view key) = 0;
    // Every (kind, key, secret) — used to migrate the file store into the keyring.
    struct Item {
        std::string kind, key, secret;
    };
    [[nodiscard]] virtual Result<std::vector<Item>> list() = 0;
};

// $XDG_STATE_HOME/mpvx/cloud-secrets.json: created O_CREAT|O_EXCL mode 0600, replaced atomically.
class FileSecretStore final : public SecretStore {
public:
    explicit FileSecretStore(std::filesystem::path path) : path_(std::move(path)) {}
    Result<std::string> get(std::string_view kind, std::string_view key) override;
    Result<void> put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view label) override;
    Result<void> erase(std::string_view kind, std::string_view key) override;
    Result<std::vector<Item>> list() override;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    Result<std::vector<Item>> load_locked();
    Result<void> save_locked(const std::vector<Item>& items);
    std::filesystem::path path_;
    std::mutex mu_;
};

// org.freedesktop.Secret.Service over sd-bus. Each call opens its own connection (sd-bus objects
// are not thread-safe, §3.2 invariant 2) on the calling thread.
class DbusSecretStore final : public SecretStore {
public:
    // Opens a connection; nullptr on failure. Tests pass a peer-to-peer connection to a fake.
    using BusFactory = std::function<sd_bus*()>;
    explicit DbusSecretStore(BusFactory factory = {});

    Result<std::string> get(std::string_view kind, std::string_view key) override;
    Result<void> put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view label) override;
    Result<void> erase(std::string_view kind, std::string_view key) override;
    Result<std::vector<Item>> list() override;

    // Seconds to wait for a keyring unlock prompt (§4.6: 2 minutes).
    int prompt_timeout_s{120};
    // Called when an unlock prompt is shown / finished ("Unlock your keyring to continue").
    std::function<void(bool waiting)> on_unlock_prompt;

private:
    BusFactory factory_;
};

// True if org.freedesktop.secrets is owned or activatable on the session bus.
[[nodiscard]] bool secret_service_available();

// Writes `data` to `path` atomically with mode 0600 (tmp created O_EXCL, fsync, rename).
[[nodiscard]] bool write_private_file_atomic(const std::filesystem::path& path, std::string_view data);

// The store to use: the Secret Service when available, else the file (`fallback` = true).
// Migrates file secrets into the keyring once it becomes available, then deletes the file.
std::shared_ptr<SecretStore> open_secret_store(const std::filesystem::path& state_dir, bool force_file, bool& fallback);

} // namespace mpvx::cloud
