// TokenProvider (docs/google-drive-spec.md §4.4, §12.1).
#include "cloud/token_provider.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <thread>
#include <vector>

using namespace mpvx::cloud;

TEST_CASE("50 concurrent callers cause exactly one refresh", "[gdrive][token]") {
    std::atomic<int> calls{0};
    TokenProvider tp([&]() -> Result<std::pair<std::string, int64_t>> {
        ++calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return std::pair{std::string("tok"), int64_t{3600}};
    });
    std::vector<std::thread> threads;
    std::atomic<int> ok{0};
    for (int i = 0; i < 50; ++i) {
        threads.emplace_back([&] {
            if (auto t = tp.access_token(); t && *t == "tok") ++ok;
        });
    }
    for (auto& t : threads) t.join();
    REQUIRE(calls == 1);
    REQUIRE(ok == 50);
    REQUIRE(tp.refresh_count() == 1);
}

TEST_CASE("Expiry follows the monotonic clock minus 300 s", "[gdrive][token]") {
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    int calls = 0;
    TokenProvider tp([&]() -> Result<std::pair<std::string, int64_t>> {
        ++calls;
        return std::pair{std::format("t{}", calls), int64_t{3600}};
    }, [&] { return now; });
    REQUIRE(tp.access_token() == "t1");
    now += std::chrono::seconds(3299);
    REQUIRE(tp.access_token() == "t1");
    now += std::chrono::seconds(2);  // inside the last 5 minutes
    REQUIRE(tp.access_token() == "t2");
    tp.invalidate();
    REQUIRE(tp.access_token() == "t3");
    tp.set_token("seed", 3600);
    REQUIRE(tp.access_token() == "seed");
}

TEST_CASE("invalid_grant sticks; network failures back off", "[gdrive][token]") {
    int calls = 0;
    ErrorCode next = ErrorCode::NeedsSignIn;
    std::optional<Error> reported;
    TokenProvider tp([&]() -> Result<std::pair<std::string, int64_t>> {
        ++calls;
        return fail(next, "x");
    });
    tp.on_refresh_result = [&](const std::optional<Error>& e) { reported = e; };
    REQUIRE(tp.access_token().error().code == ErrorCode::NeedsSignIn);
    REQUIRE(reported->code == ErrorCode::NeedsSignIn);
    REQUIRE(tp.access_token().error().code == ErrorCode::NeedsSignIn);
    REQUIRE(calls == 1);  // no second token call until sign-in

    int n2 = 0;
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    bool up = false;
    TokenProvider net([&]() -> Result<std::pair<std::string, int64_t>> {
        ++n2;
        if (!up) return fail(ErrorCode::Network, "offline");
        return std::pair{std::string("back"), int64_t{3600}};
    }, [&] { return now; });
    REQUIRE(net.access_token().error().code == ErrorCode::Network);
    REQUIRE(net.access_token().error().code == ErrorCode::Network);
    REQUIRE(n2 == 1);  // backoff: the second caller gets the cached error
    up = true;
    now += std::chrono::seconds(61);
    REQUIRE(net.access_token() == "back");
    REQUIRE(n2 == 2);
}
