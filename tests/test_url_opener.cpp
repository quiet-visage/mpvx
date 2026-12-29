// Opening web addresses (src/platform/linux/url_opener_xdg.cpp). With an xdg-open of its own, so that nothing opens.
#include "platform/linux/url_opener_xdg.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>

using namespace mpvx::platform;
using namespace std::chrono_literals;

namespace {

// PATH holds nothing but `script` as xdg-open; none = there is no xdg-open.
struct Path {
    mpvx::test::TempDir dir{"url_opener"};
    std::string before{std::getenv("PATH")};
    explicit Path(const std::optional<std::string>& script) {
        if (script) {
            const auto file = dir.path / "xdg-open";
            std::ofstream(file) << "#!/bin/sh\n" << *script << "\n";
            std::filesystem::permissions(file, std::filesystem::perms::owner_all);
        }
        ::setenv("PATH", dir.path.c_str(), 1);
    }
    ~Path() { ::setenv("PATH", before.c_str(), 1); }
    Path(const Path&) = delete;
    Path& operator=(const Path&) = delete;
};

int fallbacks(const std::optional<std::string>& script, std::chrono::milliseconds patience = 5s) {
    const Path path(script);
    int n = 0;
    open_or_else("https://example.com/?a=b&c=d", patience, [&n] { ++n; });
    return n;
}

} // namespace

TEST_CASE("Web addresses: another way when xdg-open can't open them", "[platform][url]") {
    REQUIRE(fallbacks("exit 0") == 0);
    REQUIRE(fallbacks("exit 3") == 1);  // "no method available"
    REQUIRE(fallbacks(std::nullopt) == 1);
    REQUIRE(fallbacks("[ \"$1\" = 'https://example.com/?a=b&c=d' ]") == 0);  // the address arrives as it is
    REQUIRE(fallbacks("exec /bin/sleep 1", 100ms) == 0);                       // a browser that stays open
}

TEST_CASE("Web addresses: files aren't", "[platform][url]") {
    REQUIRE(is_web_address("https://example.com"));
    REQUIRE(is_web_address("http://127.0.0.1:1/"));
    for (const char* other : {"/home/a/https://b", "file:///etc/passwd", "httpx://a", "", "mailto:a@b.c"}) REQUIRE_FALSE(is_web_address(other));
}
