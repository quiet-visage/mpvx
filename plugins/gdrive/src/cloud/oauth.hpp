#pragma once

// OAuth for Desktop clients (docs/google-drive-spec.md §4.3): PKCE S256, authorization-code
// exchange, refresh and revoke.

#include "cloud/types.hpp"

#include <string>
#include <string_view>

namespace mpvx::cloud::oauth {

inline constexpr std::string_view kScopeReadonly = "https://www.googleapis.com/auth/drive.readonly";
inline constexpr std::string_view kScopeFile = "https://www.googleapis.com/auth/drive.file";
inline constexpr std::string_view kScopeFull = "https://www.googleapis.com/auth/drive";

[[nodiscard]] std::string base64url(std::string_view bytes);
[[nodiscard]] std::string random_token(std::size_t bytes);  // getrandom(2), base64url
[[nodiscard]] std::string make_verifier();                   // 64 random bytes → 86 chars
[[nodiscard]] std::string challenge_s256(std::string_view verifier);
[[nodiscard]] std::string sha256(std::string_view data);     // raw 32 bytes

struct AuthUrlParams {
    std::string client_id;
    std::string redirect_uri;
    ScopeSet scopes{ScopeSet::ReadAndAppFiles};
    std::string challenge;
    std::string state;
    std::string login_hint;  // only when reconnecting
};
[[nodiscard]] std::string authorization_url(const Endpoints& ep, const AuthUrlParams& p);

// --- Token endpoint ---
struct Tokens {
    std::string access_token;
    int64_t expires_in{0};
    std::string refresh_token;
    std::string scope;  // space-separated granted scopes
};
struct GrantedScopes {
    bool read{false};   // drive.readonly or drive
    bool write{false};  // drive.file or drive
    bool full{false};   // drive
};
[[nodiscard]] GrantedScopes parse_scopes(std::string_view scope);

Result<Tokens> exchange_code(const Endpoints& ep, std::string_view client_id, std::string_view client_secret,
                             std::string_view code, std::string_view verifier, std::string_view redirect_uri);
Result<Tokens> refresh(const Endpoints& ep, std::string_view client_id, std::string_view client_secret,
                       std::string_view refresh_token);
Result<void> revoke(const Endpoints& ep, std::string_view token);

} // namespace mpvx::cloud::oauth
