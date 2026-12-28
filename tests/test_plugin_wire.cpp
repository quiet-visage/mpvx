// Message contents (docs/plugin-system-spec.md §5.1, §5.6, §27.5, E-17).
#include "sdk/wire/codec.hpp"
#include "sdk/wire/library.hpp"
#include "sdk/wire/lifecycle.hpp"
#include "sdk/wire/player.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>

using namespace mpvx::plugin;
using namespace mpvx::plugin::wire;

TEST_CASE("Wire: parameters", "[plugin][wire]") {
    const auto seek = decode<SeekParams>(R"({"to":12.5,"load":3,"later":true})");
    REQUIRE(seek);
    REQUIRE(seek->to == 12.5);
    REQUIRE_FALSE(seek->by);
    REQUIRE(seek->load == 3U);
    REQUIRE(decode<SeekParams>(""));  // no params
    REQUIRE(decode<SeekParams>(R"({"by":null})"));
    REQUIRE(decode<Empty>("{}"));
    REQUIRE(decode<Empty>(R"({"a":1})"));

    for (const char* bad : {R"({"volume":NaN})", R"({"volume":1e999})", R"({"volume":"5"})", R"({"volume":null})", "{}", "[]", "5", "null"}) {
        INFO(bad);
        const auto r = decode<SetVolumeParams>(bad);  // E-17
        REQUIRE_FALSE(r);
        REQUIRE(r.error().code == ErrorCode::InvalidParams);
    }
    REQUIRE(decode<SetVolumeParams>(R"({"volume":5})")->volume == Catch::Approx(5.0));
    REQUIRE_FALSE(decode<ReadParams>(R"({"load":1,"offset":-1,"length":1})"));
}

TEST_CASE("Wire: U+0000 is refused in any text mpvx reads", "[plugin][wire]") {
    REQUIRE_FALSE(decode<SearchParams>(R"({"query":"a\u0000b"})"));
    REQUIRE_FALSE(decode<ListParams>(R"({"folder":"\u0000"})"));
    REQUIRE_FALSE(decode<InitializeResult>(R"({"protocol":1,"subscribe":["ping","a\u0000"]})"));
    REQUIRE(decode<InitializeResult>(R"({"protocol":1,"subscribe":["ping"],"note":"a\u0000"})"));  // not read
    REQUIRE(decode<SearchParams>(R"({"query":"a\\u0000b"})")->query == "a\\u0000b");
}

TEST_CASE("Wire: absent and null", "[plugin][wire]") {
    REQUIRE(encode_with_nulls(NoFile{}) == R"({"load":null})");
    // The example plugin reads c["end"] without checking that it is there (§15).
    REQUIRE(encode_with_nulls(PlayerChapter{.load = 1, .index = 0, .title = "", .start = 0, .end = {}}) ==
            R"({"load":1,"index":0,"title":"","start":0,"end":null})");
    REQUIRE(encode(QueueResult{}) == R"({"items":[]})");
    REQUIRE(encode(PlayerStatus{}).contains(R"("clock":null)"));
    REQUIRE(encode(CommandRunParams{.command = "a", .context = {.source = "player"}}) ==
            R"({"command":"a","args":{},"context":{"source":"player"}})");
}

TEST_CASE("Every JSON read goes through the SDK's json functions", "[gdrive][plugin][json]") {
    // §9.2: glaze's default options reject unknown keys, so a direct read would break on new API
    // fields. Only sdk/json.hpp may call glz::read.
    const std::filesystem::path source(MPVX_SOURCE_DIR);
    const std::regex direct(R"(glz::read(_json)?\s*[<(])");
    int checked = 0;
    for (const auto& dir : {source / "src", source / "sdk", source / "plugins"}) {
        for (const auto& e : std::filesystem::recursive_directory_iterator(dir)) {
            if (!e.is_regular_file() || e.path() == source / "sdk/cpp/include/sdk/json.hpp") continue;
            std::ifstream in(e.path());
            std::stringstream ss;
            ss << in.rdbuf();
            INFO(e.path().string());
            REQUIRE_FALSE(std::regex_search(ss.str(), direct));
            ++checked;
        }
    }
    REQUIRE(checked > 100);
    // glaze is included only from json.hpp (the compile-cost rule, §2.1).
    for (const auto& e : std::filesystem::recursive_directory_iterator(std::filesystem::path(MPVX_SOURCE_DIR) / "include")) {
        if (!e.is_regular_file()) continue;
        std::ifstream in(e.path());
        std::stringstream ss;
        ss << in.rdbuf();
        REQUIRE(ss.str().find("glaze/") == std::string::npos);
    }
}
