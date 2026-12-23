#include "cloud/loopback.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <utility>

namespace mpvx::cloud::oauth {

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

} // namespace mpvx::cloud::oauth
