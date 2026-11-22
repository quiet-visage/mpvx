#pragma once

// OAuth for Desktop clients (docs/google-drive-spec.md §4.3): PKCE S256, a one-shot loopback
// listener on 127.0.0.1, authorization-code exchange, refresh and revoke.

#include "mpvx/cloud.hpp"

#include <atomic>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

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

// --- Loopback callback parsing (pure; fuzzed as fuzz_oauth_callback, §12.4) ---
struct CallbackIncomplete {};
struct CallbackRejected {};  // wrong method, path or Host: 400, keep listening
struct CallbackResult {
    std::string code;
    std::string state;
    std::string error;
};
using CallbackParse = std::variant<CallbackIncomplete, CallbackRejected, CallbackResult>;
// Parses the raw bytes of one HTTP request received on 127.0.0.1:<port>.
[[nodiscard]] CallbackParse parse_callback_request(std::string_view raw, int port);
[[nodiscard]] std::string percent_decode(std::string_view s);

class LoopbackListener {
public:
    static Result<LoopbackListener> bind();  // 127.0.0.1:0, IPv4 only
    LoopbackListener(LoopbackListener&&) noexcept;
    LoopbackListener& operator=(LoopbackListener&&) noexcept;
    LoopbackListener(const LoopbackListener&) = delete;
    ~LoopbackListener();

    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] std::string redirect_uri() const;
    // Waits for the one valid callback: code + matching state. Other requests get 400 and the
    // wait continues. Fails on timeout, cancel, state mismatch or an ?error= reply.
    Result<std::string> wait_for_code(std::string_view state, int timeout_s, const std::atomic<bool>& cancel);

private:
    LoopbackListener(int fd, int port) : fd_(fd), port_(port) {}
    int fd_{-1};
    int port_{0};
};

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
