// OAuth: PKCE, loopback listener, authorization URL (docs/google-drive-spec.md §4.3, §12.1).
#include "cloud/loopback.hpp"
#include "cloud/oauth.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <thread>

using namespace mpvx::cloud;

namespace {

std::string http_get(int port, const std::string& raw) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    std::string reply;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        ::send(fd, raw.data(), raw.size(), MSG_NOSIGNAL);
        char buf[1024];
        ssize_t n;
        while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) reply.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return reply;
}

} // namespace

TEST_CASE("PKCE matches the RFC 7636 Appendix B vector", "[cloud][oauth]") {
    REQUIRE(oauth::challenge_s256("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
    for (int i = 0; i < 20; ++i) {
        const std::string v = oauth::make_verifier();
        REQUIRE(v.size() >= 43);
        REQUIRE(v.size() <= 128);
        REQUIRE(v.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~") == std::string::npos);
    }
    REQUIRE(oauth::make_verifier() != oauth::make_verifier());
    REQUIRE(oauth::base64url("") == "");
    REQUIRE(oauth::base64url("f") == "Zg");
    REQUIRE(oauth::base64url("fo") == "Zm8");
    REQUIRE(oauth::base64url("foo") == "Zm9v");
    REQUIRE(oauth::base64url("\xfb\xff") == "-_8");
}

TEST_CASE("Authorization URL carries every required parameter", "[cloud][oauth]") {
    Endpoints ep;
    const std::string url = oauth::authorization_url(ep, {"cid.apps.googleusercontent.com", "http://127.0.0.1:5555",
                                                          ScopeSet::ReadAndAppFiles, "CHAL", "STATE", "me@example.com"});
    REQUIRE(url.starts_with("https://accounts.google.com/o/oauth2/v2/auth?"));
    for (const char* part : {"client_id=cid.apps.googleusercontent.com", "redirect_uri=http%3A%2F%2F127.0.0.1%3A5555",
                             "response_type=code", "code_challenge=CHAL", "code_challenge_method=S256", "state=STATE",
                             "access_type=offline", "prompt=select_account%20consent", "login_hint=me%40example.com",
                             "drive.readonly", "drive.file"}) {
        INFO(part);
        REQUIRE(url.find(part) != std::string::npos);
    }
    const std::string full = oauth::authorization_url(ep, {"c", "r", ScopeSet::Full, "x", "y", ""});
    REQUIRE(full.find("auth%2Fdrive&") != std::string::npos);
    REQUIRE(full.find("login_hint") == std::string::npos);
}

TEST_CASE("Granted scopes are read from the token response", "[cloud][oauth]") {
    auto g = oauth::parse_scopes("https://www.googleapis.com/auth/drive.file https://www.googleapis.com/auth/drive.readonly");
    REQUIRE(g.read);
    REQUIRE(g.write);
    REQUIRE_FALSE(g.full);
    auto r = oauth::parse_scopes("https://www.googleapis.com/auth/drive.readonly openid");
    REQUIRE(r.read);
    REQUIRE_FALSE(r.write);
    REQUIRE(oauth::parse_scopes("https://www.googleapis.com/auth/drive").full);
    REQUIRE_FALSE(oauth::parse_scopes("").read);
}

TEST_CASE("Callback parsing accepts only the redirect", "[cloud][oauth]") {
    using namespace oauth;
    auto ok = parse_callback_request("GET /?code=4%2F0Ab&state=xyz HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n", 4000);
    REQUIRE(std::holds_alternative<CallbackResult>(ok));
    REQUIRE(std::get<CallbackResult>(ok).code == "4/0Ab");
    REQUIRE(std::get<CallbackResult>(ok).state == "xyz");
    REQUIRE(std::holds_alternative<CallbackIncomplete>(parse_callback_request("GET /?code=1", 4000)));
    REQUIRE(std::holds_alternative<CallbackRejected>(parse_callback_request("POST /?code=1&state=s HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n", 4000)));
    REQUIRE(std::holds_alternative<CallbackRejected>(parse_callback_request("GET /other?code=1 HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n", 4000)));
    REQUIRE(std::holds_alternative<CallbackRejected>(parse_callback_request("GET /?code=1&state=s HTTP/1.1\r\nHost: evil.com\r\n\r\n", 4000)));
    REQUIRE(std::holds_alternative<CallbackRejected>(parse_callback_request("GET /?code=1&state=s HTTP/1.1\r\n\r\n", 4000)));
    REQUIRE(std::holds_alternative<CallbackRejected>(parse_callback_request("GET /favicon.ico HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n", 4000)));
    auto err = parse_callback_request("GET /?error=access_denied&state=s HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n", 4000);
    REQUIRE(std::get<CallbackResult>(err).error == "access_denied");
}

TEST_CASE("Loopback listener: wrong requests get 400, the real callback wins", "[cloud][oauth]") {
    auto l = oauth::LoopbackListener::bind();
    REQUIRE(l);
    const int port = l->port();
    REQUIRE(port > 0);
    REQUIRE(l->redirect_uri() == std::format("http://127.0.0.1:{}", port));
    std::atomic<bool> cancel{false};
    std::string bad_reply;
    std::thread client([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        bad_reply = http_get(port, std::format("GET /favicon.ico HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n\r\n", port));
        (void)http_get(port, std::format("GET /?code=C1&state=S HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n\r\n", port));
    });
    auto code = l->wait_for_code("S", 10, cancel);
    client.join();
    REQUIRE(code);
    REQUIRE(*code == "C1");
    REQUIRE(bad_reply.starts_with("HTTP/1.1 400"));
}

TEST_CASE("Loopback listener: state mismatch, timeout and cancel", "[cloud][oauth]") {
    std::atomic<bool> cancel{false};
    {
        auto l = oauth::LoopbackListener::bind();
        const int port = l->port();
        std::thread client([port] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            (void)http_get(port, std::format("GET /?code=C&state=WRONG HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n\r\n", port));
        });
        auto r = l->wait_for_code("S", 10, cancel);
        client.join();
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == ErrorCode::Invalid);
    }
    {
        auto l = oauth::LoopbackListener::bind();
        auto r = l->wait_for_code("S", 1, cancel);
        REQUIRE(r.error().code == ErrorCode::Timeout);
    }
    {
        auto l = oauth::LoopbackListener::bind();
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            cancel.store(true);
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto r = l->wait_for_code("S", 60, cancel);
        canceller.join();
        REQUIRE(r.error().code == ErrorCode::Cancelled);
        REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
    }
}
