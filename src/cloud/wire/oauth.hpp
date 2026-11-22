#pragma once

// OAuth wire DTOs (docs/google-drive-spec.md §4.1, §4.3, §9.2). Member names match the JSON
// exactly; mapping to domain types happens in one place (accounts.cpp, oauth.cpp).

#include <cstdint>
#include <optional>
#include <string>

namespace mpvx::cloud::wire {

struct ClientSecretInner {
    std::string client_id;
    std::string client_secret;
    std::optional<std::string> project_id;
};

// client_secret_*.json from Google Cloud: {"installed": {...}} for Desktop clients.
struct ClientSecretFile {
    std::optional<ClientSecretInner> installed;
    std::optional<ClientSecretInner> web;
};

struct TokenResponse {
    std::string access_token;
    int64_t expires_in{0};
    std::optional<std::string> refresh_token;
    std::optional<std::string> scope;
    std::optional<std::string> token_type;
};

struct OAuthError {
    std::string error;
    std::optional<std::string> error_description;
};

} // namespace mpvx::cloud::wire
