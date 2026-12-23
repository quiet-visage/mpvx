#pragma once

// Secrets of the user: in the system's keyring, or in a private file where there is none
// (docs/google-drive-spec.md §4.6, docs/plugin-system-spec.md §10.1). They are nowhere else: not in
// config.toml, not in logs. Every call can block. mpvx's own Google Drive uses this too.

#include "sdk/error.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct sd_bus;

namespace mpvx::plugin {

class SecretStore {
public:
    virtual ~SecretStore() = default;
    // NotFound when absent.
    [[nodiscard]] virtual sdk::Result<std::string> get(std::string_view kind, std::string_view key) = 0;
    [[nodiscard]] virtual sdk::Result<void> put(std::string_view kind, std::string_view key, std::string_view secret,
                                                std::string_view label) = 0;
    [[nodiscard]] virtual sdk::Result<void> erase(std::string_view kind, std::string_view key) = 0;
    // The keys of this kind, sorted. The keyring needn't be unlocked for it.
    [[nodiscard]] virtual sdk::Result<std::vector<std::string>> keys(std::string_view kind) = 0;
    struct Item {
        std::string kind, key, secret;
    };
    [[nodiscard]] virtual sdk::Result<std::vector<Item>> list() = 0;  // everything
};

// Created with mode 0600, replaced atomically. Several mpvx windows can use the same file.
class FileSecretStore final : public SecretStore {
public:
    explicit FileSecretStore(std::filesystem::path path) : path_(std::move(path)) {}
    sdk::Result<std::string> get(std::string_view kind, std::string_view key) override;
    sdk::Result<void> put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view label) override;
    sdk::Result<void> erase(std::string_view kind, std::string_view key) override;
    sdk::Result<std::vector<std::string>> keys(std::string_view kind) override;
    sdk::Result<std::vector<Item>> list() override;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    sdk::Result<std::vector<Item>> load();
    // `edit` returns whether it changed anything.
    sdk::Result<void> change(const std::function<bool(std::vector<Item>&)>& edit);
    std::filesystem::path path_;
    std::mutex mu_;
};

// org.freedesktop.Secret.Service over sd-bus. Each call opens its own connection (sd-bus objects
// are not thread-safe) on the calling thread.
class DbusSecretStore final : public SecretStore {
public:
    // Opens a connection; nullptr on failure. Tests pass a peer-to-peer connection to a fake.
    using BusFactory = std::function<sd_bus*()>;
    explicit DbusSecretStore(BusFactory factory = {});

    sdk::Result<std::string> get(std::string_view kind, std::string_view key) override;
    sdk::Result<void> put(std::string_view kind, std::string_view key, std::string_view secret, std::string_view label) override;
    sdk::Result<void> erase(std::string_view kind, std::string_view key) override;
    sdk::Result<std::vector<std::string>> keys(std::string_view kind) override;
    sdk::Result<std::vector<Item>> list() override;

    int prompt_timeout_s{120};  // for the user to unlock the keyring
    std::function<void(bool waiting)> on_unlock_prompt;  // it is shown, or was answered
    std::function<bool()> cancelled;  // ends a call that waits, with Cancelled; asked every 50 ms

private:
    BusFactory factory_;
};

// Whether a keyring runs, or can be started, on the session bus.
[[nodiscard]] bool secret_service_available();

struct OpenedSecretStore {
    std::shared_ptr<SecretStore> store;
    std::shared_ptr<DbusSecretStore> keyring;  // the same one, or nullptr if there is none
};
// `file` is used if there is no keyring, or if `force_file` is set.
[[nodiscard]] OpenedSecretStore open_secret_store(const std::filesystem::path& file, bool force_file);
// Moves what was saved in `file` while there was no keyring into the keyring. The file stays if
// anything couldn't be moved.
void move_secrets(const std::filesystem::path& file, SecretStore& keyring, const std::function<std::string(const SecretStore::Item&)>& label);

} // namespace mpvx::plugin
