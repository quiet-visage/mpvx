// Message contents (docs/plugin-system-spec.md §5.1, §5.6, §27.5, E-17).
#include "plugin/wire/codec.hpp"
#include "plugin/wire/library.hpp"
#include "plugin/wire/lifecycle.hpp"
#include "plugin/wire/player.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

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
