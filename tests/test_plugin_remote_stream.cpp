// Videos from the addresses of plugins (docs/plugin-system-spec.md §8, §19.1 "Remote streams").
#include "plugin/http_rules.hpp"
#include "plugin/remote_stream.hpp"
#include "support/range_server.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace mpvx::plugin;
using namespace std::chrono_literals;
using mpvx::test::RangeServer;

namespace {

const std::vector<std::string> kHosts{"video.example.com", "*.cdn.example.com"};

Result<void> check_url(std::string url) { return check_http_source({std::move(url), {}, {}}, kHosts); }
Result<void> check_header(std::string name, std::string value) { return check_http_source({"https://video.example.com/", {{std::move(name), std::move(value)}}, {}}, kHosts); }

std::string pattern(std::size_t n) {
    std::string s(n, '\0');
    std::mt19937 rng(42);
    for (auto& c : s) c = static_cast<char>(rng());
    return s;
}

// A plugin that answers source.renew as the test wants.
struct Plugin {
    std::mutex mu;
    std::vector<RenewRequest> asked;
    std::function<Result<Renewal>(const RenewRequest&)> answer = [](const RenewRequest&) -> Result<Renewal> { return fail(ErrorCode::Unavailable, "no", "Not now."); };

    AskRenewal renew() {
        return [this](const RenewRequest& r, const std::atomic<bool>*) {
            {
                std::lock_guard lock(mu);
                asked.push_back(r);
            }
            return answer(r);
        };
    }
};

RemoteFileOptions options() {
    RemoteFileOptions o;
    o.allow_loopback_http = true;
    o.retry_budget = 3s;
    o.time_scale = 0.01;
    return o;
}
HttpSource source(const RangeServer& s, std::string key = "1") { return {s.url(), {{"X-Key", std::move(key)}}, {}}; }

std::shared_ptr<RemoteFile> file(const RangeServer& s, std::size_t size, Plugin& p, RemoteFileOptions o = options()) {
    return std::make_shared<RemoteFile>("foo://1/file/a", size, source(s), p.renew(), std::move(o));
}

constexpr StreamParams kSmall{64u << 10, 256u << 10, 2, 2};

std::string read_all(RemoteStream& s) {
    std::string out, buf(65536, '\0');
    for (std::int64_t n = 0; (n = s.read(buf.data(), buf.size())) > 0;) out.append(buf.data(), static_cast<std::size_t>(n));
    return out;
}
std::string fetch_all(RemoteFile& f, Result<void>& result) {
    std::string out;
    result = f.fetch(0, f.size(), nullptr, [&](std::string_view chunk) { out.append(chunk); return true; });
    return out;
}

} // namespace

TEST_CASE("HTTP rules: addresses", "[plugin][http]") {
    for (const char* good : {"https://video.example.com/a?b=c&d=%20", "https://video.example.com", "https://VIDEO.example.com:443/", "https://a.b.cdn.example.com/x", "https://video.example.com/a@b:80"}) {
        INFO(good);
        REQUIRE(check_url(good));
    }
    for (const char* bad : {"", "http://video.example.com/", "HTTPS://video.example.com/", "ftp://video.example.com/", "https://", "https:///", "https://evil.com/", "https://cdn.example.com/",
                            "https://video.example.com.evil.com/", "https://video.example.com:444/", "https://video.example.com:0/", "https://user@video.example.com/", "https://video.example.com@evil.com/",
                            "https://user:pw@video.example.com/", "https://@video.example.com/", "https://video.example.com\\@evil.com/", "https://evil.com\\.video.example.com/", "https://127.0.0.1/",
                            "https://[::1]/", "https://2130706433/", "https://0x7f.1/", "https://localhost/", "https://video%2eexample.com/", "https://video.example.com./", "https://video.example.com/a b",
                            "https://video.example.com/\r\nX: y", "https://video.example.com/\xc3\xa9", "https://evil.com#@video.example.com/", "https://evil.com?@video.example.com/", "http://127.0.0.1:80/"}) {
        INFO(bad);
        const auto r = check_url(bad);
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == ErrorCode::InvalidParams);
    }
    const std::string base = "https://video.example.com/";
    REQUIRE(check_url(base + std::string(kMaxHttpUrl - base.size(), 'a')));
    REQUIRE_FALSE(check_url(base + std::string(kMaxHttpUrl - base.size() + 1, 'a')));

    // Only for tests, and only this one address.
    REQUIRE(check_http_source({"http://127.0.0.1:8080/x", {}, {}}, kHosts, true));
    for (const char* bad : {"http://127.0.0.1/", "http://127.0.0.1:80@evil.com/", "http://127.0.0.10:80/", "http://localhost:80/"}) {
        INFO(bad);
        REQUIRE_FALSE(check_http_source({bad, {}, {}}, kHosts, true));
    }
}

TEST_CASE("HTTP rules: headers", "[plugin][http]") {
    REQUIRE(check_header("Authorization", "Bearer x"));
    REQUIRE(check_header("x-!#$%&'*+-.^_`|~9", "a\tb \xc3\xa9"));
    REQUIRE(check_header("X-Empty", ""));
    for (const char* name : {"Range", "range", "HOST", "Content-Length", "Connection", "Accept-Encoding", "Transfer-Encoding", "TE", "Trailer", "Upgrade", "Expect", "Proxy-Authorization", "proxy-x"}) {
        INFO(name);
        REQUIRE_FALSE(check_header(name, "1"));
    }
    for (const char* name : {"", "A B", "A:", "A\r\nRange", "\xc3\xa9"}) REQUIRE_FALSE(check_header(name, "1"));
    for (const char* value : {"a\r\nRange: bytes=0-", "a\n", "\x01", "\x7f"}) {
        const auto r = check_header("X-Key", value);
        REQUIRE_FALSE(r);
        REQUIRE_FALSE(r.error().message.contains("Range"));  // a secret
    }
    REQUIRE_FALSE(check_header("X-Key", std::string("a\0b", 3)));

    HttpSource s{"https://video.example.com/", {}, {}};
    for (std::size_t i = 0; i < kMaxHttpHeaders; ++i) s.headers.emplace_back("X" + std::to_string(i), "1");
    REQUIRE(check_http_source(s, kHosts));
    s.headers.emplace_back("Y", "1");
    REQUIRE_FALSE(check_http_source(s, kHosts));
    s.headers = {{"X", std::string(kMaxHttpHeaderBytes - 1, 'a')}};
    REQUIRE(check_http_source(s, kHosts));
    s.headers[0].second += 'a';
    REQUIRE_FALSE(check_http_source(s, kHosts));
}

TEST_CASE("HTTP: redirects, and who gets the plugin's headers", "[plugin][http]") {
    RangeServer other("other");
    std::string to;
    const RangeServer first("first", [&](const RangeServer::Request& r) -> std::optional<RangeServer::Reply> {
        if (r.path == "/v") return RangeServer::Reply{302, {{"Location", to}}, "moved"};
        if (r.path == "/loop") return RangeServer::Reply{302, {{"Location", "/loop"}}, {}};
        return {};
    });
    const auto get = [&](std::string_view path = "/v") {
        mpvx::sdk::HttpRequest request;
        request.headers = {"X-Own: 1"};
        return http_get({first.url(path), {{"X-Key", "secret"}, {"Authorization", "secret"}, {"X-Empty", ""}}, {}}, kHosts, std::move(request), true);
    };
    to = "/there";  // the same server
    REQUIRE(get()->body == "first");
    REQUIRE(first.requests().back().path == "/there");
    REQUIRE(first.requests().back().headers.at("x-key") == "secret");
    REQUIRE(first.requests().back().headers.at("x-empty").empty());

    to = other.url("/x");  // another port
    REQUIRE(get()->body == "other");
    const auto seen = other.requests().back().headers;
    REQUIRE(seen.contains("x-own"));
    for (const char* name : {"x-key", "authorization", "x-empty"}) REQUIRE_FALSE(seen.contains(name));

    for (const char* refused : {"https://evil.com/", "http://localhost:1/", "file:///etc/passwd", "//evil.com/", "ftp://127.0.0.1/"}) {
        INFO(refused);
        to = refused;
        const auto r = get();
        REQUIRE(r.error().code == mpvx::sdk::ErrorCode::Refused);
    }
    const auto before = first.requests().size();
    REQUIRE(get("/loop").error().code == mpvx::sdk::ErrorCode::Refused);
    REQUIRE(first.requests().size() == before + 1 + kMaxHttpRedirects);
}

TEST_CASE("RemoteStream: a whole file, and seeking", "[plugin][stream]") {
    const std::string content = pattern(1'500'000);
    const RangeServer server(content);
    Plugin plugin;
    {
        RemoteStream s(file(server, content.size(), plugin), kSmall);
        REQUIRE(s.size() == static_cast<std::int64_t>(content.size()));
        REQUIRE(read_all(s) == content);
        const auto sizes = s.window_sizes();
        REQUIRE(sizes.size() >= 4);
        REQUIRE(std::vector(sizes.begin(), sizes.begin() + 3) == std::vector<std::uint64_t>{64u << 10, 128u << 10, 256u << 10});
        REQUIRE(*std::ranges::max_element(sizes) == 256u << 10);
        REQUIRE_FALSE(s.error());
        char b = 0;
        REQUIRE(s.read(&b, 1) == 0);
    }
    RemoteStream s(file(server, content.size(), plugin), kSmall);
    std::string buf(1000, '\0');
    REQUIRE(s.read(buf.data(), 1000) == 1000);
    REQUIRE(buf == content.substr(0, 1000));
    REQUIRE(s.seek(5000) == 5000);
    REQUIRE(s.read(buf.data(), 1000) > 0);
    REQUIRE(buf.substr(0, 100) == content.substr(5000, 100));
    const auto before = static_cast<std::ptrdiff_t>(s.window_sizes().size());
    REQUIRE(s.seek(1'400'000) == 1'400'000);
    REQUIRE(s.read(buf.data(), 1000) > 0);
    REQUIRE(buf.substr(0, 100) == content.substr(1'400'000, 100));
    const auto sizes = s.window_sizes();
    REQUIRE(std::ranges::find(sizes.begin() + before, sizes.end(), 64u << 10) != sizes.end());  // slowly again
    REQUIRE(s.seek(-1) < 0);
    REQUIRE(s.seek(s.size() + 1) < 0);
    REQUIRE(s.seek(s.size()) == s.size());
    REQUIRE(s.read(buf.data(), 10) == 0);
    REQUIRE(plugin.asked.empty());
    for (const auto& r : server.requests()) {
        REQUIRE(r.headers.at("x-key") == "1");
        REQUIRE(r.headers.at("accept-encoding") == "identity");
    }
}

TEST_CASE("RemoteFile: the plugin renews what stopped working", "[plugin][stream]") {
    const std::string content = pattern(300'000);
    std::atomic<int> valid{1};
    const RangeServer server(content, [&](const RangeServer::Request& r) -> std::optional<RangeServer::Reply> {
        if (r.headers.at("x-key") == std::to_string(valid.load())) return {};
        return RangeServer::Reply{403, {{"Retry-After", "2"}}, std::string(10'000, 'e')};
    });
    Plugin plugin;
    plugin.answer = [&](const RenewRequest& r) -> Result<Renewal> {
        if (r.attempt == 1) return Renewal{{}, 5000ms, false};  // first only a pause
        return Renewal{source(server, "2"), {}, false};
    };
    const auto f = file(server, content.size(), plugin);
    Result<void> r;
    REQUIRE(fetch_all(*f, r) == content);
    REQUIRE(r);
    REQUIRE(plugin.asked.empty());

    valid = 2;
    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(fetch_all(*f, r) == content);
    REQUIRE(r);
    REQUIRE(std::chrono::steady_clock::now() - t0 >= 70ms);  // 5 s, then the server's 2 s, at a hundredth
    REQUIRE(plugin.asked.size() == 2);
    REQUIRE(plugin.asked[0].uri == "foo://1/file/a");
    REQUIRE(plugin.asked[0].status == 403);
    REQUIRE(plugin.asked[0].body.size() == kMaxRenewBody);
    REQUIRE(plugin.asked[0].retry_after_s == 2);
    REQUIRE(plugin.asked[0].attempt == 1);
    REQUIRE(plugin.asked[1].attempt == 2);

    // Bytes arrived, so it counts from 1 again.
    valid = 3;
    plugin.answer = [&](const RenewRequest&) -> Result<Renewal> { return Renewal{source(server, "3"), {}, false}; };
    REQUIRE(fetch_all(*f, r) == content);
    REQUIRE(plugin.asked.back().attempt == 1);

    // It never works: 6 times, and the 7th failure is the end.
    valid = 4;
    plugin.asked.clear();
    REQUIRE(fetch_all(*f, r).empty());
    REQUIRE(r.error().code == ErrorCode::Unavailable);
    REQUIRE(r.error().user_message.contains("403"));
    REQUIRE(plugin.asked.size() == 6);
    REQUIRE(plugin.asked.back().attempt == 6);
}

TEST_CASE("RemoteFile: the plugin's error is what the user sees", "[plugin][stream]") {
    const RangeServer server("content", [](const RangeServer::Request&) { return RangeServer::Reply{403, {}, "quota"}; });
    Plugin plugin;
    plugin.answer = [](const RenewRequest&) {
        auto e = fail(ErrorCode::Unavailable, "quota", "The download limit was reached.");
        e.error().action = ErrorAction{"Play anyway", "play-anyway", R"({"id":"a"})"};
        return Result<Renewal>(std::move(e));
    };
    RemoteStream s(file(server, 7, plugin), kSmall);
    char b = 0;
    REQUIRE(s.read(&b, 1) == -1);
    REQUIRE(s.error()->user_message == "The download limit was reached.");
    REQUIRE(s.error()->action->label == "Play anyway");
    REQUIRE(plugin.asked.size() == 1);
    // Seeking tries again.
    REQUIRE(s.seek(0) == 0);
    REQUIRE(s.read(&b, 1) == -1);
    REQUIRE(plugin.asked.size() == 2);
}

TEST_CASE("RemoteFile: network failures are retried without the plugin", "[plugin][stream]") {
    const std::string content = pattern(200'000);
    std::atomic<int> n{0};
    const RangeServer* self = nullptr;
    const RangeServer server(content, [&](const RangeServer::Request& r) -> std::optional<RangeServer::Reply> {
        switch (++n) {
            case 1: return RangeServer::Reply{503, {}, "busy"};
            case 2: return RangeServer::Reply{.reset = true};
            case 3: {  // the connection breaks in the middle
                auto reply = self->serve(r);
                reply.cut = 50'000;
                return reply;
            }
            default: return {};
        }
    });
    self = &server;
    Plugin plugin;
    Result<void> r;
    REQUIRE(fetch_all(*file(server, content.size(), plugin), r) == content);
    REQUIRE(r);
    REQUIRE(plugin.asked.empty());
    REQUIRE(server.requests().back().headers.at("range") == "bytes=50000-199999");  // it goes on from there

    // Nothing works, until the time is up.
    const RangeServer broken("x", [](const RangeServer::Request&) { return RangeServer::Reply{.status = 500}; });
    auto o = options();
    o.retry_budget = 200ms;
    REQUIRE(fetch_all(*file(broken, 1, plugin, o), r).empty());
    REQUIRE(r.error().code == ErrorCode::Unavailable);
    REQUIRE(broken.requests().size() > 2);
}

TEST_CASE("RemoteFile: a file that changed isn't played as if it were the old one", "[plugin][stream]") {
    const std::string content = pattern(100'000);
    Plugin plugin;
    Result<void> r;
    SECTION("another size") {
        const RangeServer server(content);
        (void)fetch_all(*file(server, content.size() - 1, plugin), r);
        REQUIRE(r.error().user_message.contains("changed"));
    }
    SECTION("the server ignores the range") {
        const RangeServer server(content, [&](const RangeServer::Request&) { return RangeServer::Reply{200, {}, content}; });
        const auto f = file(server, content.size(), plugin);
        REQUIRE(fetch_all(*f, r) == content);  // from the start it doesn't matter
        std::string got;
        r = f->fetch(100, 100, nullptr, [&](std::string_view chunk) { got += chunk; return true; });
        REQUIRE(r.error().user_message.contains("changed"));
        REQUIRE(got.empty());
        r = f->fetch(0, 100, nullptr, [&](std::string_view chunk) { got += chunk; return true; });
        REQUIRE(r);
        REQUIRE(got == content.substr(0, 100));
    }
    SECTION("another range") {
        const RangeServer server(content, [&](const RangeServer::Request&) {
            return RangeServer::Reply{206, {{"Content-Range", std::format("bytes 5-104/{}", content.size())}}, content.substr(5, 100)};
        });
        REQUIRE(fetch_all(*file(server, content.size(), plugin), r).empty());
        REQUIRE_FALSE(r);
    }
    SECTION("416 is the end") {
        const RangeServer server(content, [&](const RangeServer::Request&) { return RangeServer::Reply{.status = 416}; });
        RemoteStream s(file(server, content.size(), plugin), kSmall);
        char b = 0;
        REQUIRE(s.read(&b, 1) == 0);
        REQUIRE_FALSE(s.error());
    }
    SECTION("smaller pieces than asked for are fine") {
        const RangeServer server(content, [&](const RangeServer::Request& q) {
            const auto from = std::strtoull(q.headers.at("range").c_str() + 6, nullptr, 10);
            const std::string part = content.substr(from, 30'000);
            return RangeServer::Reply{206, {{"Content-Range", std::format("bytes {}-{}/*", from, from + part.size() - 1)}}, part};
        });
        REQUIRE(fetch_all(*file(server, content.size(), plugin), r) == content);
    }
    REQUIRE(plugin.asked.empty());
}

TEST_CASE("RemoteFile: headers are renewed before they expire, once for both downloads", "[plugin][stream]") {
    const std::string content = pattern(400'000);
    const RangeServer server(content);
    Plugin plugin;
    std::atomic<bool> works{true};
    plugin.answer = [&](const RenewRequest&) -> Result<Renewal> {
        std::this_thread::sleep_for(30ms);
        if (!works) return fail(ErrorCode::Unavailable, "no", "No.");
        return Renewal{source(server, "2"), {}, false};
    };
    auto http = source(server);
    http.expires_in_s = 10;  // half of it, at a hundredth: 50 ms
    const auto f = std::make_shared<RemoteFile>("foo://1/file/a", content.size(), http, plugin.renew(), options());
    Result<void> r;
    REQUIRE(fetch_all(*f, r) == content);
    REQUIRE(plugin.asked.empty());
    std::this_thread::sleep_for(60ms);
    SECTION("in time") {
        std::vector<std::jthread> both;
        std::array<Result<void>, 2> results;
        std::array<std::string, 2> got;
        for (std::size_t i = 0; i < 2; ++i) both.emplace_back([&, i] { got[i] = fetch_all(*f, results[i]); });
        both.clear();
        REQUIRE(results[0]);
        REQUIRE(results[1]);
        REQUIRE(got[0] == content);
        REQUIRE(plugin.asked.size() == 1);
        REQUIRE(plugin.asked[0].status == 0);
        REQUIRE(server.requests().back().headers.at("x-key") == "2");
    }
    SECTION("if that fails, the old ones are used") {
        works = false;
        REQUIRE(fetch_all(*f, r) == content);
        REQUIRE(r);
        REQUIRE(fetch_all(*f, r) == content);
        REQUIRE(plugin.asked.size() == 1);
    }
}

TEST_CASE("RemoteFile: one question at a time, and both downloads use the answer", "[plugin][stream]") {
    const std::string content = pattern(400'000);
    const RangeServer server(content, [&](const RangeServer::Request& q) -> std::optional<RangeServer::Reply> {
        if (q.headers.at("x-key") == "2") return {};
        return RangeServer::Reply{.status = 401};
    });
    Plugin plugin;
    std::atomic<int> now{0}, most{0};
    plugin.answer = [&](const RenewRequest&) -> Result<Renewal> {
        most = std::max(most.load(), ++now);
        std::this_thread::sleep_for(50ms);
        --now;
        return Renewal{source(server, "2"), {}, false};
    };
    const auto f = file(server, content.size(), plugin);
    std::array<Result<void>, 4> results;
    {
        std::vector<std::jthread> all;
        for (auto& r : results) all.emplace_back([&] { (void)fetch_all(*f, r); });
    }
    for (const auto& r : results) REQUIRE(r);
    REQUIRE(most == 1);
    REQUIRE(plugin.asked.size() == 1);
}

TEST_CASE("RemoteFile: while the plugin is down", "[plugin][stream]") {
    const std::string content = pattern(100'000);
    std::atomic<bool> valid{true};
    const RangeServer server(content, [&](const RangeServer::Request& q) -> std::optional<RangeServer::Reply> {
        if (valid || q.headers.at("x-key") == "2") return {};
        return RangeServer::Reply{.status = 401};
    });
    Plugin plugin;
    std::atomic<int> until_back{4};
    plugin.answer = [&](const RenewRequest&) -> Result<Renewal> {
        if (--until_back > 0) return Renewal{{}, {}, true};
        return Renewal{source(server, "2"), {}, false};
    };
    const auto f = file(server, content.size(), plugin);
    Result<void> r;
    REQUIRE(fetch_all(*f, r) == content);  // it isn't needed as long as the headers work
    REQUIRE(plugin.asked.empty());
    valid = false;
    REQUIRE(fetch_all(*f, r) == content);
    REQUIRE(plugin.asked.size() == 4);
    REQUIRE(plugin.asked.back().attempt == 1);  // the others weren't answers
}

TEST_CASE("RemoteStream: a seek doesn't ask the plugin again, and doesn't wait for it without need", "[plugin][stream]") {
    const std::string content = pattern(1'000'000);
    const bool refused = GENERATE(false, true);  // or the headers only end soon
    const RangeServer server(content, [&](const RangeServer::Request& q) -> std::optional<RangeServer::Reply> {
        if (!refused || q.headers.at("x-key") == "2") return {};
        return RangeServer::Reply{.status = 401};
    });
    std::atomic<int> asked{0};
    std::atomic<bool> answered{false};
    const AskRenewal slow = [&](const RenewRequest&, const std::atomic<bool>* cancel) -> Result<Renewal> {
        ++asked;
        for (int i = 0; i < 100 && !*cancel; ++i) std::this_thread::sleep_for(5ms);
        if (*cancel) return fail(ErrorCode::Cancelled, "cancelled");
        answered = true;
        return Renewal{source(server, "2"), {}, false};
    };
    auto http = source(server);
    if (!refused) http.expires_in_s = 2;  // half of it, at a hundredth: 10 ms
    const auto f = std::make_shared<RemoteFile>("foo://1/file/a", content.size(), http, slow, options());
    std::this_thread::sleep_for(20ms);
    RemoteStream s(f, kSmall);
    auto reader = std::async(std::launch::async, [&] {
        char b = 0;
        return s.read(&b, 1);
    });
    REQUIRE(mpvx::test::wait_until([&] { return asked == 1; }));
    for (const std::int64_t to : {900'000, 100'000, 700'000}) REQUIRE(s.seek(to) == to);
    REQUIRE(reader.get() == 1);  // from where the last seek went
    REQUIRE(answered == refused);
    std::string buf(1000, '\0');
    REQUIRE(s.seek(500'000) == 500'000);
    REQUIRE(s.read(buf.data(), buf.size()) > 0);
    REQUIRE(buf.starts_with(content.substr(500'000, 100)));
    REQUIRE(asked == 1);
    REQUIRE_FALSE(s.error());
}

TEST_CASE("RemoteStream: cancel() wakes a reader, also one that waits for the plugin", "[plugin][stream]") {
    const std::string content = pattern(4'000'000);
    const bool asking = GENERATE(false, true);
    const RangeServer* self = nullptr;
    const RangeServer server(content, [&](const RangeServer::Request& q) -> std::optional<RangeServer::Reply> {
        if (asking) return RangeServer::Reply{.status = 401};
        auto reply = self->serve(q);
        reply.pause = 200ms;
        return reply;
    });
    self = &server;
    const AskRenewal slow = [](const RenewRequest&, const std::atomic<bool>* cancel) -> Result<Renewal> {
        for (int i = 0; i < 1000 && !*cancel; ++i) std::this_thread::sleep_for(5ms);
        return fail(ErrorCode::Cancelled, "cancelled");
    };
    RemoteStream s(std::make_shared<RemoteFile>("foo://1/file/a", content.size(), source(server), slow, options()), kSmall);
    auto reader = std::async(std::launch::async, [&] {
        std::string buf(2'000'000, '\0');
        std::int64_t n = 1;
        while (n > 0) n = s.read(buf.data(), buf.size());
        return n;
    });
    std::this_thread::sleep_for(300ms);
    const auto t0 = std::chrono::steady_clock::now();
    s.cancel();
    REQUIRE(reader.wait_for(500ms) == std::future_status::ready);
    REQUIRE(reader.get() == -1);
    REQUIRE(std::chrono::steady_clock::now() - t0 < 200ms);
    REQUIRE(s.error()->code == ErrorCode::Cancelled);
}

TEST_CASE("RemoteFile: reading ends when mpvx quits", "[plugin][stream]") {
    const RangeServer broken("content", [](const RangeServer::Request&) { return RangeServer::Reply{.status = 500}; });
    const auto closing = std::make_shared<std::atomic<bool>>(false);
    auto o = options();
    o.retry_budget = 30s;
    o.time_scale = 1.0;
    o.closing = closing;
    Plugin plugin;
    const auto f = file(broken, 7, plugin, o);
    RemoteRangeReader reader(f);
    auto read = std::async(std::launch::async, [&] {
        std::array<std::byte, 7> bytes{};
        return reader.read_at(0, bytes).has_value();
    });
    REQUIRE(mpvx::test::wait_until([&] { return !broken.requests().empty(); }));
    const auto t0 = std::chrono::steady_clock::now();
    *closing = true;
    REQUIRE_FALSE(read.get());
    REQUIRE(std::chrono::steady_clock::now() - t0 < 2s);
}

TEST_CASE("RemoteRangeReader: random access with a small cache", "[plugin][stream]") {
    const std::string content = pattern(1'000'000);
    const RangeServer server(content);
    Plugin plugin;
    RemoteRangeReader reader(file(server, content.size(), plugin));
    std::array<std::byte, 16> buf{};
    REQUIRE(reader.read_at(500'000, buf) == 16u);
    REQUIRE(std::memcmp(buf.data(), content.data() + 500'000, 16) == 0);
    REQUIRE(reader.read_at(500'016, buf) == 16u);
    REQUIRE(server.requests().size() == 1);
    REQUIRE(reader.read_at(content.size() - 4, buf) == 4u);
    REQUIRE(reader.read_at(content.size(), buf) == 0u);
    REQUIRE(reader.read_at(content.size() + 9, buf) == 0u);
}
