#pragma once

// OAuth clients + accounts registry (docs/google-drive-spec.md §4.1, §4.2, §4.5).
// Persisted (without secrets) to $XDG_STATE_HOME/mpvx/cloud-accounts.json.

#include "mpvx/cloud.hpp"

#include <filesystem>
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
[[nodiscard]] bool save_registry(const std::filesystem::path& file, const Registry& r);
[[nodiscard]] std::string serialize_registry(const Registry& r);
[[nodiscard]] Registry parse_registry(std::string_view json);

} // namespace mpvx::cloud
