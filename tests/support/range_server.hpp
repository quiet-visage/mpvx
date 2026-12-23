#pragma once

// A small HTTP/1.1 server on 127.0.0.1 that serves one file in ranges (docs/plugin-system-spec.md
// §13.1). A test can answer any request itself. One connection per request.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mpvx::test {

class RangeServer {
public:
    struct Request {
        std::string path;
        std::map<std::string, std::string, std::less<>> headers;  // lowercase names
    };
    struct Reply {
        int status{200};
        std::vector<std::pair<std::string, std::string>> headers{};
        std::string body{};
        bool reset{false};                      // close the connection without a word
        std::size_t cut{std::string::npos};     // close it after this many bytes of the body
        std::chrono::milliseconds pause{0};     // before every 16 KiB
    };
    // nullopt: serve the file.
    using Handler = std::function<std::optional<Reply>(const Request&)>;

    explicit RangeServer(std::string content, Handler handler = {}) : content_(std::move(content)), handler_(std::move(handler)) {
        listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&a), len) != 0 || ::listen(listener_, 64) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            throw std::runtime_error("range server");
        }
        port_ = ntohs(a.sin_port);
        accept_ = std::jthread([this] { accept_loop(); });
    }
    ~RangeServer() {
        stopping_ = true;
        ::shutdown(listener_, SHUT_RDWR);
        accept_.join();
        ::close(listener_);
        connections_.clear();
    }
    RangeServer(const RangeServer&) = delete;
    RangeServer& operator=(const RangeServer&) = delete;

    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] std::string url(std::string_view path = "/v") const { return std::format("http://127.0.0.1:{}{}", port_, path); }
    [[nodiscard]] std::vector<Request> requests() const {
        std::lock_guard lock(mu_);
        return requests_;
    }
    // What the server does by itself.
    [[nodiscard]] Reply serve(const Request& r) const {
        const auto range = r.headers.find("range");
        std::uint64_t from = 0, to = content_.size();
        if (range != r.headers.end()) {
            const std::string& v = range->second;  // bytes=<from>-<to>
            char* end = nullptr;
            from = std::strtoull(v.c_str() + 6, &end, 10);
            to = std::min<std::uint64_t>(to, std::strtoull(end + 1, nullptr, 10) + 1);
            if (from >= content_.size()) return {416, {}, {}};
            return {206, {{"Content-Range", std::format("bytes {}-{}/{}", from, to - 1, content_.size())}}, content_.substr(from, to - from)};
        }
        return {200, {}, content_};
    }

private:
    void accept_loop() {
        while (!stopping_) {
            const int fd = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) return;
            std::lock_guard lock(mu_);
            connections_.emplace_back([this, fd] { handle(fd); });
        }
    }
    void handle(int fd) {
        std::string text;
        std::array<char, 4096> bytes{};
        while (!text.contains("\r\n\r\n")) {
            const ssize_t n = ::recv(fd, bytes.data(), bytes.size(), 0);
            if (n <= 0) {  // the client changed its mind
                ::close(fd);
                return;
            }
            text.append(bytes.data(), static_cast<std::size_t>(n));
        }
        Request r;
        r.path = text.substr(4, text.find(' ', 4) - 4);
        for (std::size_t at = text.find("\r\n") + 2; at < text.size() && text[at] != '\r';) {
            const std::size_t colon = text.find(':', at), end = text.find("\r\n", at);
            std::string name = text.substr(at, colon - at);
            std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const std::size_t value = text.find_first_not_of(' ', colon + 1);
            r.headers[std::move(name)] = text.substr(value, end - value);
            at = end + 2;
        }
        {
            std::lock_guard lock(mu_);
            requests_.push_back(r);
        }
        auto answer = handler_ ? handler_(r) : std::nullopt;
        if (!answer) answer = serve(r);
        if (!answer->reset) send(fd, *answer);
        ::close(fd);
    }
    void send(int fd, const Reply& r) const {
        std::string head = std::format("HTTP/1.1 {} X\r\nConnection: close\r\nContent-Length: {}\r\n", r.status, r.body.size());
        for (const auto& [name, value] : r.headers) head += name + ": " + value + "\r\n";
        head += "\r\n";
        if (::send(fd, head.data(), head.size(), MSG_NOSIGNAL) < 0) return;
        const std::size_t end = std::min(r.body.size(), r.cut);
        for (std::size_t at = 0; at < end && !stopping_;) {
            if (r.pause.count() > 0) std::this_thread::sleep_for(r.pause);
            const ssize_t n = ::send(fd, r.body.data() + at, std::min<std::size_t>(16u << 10, end - at), MSG_NOSIGNAL);
            if (n <= 0) return;
            at += static_cast<std::size_t>(n);
        }
    }

    std::string content_;
    Handler handler_;
    int listener_{-1}, port_{0};
    std::atomic<bool> stopping_{false};
    mutable std::mutex mu_;
    std::vector<Request> requests_;
    std::vector<std::jthread> connections_;
    std::jthread accept_;
};

} // namespace mpvx::test
