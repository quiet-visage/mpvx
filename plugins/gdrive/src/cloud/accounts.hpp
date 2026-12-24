#pragma once

// OAuth clients + accounts registry (docs/google-drive-spec.md §4.1, §4.2, §4.5).
// Persisted (without secrets) to $XDG_STATE_HOME/mpvx/cloud-accounts.json.

#include "cloud/types.hpp"

#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::cloud {

struct ImportedClient {
    std::string client_id;
    std::string client_secret;
    std::string project_id;
};

// Validates client_secret.json contents (§4.1 Import validation).
[[nodiscard]] Result<ImportedClient> parse_client_secret_json(std::string_view json);
// Validates a manually entered client (Advanced › Enter client ID manually).
[[nodiscard]] Result<ImportedClient> validate_manual_client(std::string_view client_id, std::string_view secret);

struct Registry {
    std::vector<OAuthClient> clients;
    std::vector<Account> accounts;
    std::optional<SaveTarget> default_target;

    [[nodiscard]] OAuthClient* client(std::string_view id);
    [[nodiscard]] OAuthClient* client_by_client_id(std::string_view client_id);
    [[nodiscard]] Account* account(std::string_view id);
    [[nodiscard]] std::string next_client_slug() const;  // "c1", "c2", …
    [[nodiscard]] int accounts_using(std::string_view client) const;
};

// Account state is runtime-only: accounts load as NeedsSignIn until their token checks out.
[[nodiscard]] Registry load_registry(const std::filesystem::path& file);
[[nodiscard]] std::optional<Registry> read_registry(const std::filesystem::path& file);  // nullopt: there is none that can be read
[[nodiscard]] std::string serialize_registry(const Registry& r);
[[nodiscard]] Registry parse_registry(std::string_view json);

// What another mpvx window has changed.
struct RegistryNews {
    bool any{false};
    std::vector<std::string> added, removed;  // accounts
    std::vector<std::string> renewed;         // signed in there again: what is known about their connection is out of date
};
// Makes `mine` what the file says. What isn't in the file stays, such as the states of accounts, and
// so does what Google has said since.
[[nodiscard]] RegistryNews take_over(Registry& mine, Registry theirs);

// The file that all mpvx windows share. Each keeps a copy in memory, so whoever saves that copy as it
// is undoes what the others have changed.
class RegistryFile {
public:
    explicit RegistryFile(std::filesystem::path file) : file_(std::move(file)) {}
    // Takes over what others have changed, then calls `edit` and saves the result. Without `edit`,
    // only the first. `mutex` protects `registry`, and is held during `edit`.
    RegistryNews change(std::mutex& mutex, Registry& registry, const std::function<void(Registry&)>& edit);

private:
    const std::filesystem::path file_;
    std::mutex one_;
    bool unsaved_{false};  // the last change is only in memory, because the file couldn't be written
};

} // namespace mpvx::cloud
