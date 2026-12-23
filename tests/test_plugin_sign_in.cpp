// The browser part of a sign-in (docs/plugin-system-spec.md §10.2, E-61, E-62).
#include "plugin/loop.hpp"
#include "plugin/sign_in.hpp"
#include "support/test_util.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include <charconv>
#include <chrono>
#include <format>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

using namespace mpvx::plugin;
using namespace std::chrono_literals;

namespace {

const std::vector<std::string> kHosts{"accounts.example.com"};
constexpr std::string_view kState = "0123456789abcdef012345";  // 22 characters

std::string address(std::string_view redirect, std::string_view state = kState, std::string_view more = "") {
    return std::format("https://accounts.example.com/auth?client_id=x&redirect_uri={}&state={}{}", redirect, state, more);
}

// Sends one request to the port and gives the answer.
std::string send_to(int port, const std::string& request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    std::string out;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) {
        (void)::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
        char buf[4096];
        for (ssize_t n = 0; (n = ::recv(fd, buf, sizeof(buf), 0)) > 0;) out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}
std::string get(int port, std::string_view target) { return std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n\r\n", target, port); }

// SignIn belongs to the loop's thread.
struct World {
    Loop loop;
    std::unique_ptr<SignIn> sign_in;
    std::vector<std::string> opened;

    explicit World(double time_scale = 1.0) { on_loop([&] { sign_in = std::make_unique<SignIn>(loop, time_scale); }); }
    ~World() { on_loop([&] { sign_in.reset(); }); }
    template <class F>
    std::invoke_result_t<F> on_loop(F f) {
        std::promise<std::invoke_result_t<F>> p;
        auto result = p.get_future();
        loop.post([&] {
            if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
                f();
                p.set_value();
            } else {
                p.set_value(f());
            }
        });
        return result.get();
    }
    Result<SignIn::Begun> begin(const std::string& plugin) {
        return on_loop([&] { return sign_in->begin(plugin); });
    }
    std::future<Result<QueryParams>> open(const std::string& plugin, const std::string& session, const std::string& url) {
        auto p = std::make_shared<std::promise<Result<QueryParams>>>();
        auto result = p->get_future();
        on_loop([&] { sign_in->open(plugin, session, url, kHosts, [&](std::string u) { opened.push_back(std::move(u)); }, [p](Result<QueryParams> r) { p->set_value(std::move(r)); }); });
        return result;
    }
};
int port_of(const SignIn::Begun& b) {
    int port = 0;
    const std::string_view digits = std::string_view(b.redirect_uri).substr(b.redirect_uri.rfind(':') + 1);
    std::from_chars(digits.data(), digits.data() + digits.size(), port);
    return port;
}

} // namespace

TEST_CASE("Sign-in: which pages the browser may open", "[plugin][sign-in]") {
    const std::string redirect = "http://127.0.0.1:4711";
    REQUIRE(check_sign_in_url(address(redirect), kHosts, redirect) == std::string(kState));
    REQUIRE(check_sign_in_url(address("http%3A%2F%2F127.0.0.1%3A4711"), kHosts, redirect) == std::string(kState));
    for (const std::string& bad : {
             address(redirect, "short"),
             address(redirect, kState, std::format("&state={}", kState)),               // two
             address("http://127.0.0.1:4712"),                                          // another port
             address(redirect, kState, "&redirect_uri=http://127.0.0.1:4711"),          // two
             std::format("https://accounts.example.com/auth?redirect_uri={}", redirect),  // no state
             std::format("https://accounts.example.com/auth?redirect_uri={}#state={}", redirect, kState),
             "http" + address(redirect).substr(5),
             "https://evil.example.org/auth" + address(redirect).substr(33),
             "https://accounts.example.com@evil.example.org/" + address(redirect).substr(33),
             "https://accounts.example.com:444/auth" + address(redirect).substr(33),
             address(redirect) + "&x=a b",
             address(redirect) + "&x=" + std::string(9000, 'a'),
         }) {
        INFO(bad.substr(0, 200));
        REQUIRE(check_sign_in_url(bad, kHosts, redirect).error().code == ErrorCode::InvalidParams);
    }
}

TEST_CASE("Sign-in: what counts as the redirect", "[plugin][sign-in]") {
    const auto parsed = [](const std::string& request) { return parse_redirect(request, 80); };
    const auto ok = parsed(get(80, "/?state=a%20b&code=x+y%2F&scope="));
    REQUIRE(std::holds_alternative<QueryParams>(ok));
    REQUIRE(std::get<QueryParams>(ok) == QueryParams{{"state", "a b"}, {"code", "x y/"}, {"scope", ""}});
    REQUIRE(std::holds_alternative<QueryParams>(parsed(get(80, "/?state=s&error=access_denied"))));

    const std::string whole = get(80, "/?state=s&code=c");
    for (std::size_t n = 0; n < whole.size(); ++n) REQUIRE(std::holds_alternative<Incomplete>(parsed(whole.substr(0, n))));
    for (const std::string& bad : {
             get(81, "/?state=s&code=c"),  // the port in Host
             get(80, "/other?state=s&code=c"),
             get(80, "/favicon.ico"),
             get(80, "/?state=s"),
             get(80, "/?code=c"),
             std::string("GET /?state=s&code=c HTTP/1.1\r\n\r\n"),
             std::string("GET /?state=s&code=c HTTP/1.1\r\nHost: evil.example.org\r\n\r\n"),
             std::string("GET /?state=s&code=c HTTP/1.1\r\nHost: 127.0.0.1:80\r\nHost: evil.example.org\r\n\r\n"),
             std::string("POST /?state=s&code=c HTTP/1.1\r\nHost: 127.0.0.1:80\r\n\r\n"),
             std::string(17u << 10, 'x'),
         }) {
        INFO(bad.substr(0, 100));
        REQUIRE(std::holds_alternative<Rejected>(parsed(bad)));
    }
}

TEST_CASE("Sign-in: the redirect arrives, one sign-in at a time", "[plugin][sign-in]") {
    World w;
    const auto begun = w.begin("foo");
    REQUIRE(begun);
    REQUIRE(w.begin("foo").error().code == ErrorCode::NotNow);
    REQUIRE(w.begin("bar").error().code == ErrorCode::NotNow);  // E-62
    REQUIRE(w.open("bar", begun->session, address(begun->redirect_uri)).get().error().code == ErrorCode::NotFound);
    REQUIRE(w.open("foo", "other", address(begun->redirect_uri)).get().error().code == ErrorCode::NotFound);
    REQUIRE(w.open("foo", begun->session, address("http://127.0.0.1:1")).get().error().code == ErrorCode::InvalidParams);
    REQUIRE(w.opened.empty());  // E-61

    auto answer = w.open("foo", begun->session, address(begun->redirect_uri));
    REQUIRE(w.opened == std::vector<std::string>{address(begun->redirect_uri)});
    const int port = port_of(*begun);
    REQUIRE(send_to(port, get(port, "/favicon.ico")).starts_with("HTTP/1.1 400"));  // and it goes on
    REQUIRE(answer.wait_for(50ms) == std::future_status::timeout);
    REQUIRE(send_to(port, get(port, std::format("/?state={}&code=abc", kState))).starts_with("HTTP/1.1 200"));
    const auto params = answer.get();
    REQUIRE(params);
    REQUIRE(params->at("code") == "abc");
    REQUIRE(send_to(port, get(port, "/?state=a&code=b")).empty());  // nobody listens any more
    REQUIRE(w.begin("bar"));
}

TEST_CASE("Sign-in: refused, a wrong state, cancelled and too late", "[plugin][sign-in]") {
    {
        World w;
        const auto begun = w.begin("foo");
        auto answer = w.open("foo", begun->session, address(begun->redirect_uri));
        const int port = port_of(*begun);
        (void)send_to(port, get(port, std::format("/?state={}&error=access_denied", kState)));
        REQUIRE(answer.get()->at("error") == "access_denied");
    }
    {
        World w;
        const auto begun = w.begin("foo");
        auto answer = w.open("foo", begun->session, address(begun->redirect_uri));
        const int port = port_of(*begun);
        REQUIRE(send_to(port, get(port, "/?state=wrong&code=abc")).starts_with("HTTP/1.1 400"));
        REQUIRE(answer.get().error().code == ErrorCode::Internal);
        REQUIRE(w.begin("foo"));
    }
    {
        World w;
        const auto begun = w.begin("foo");
        auto answer = w.open("foo", begun->session, address(begun->redirect_uri));
        w.on_loop([&] { w.sign_in->cancel("bar"); });
        REQUIRE(answer.wait_for(20ms) == std::future_status::timeout);
        w.on_loop([&] { w.sign_in->cancel("foo"); });
        REQUIRE(answer.get().error().code == ErrorCode::Cancelled);
    }
    {
        World w(0.0005);  // 5 minutes are 150 ms
        const auto begun = w.begin("foo");
        REQUIRE(w.open("foo", begun->session, address(begun->redirect_uri)).get().error().code == ErrorCode::Cancelled);
    }
}
