#include "cloud/oauth.hpp"

#include "cloud/http.hpp"
#include "cloud/json.hpp"
#include "cloud/wire/oauth.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>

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

// --- Callback parsing ------------------------------------------------------------------------

std::string percent_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hexval(s[i + 1]);
            const int lo = hexval(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

CallbackParse parse_callback_request(std::string_view raw, int port) {
    const auto head_end = raw.find("\r\n\r\n");
    if (head_end == std::string_view::npos) {
        if (raw.size() > 16 * 1024) return CallbackRejected{};
        return CallbackIncomplete{};
    }
    const std::string_view head = raw.substr(0, head_end);
    const auto line_end = head.find("\r\n");
    const std::string_view request_line = head.substr(0, line_end);
    if (!request_line.starts_with("GET ")) return CallbackRejected{};
    const auto sp = request_line.find(' ', 4);
    if (sp == std::string_view::npos || request_line.substr(sp + 1).find("HTTP/1.") != 0) return CallbackRejected{};
    const std::string_view target = request_line.substr(4, sp - 4);
    if (!target.starts_with("/?")) return CallbackRejected{};  // only the redirect path "/"

    // Host must be this listener (no DNS-rebinding page can reach it under another name).
    bool host_ok = false;
    std::string_view headers = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);
    while (!headers.empty()) {
        const auto e = headers.find("\r\n");
        const std::string_view line = headers.substr(0, e);
        headers = e == std::string_view::npos ? std::string_view{} : headers.substr(e + 2);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::string name(line.substr(0, colon));
        for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        while (!value.empty() && value.back() == ' ') value.remove_suffix(1);
        if (name == "host") host_ok = value == std::format("127.0.0.1:{}", port);
    }
    if (!host_ok) return CallbackRejected{};

    CallbackResult r;
    std::string_view query = target.substr(2);
    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view kv = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
        const auto eq = kv.find('=');
        const std::string_view k = kv.substr(0, eq);
        const std::string v = eq == std::string_view::npos ? std::string() : percent_decode(kv.substr(eq + 1));
        if (k == "code") r.code = v;
        else if (k == "state") r.state = v;
        else if (k == "error") r.error = v;
    }
    if (r.code.empty() && r.error.empty()) return CallbackRejected{};
    return r;
}

// --- Listener --------------------------------------------------------------------------------

Result<LoopbackListener> LoopbackListener::bind() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return fail(ErrorCode::Network, "Could not open a local port for sign-in.");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t len = sizeof(addr);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 4) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return fail(ErrorCode::Network, "Could not open a local port for sign-in.");
    }
    return LoopbackListener(fd, ntohs(addr.sin_port));
}

LoopbackListener::LoopbackListener(LoopbackListener&& o) noexcept : fd_(std::exchange(o.fd_, -1)), port_(o.port_) {}
LoopbackListener& LoopbackListener::operator=(LoopbackListener&& o) noexcept {
    if (this != &o) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = std::exchange(o.fd_, -1);
        port_ = o.port_;
    }
    return *this;
}
LoopbackListener::~LoopbackListener() {
    if (fd_ >= 0) ::close(fd_);
}

std::string LoopbackListener::redirect_uri() const { return std::format("http://127.0.0.1:{}", port_); }

namespace {

void send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (n <= 0) return;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
}

void reply(int fd, int status, std::string_view body) {
    send_all(fd, std::format("HTTP/1.1 {} {}\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: {}\r\n"
                             "Connection: close\r\nCache-Control: no-store\r\n\r\n",
                             status, status == 200 ? "OK" : "Bad Request", body.size()));
    send_all(fd, body);
}

constexpr std::string_view kDonePage =
    "<!doctype html><meta charset=utf-8><title>mpvx</title>"
    "<body style=\"font:16px system-ui;margin:4em;text-align:center\">"
    "<h2>mpvx is connected.</h2><p>You can close this tab.</p></body>";
constexpr std::string_view kFailPage =
    "<!doctype html><meta charset=utf-8><title>mpvx</title>"
    "<body style=\"font:16px system-ui;margin:4em;text-align:center\">"
    "<h2>Sign-in was not completed.</h2><p>Return to mpvx to try again.</p></body>";

} // namespace

Result<std::string> LoopbackListener::wait_for_code(std::string_view state, int timeout_s,
                                                    const std::atomic<bool>& cancel) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    while (true) {
        if (cancel.load()) return fail(ErrorCode::Cancelled, "Sign-in cancelled.");
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return fail(ErrorCode::Timeout, "Sign-in timed out. Try again.");
        pollfd pfd{fd_, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(left.count(), 200)));
        if (pr <= 0) continue;
        const int c = ::accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) continue;
        std::string buf;
        CallbackParse parsed = CallbackIncomplete{};
        const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::holds_alternative<CallbackIncomplete>(parsed) && std::chrono::steady_clock::now() < conn_deadline) {
            pollfd cp{c, POLLIN, 0};
            if (::poll(&cp, 1, 200) <= 0) continue;
            char tmp[2048];
            const ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            buf.append(tmp, static_cast<std::size_t>(n));
            parsed = parse_callback_request(buf, port_);
        }
        if (auto* res = std::get_if<CallbackResult>(&parsed)) {
            if (res->state != state) {
                reply(c, 400, kFailPage);
                ::close(c);
                return fail(ErrorCode::Invalid, "Sign-in failed: the reply did not match this request.");
            }
            if (!res->error.empty()) {
                reply(c, 200, kFailPage);
                ::close(c);
                if (res->error == "access_denied" || res->error == "admin_policy_enforced") {
                    return fail(ErrorCode::Invalid, "Google refused the sign-in.", 0, res->error);
                }
                return fail(ErrorCode::Invalid, std::format("Sign-in failed ({}).", res->error), 0, res->error);
            }
            reply(c, 200, kDonePage);
            ::close(c);
            return res->code;
        }
        reply(c, 400, "Bad request");  // anything else: keep waiting for the real callback
        ::close(c);
    }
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
