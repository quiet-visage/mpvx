#include "cloud/oauth.hpp"

#include "cloud/http.hpp"
#include "cloud/json.hpp"
#include "cloud/wire/oauth.hpp"

#include <openssl/evp.h>
#include <sys/random.h>

#include <cerrno>
#include <cstdlib>
#include <format>

namespace mpvx::cloud::oauth {

std::string base64url(std::string_view bytes) {
    static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((bytes.size() * 4 + 2) / 3);
    std::size_t i = 0;
    auto at = [&](std::size_t k) { return static_cast<uint32_t>(static_cast<unsigned char>(bytes[k])); };
    for (; i + 3 <= bytes.size(); i += 3) {
        const uint32_t v = (at(i) << 16) | (at(i + 1) << 8) | at(i + 2);
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
        out += kAlpha[(v >> 6) & 63];
        out += kAlpha[v & 63];
    }
    if (bytes.size() - i == 1) {
        const uint32_t v = at(i) << 16;
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
    } else if (bytes.size() - i == 2) {
        const uint32_t v = (at(i) << 16) | (at(i + 1) << 8);
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
        out += kAlpha[(v >> 6) & 63];
    }
    return out;  // no padding (RFC 7636 §4.2)
}

std::string random_token(std::size_t n) {
    std::string bytes(n, '\0');
    std::size_t got = 0;
    while (got < n) {
        const ssize_t r = ::getrandom(bytes.data() + got, n - got, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            std::abort();  // no secure randomness: never fall back to a weak source
        }
        got += static_cast<std::size_t>(r);
    }
    return base64url(bytes);
}

std::string make_verifier() { return random_token(64); }

std::string sha256(std::string_view data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), md, &len, EVP_sha256(), nullptr);
    return std::string(reinterpret_cast<const char*>(md), len);
}

std::string challenge_s256(std::string_view verifier) { return base64url(sha256(verifier)); }

std::string authorization_url(const Endpoints& ep, const AuthUrlParams& p) {
    const std::string scope = p.scopes == ScopeSet::Full
                                  ? std::string(kScopeFull)
                                  : std::format("{} {}", kScopeReadonly, kScopeFile);
    std::string url = ep.auth + "?" +
                      form_encode({{"client_id", p.client_id},
                                   {"redirect_uri", p.redirect_uri},
                                   {"response_type", "code"},
                                   {"scope", scope},
                                   {"code_challenge", p.challenge},
                                   {"code_challenge_method", "S256"},
                                   {"state", p.state},
                                   {"access_type", "offline"},
                                   // Both: select_account stops silent reuse of the browser's
                                   // signed-in account; consent guarantees a refresh token.
                                   {"prompt", "select_account consent"}});
    if (!p.login_hint.empty()) url += "&login_hint=" + url_escape(p.login_hint);
    return url;
}

// --- Token endpoint --------------------------------------------------------------------------

GrantedScopes parse_scopes(std::string_view scope) {
    GrantedScopes g;
    while (!scope.empty()) {
        const auto sp = scope.find(' ');
        const std::string_view s = scope.substr(0, sp);
        scope = sp == std::string_view::npos ? std::string_view{} : scope.substr(sp + 1);
        if (s == kScopeFull) g.full = g.read = g.write = true;
        else if (s == kScopeReadonly) g.read = true;
        else if (s == kScopeFile) g.write = true;
    }
    return g;
}

namespace {

Result<Tokens> token_call(const Endpoints& ep, std::string body) {
    HttpRequest req;
    req.method = "POST";
    req.url = ep.token;
    req.headers = {"Content-Type: application/x-www-form-urlencoded"};
    req.body = std::move(body);
    req.timeout_ms = 30'000;
    auto r = http_perform(req);
    if (!r) return std::unexpected(r.error());
    if (r->status != 200) {
        Error e = api_error_from(*r);
        if (e.reason == "invalid_grant") {
            e.code = ErrorCode::NeedsSignIn;
        } else if (e.reason == "invalid_client" || e.reason == "unauthorized_client") {
            e.code = ErrorCode::InvalidClient;
            e.message = "Your OAuth client was deleted or its secret changed.";
        } else if (r->status >= 500) {
            e.code = ErrorCode::Network;
        }
        return std::unexpected(e);
    }
    auto t = json::read<wire::TokenResponse>(r->body);
    if (!t) return std::unexpected(t.error());
    if (t->access_token.empty()) return fail(ErrorCode::Parse, "Google sent no access token.");
    return Tokens{t->access_token, t->expires_in, t->refresh_token.value_or(""), t->scope.value_or("")};
}

} // namespace

Result<Tokens> exchange_code(const Endpoints& ep, std::string_view client_id, std::string_view client_secret,
                             std::string_view code, std::string_view verifier, std::string_view redirect_uri) {
    return token_call(ep, form_encode({{"grant_type", "authorization_code"},
                                       {"code", code},
                                       {"code_verifier", verifier},
                                       {"client_id", client_id},
                                       {"client_secret", client_secret},
                                       {"redirect_uri", redirect_uri}}));
}

Result<Tokens> refresh(const Endpoints& ep, std::string_view client_id, std::string_view client_secret,
                       std::string_view refresh_token) {
    return token_call(ep, form_encode({{"grant_type", "refresh_token"},
                                       {"refresh_token", refresh_token},
                                       {"client_id", client_id},
                                       {"client_secret", client_secret}}));
}

Result<void> revoke(const Endpoints& ep, std::string_view token) {
    HttpRequest req;
    req.method = "POST";
    req.url = ep.revoke;
    req.headers = {"Content-Type: application/x-www-form-urlencoded"};
    req.body = form_encode({{"token", token}});  // in the body, never the URL (§10.1)
    req.timeout_ms = 15'000;
    auto r = http_perform(req);
    if (!r) return std::unexpected(r.error());
    if (r->status != 200) return std::unexpected(api_error_from(*r));
    return {};
}

} // namespace mpvx::cloud::oauth
