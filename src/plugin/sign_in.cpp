#include "plugin/sign_in.hpp"

#include "plugin/item_ids.hpp"
#include "plugin/manifest.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <utility>

namespace mpvx::plugin {

using namespace std::chrono_literals;

namespace {

constexpr std::size_t kMaxRequest = 16u << 10;
constexpr std::size_t kMaxUrl = 8u << 10;
constexpr std::size_t kMaxConnections = 8;

[[nodiscard]] int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
[[nodiscard]] std::string decode(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const int hi = i + 2 < s.size() ? hex_value(s[i + 1]) : -1;
        const int lo = i + 2 < s.size() ? hex_value(s[i + 2]) : -1;
        if (s[i] == '%' && hi >= 0 && lo >= 0) {
            out += static_cast<char>(hi * 16 + lo);
            i += 2;
        } else {
            out += s[i] == '+' ? ' ' : s[i];
        }
    }
    return out;
}
// In order; a name can occur twice.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> query_of(std::string_view query) {
    std::vector<std::pair<std::string, std::string>> out;
    while (!query.empty()) {
        const auto end = query.find('&');
        const std::string_view one = query.substr(0, end);
        query.remove_prefix(end == std::string_view::npos ? query.size() : end + 1);
        const auto eq = one.find('=');
        if (!one.empty()) out.emplace_back(decode(one.substr(0, eq)), eq == std::string_view::npos ? std::string() : decode(one.substr(eq + 1)));
    }
    return out;
}

void answer(int fd, bool ok, std::string_view title, std::string_view text) {
    const std::string body = std::format("<!doctype html><meta charset=utf-8><title>mpvx</title><body style=\"font:16px system-ui;margin:4em;text-align:center\"><h2>{}</h2><p>{}</p></body>",
                                         title, text);
    const std::string all = std::format("HTTP/1.1 {}\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: {}\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n{}",
                                        ok ? "200 OK" : "400 Bad Request", body.size(), body);
    (void)::send(fd, all.data(), all.size(), MSG_NOSIGNAL | MSG_DONTWAIT);  // much smaller than the socket's buffer
}

} // namespace

Result<std::string> check_sign_in_url(std::string_view url, const std::vector<std::string>& auth_hosts, std::string_view redirect_uri) {
    Result<std::string> state;
    const auto invalid = [&](std::string why) { state = fail(ErrorCode::InvalidParams, std::format("the sign-in address {}", why)); };
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) {
        invalid("doesn't start with https://");
        return state;
    }
    const std::string_view rest = url.substr(scheme.size());
    const std::string_view host = rest.substr(0, rest.find_first_of("/?#"));
    const bool odd = std::ranges::any_of(url, [](char c) { return static_cast<unsigned char>(c) <= ' ' || static_cast<unsigned char>(c) >= 0x7f || c == '\\'; });
    if (odd || url.size() > kMaxUrl) {
        invalid("isn't valid");
    } else if (!is_host_name(host) || !host_matches(host, auth_hosts)) {
        invalid("isn't on a server in \"auth_hosts\"");
    } else {
        const auto mark = url.find('?');
        const std::string_view query = mark == std::string_view::npos ? std::string_view() : url.substr(mark + 1);
        int states = 0, redirects = 0;
        bool redirect_ok = true;
        for (const auto& [name, value] : query_of(query.substr(0, query.find('#')))) {
            if (name == "state") {
                ++states;
                *state = value;
            } else if (name == "redirect_uri") {
                ++redirects;
                redirect_ok = value == redirect_uri;
            }
        }
        if (states != 1 || state->size() < kMinStateLength) {
            invalid(std::format("needs one \"state\" of at least {} characters", kMinStateLength));
        } else if (redirects != 1 || !redirect_ok) {
            invalid("needs the \"redirect_uri\" from \"auth.begin\"");
        }
    }
    return state;
}

std::variant<Incomplete, Rejected, QueryParams> parse_redirect(std::string_view request, int port) {
    if (request.size() > kMaxRequest) return Rejected{};
    const auto head_end = request.find("\r\n\r\n");
    if (head_end == std::string_view::npos) return Incomplete{};
    std::string_view head = request.substr(0, head_end + 2);  // every line with its end
    const auto take_line = [&head] {
        const auto end = head.find("\r\n");
        const std::string_view line = head.substr(0, end);
        head.remove_prefix(end + 2);
        return line;
    };
    const std::string_view first = take_line();
    if (!first.starts_with("GET /?")) return Rejected{};
    const auto space = first.find(' ', 4);
    if (space == std::string_view::npos || !first.substr(space + 1).starts_with("HTTP/1.")) return Rejected{};

    // A web page that reaches this port under another name sends that name.
    const std::string expected = std::format("127.0.0.1:{}", port);
    int hosts = 0;
    bool host_ok = true;
    while (!head.empty()) {
        const std::string_view line = take_line();
        const auto colon = line.find(':');
        std::string name(line.substr(0, colon));
        std::ranges::transform(name, name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        if (name != "host" || colon == std::string_view::npos) continue;
        ++hosts;
        std::string_view value = line.substr(colon + 1);
        while (value.starts_with(' ')) value.remove_prefix(1);
        while (value.ends_with(' ')) value.remove_suffix(1);
        host_ok = host_ok && value == expected;
    }
    if (hosts != 1 || !host_ok) return Rejected{};
    QueryParams out;
    for (auto& [name, value] : query_of(first.substr(6, space - 6))) out.insert_or_assign(std::move(name), std::move(value));
    if (!out.contains("state") || (!out.contains("code") && !out.contains("error"))) return Rejected{};
    return out;
}

Result<SignIn::Begun> SignIn::begin(const std::string& plugin) {
    Result<Begun> result(std::in_place);
    if (!session_.empty()) {
        result = fail(ErrorCode::NotNow, "A sign-in is running already.", "Finish the other sign-in first.");
        return result;
    }
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(a);
    if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr*>(&a), length) != 0 || ::listen(fd, 4) != 0 || ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &length) != 0) {
        if (fd >= 0) ::close(fd);
        result = fail(ErrorCode::Unavailable, "no local port", "mpvx can't open a port for the sign-in.");
        return result;
    }
    listener_ = fd;
    port_ = ntohs(a.sin_port);
    plugin_ = plugin;
    session_ = random_hex_128();
    timer_ = loop_.at(in(kSignInSession), [this] {
        timer_ = 0;
        finish(fail(ErrorCode::Cancelled, "the sign-in took too long"));
    });
    result->session = session_;
    result->redirect_uri = std::format("http://127.0.0.1:{}", port_);
    return result;
}

void SignIn::open(const std::string& plugin, std::string_view session, const std::string& url, const std::vector<std::string>& auth_hosts,
                  const std::function<void(std::string)>& open_url, Reply reply) {
    if (session_.empty() || plugin != plugin_ || session != session_) return reply(fail(ErrorCode::NotFound, "no such sign-in"));
    if (reply_) return reply(fail(ErrorCode::NotNow, "The page is open already."));
    auto state = check_sign_in_url(url, auth_hosts, std::format("http://127.0.0.1:{}", port_));
    if (!state) return reply(std::unexpected(state.error()));
    state_ = std::move(*state);
    reply_ = std::move(reply);
    loop_.cancel(timer_);
    timer_ = loop_.at(in(kSignInTime), [this] {
        timer_ = 0;
        finish(fail(ErrorCode::Cancelled, "the user didn't finish the sign-in"));
    });
    loop_.watch(listener_, EPOLLIN, [this](std::uint32_t) { accept(); });
    open_url(url);
}

void SignIn::accept() {
    const int fd = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    if (connections_.size() >= kMaxConnections) {
        ::close(fd);
        return;
    }
    connections_[fd].timer = loop_.at(Loop::Clock::now() + 5s, [this, fd] {
        connections_[fd].timer = 0;
        close(fd);
    });
    loop_.watch(fd, EPOLLIN, [this, fd](std::uint32_t) { read(fd); });
}

void SignIn::read(int fd) {
    std::array<char, 4096> bytes{};
    const ssize_t n = ::recv(fd, bytes.data(), bytes.size(), 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) return close(fd);
    std::string& received = connections_[fd].received;
    received.append(bytes.data(), static_cast<std::size_t>(n));
    auto parsed = parse_redirect(received, port_);
    if (std::holds_alternative<Incomplete>(parsed)) return;
    auto* const params = std::get_if<QueryParams>(&parsed);
    if (!params) {
        answer(fd, false, "Bad request", "");
        return close(fd);  // the redirect can still come
    }
    if (params->at("state") != state_) {
        answer(fd, false, "The sign-in failed.", "Return to mpvx to try again.");
        return finish(fail(ErrorCode::Internal, "the redirect has the wrong \"state\"", "The sign-in failed: the answer didn't belong to this request."));
    }
    if (params->contains("error")) {
        answer(fd, true, "The sign-in wasn't completed.", "Return to mpvx to try again.");
    } else {
        answer(fd, true, "Almost done.", "You can close this tab and return to mpvx.");
    }
    finish(std::move(*params));
}

void SignIn::close(int fd) {
    const auto it = connections_.find(fd);
    if (it == connections_.end()) return;
    loop_.cancel(it->second.timer);
    connections_.erase(it);
    loop_.unwatch(fd);
    ::close(fd);
}

void SignIn::end() {
    if (session_.empty()) return;
    loop_.cancel(std::exchange(timer_, 0));
    while (!connections_.empty()) close(connections_.begin()->first);
    if (reply_) loop_.unwatch(listener_);
    ::close(std::exchange(listener_, -1));
    session_.clear();
    state_.clear();
}

void SignIn::finish(Result<QueryParams> r) {
    end();
    if (const Reply reply = std::exchange(reply_, {})) reply(std::move(r));
}

void SignIn::cancel(const std::string& plugin) {
    if (!session_.empty() && plugin == plugin_) finish(fail(ErrorCode::Cancelled, "cancelled"));
}

} // namespace mpvx::plugin
