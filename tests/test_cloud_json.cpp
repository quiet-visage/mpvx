// JSON conventions (docs/google-drive-spec.md §2.1, §9.2, §12.1 "JSON").
#include "cloud/json.hpp"
#include "cloud/wire/drive.hpp"
#include "cloud/wire/oauth.hpp"
#include "cloud/wire/ytdlp.hpp"
#include "support/cloud_test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <regex>

using namespace mpvx;
using namespace mpvx::cloud;

TEST_CASE("Wire DTOs read recorded fixtures", "[cloud][json]") {
    auto list = json::read<wire::FileList>(test::read_fixture("files_list.json"));
    REQUIRE(list);
    REQUIRE(list->files.size() == 3);
    REQUIRE(list->nextPageToken == "page-2");
    const auto& v = list->files[0];
    REQUIRE(v.videoMediaMetadata);
    REQUIRE(v.videoMediaMetadata->width == 1920);
    REQUIRE(v.videoMediaMetadata->durationMillis == "1440000");
    REQUIRE(v.size == "734003200");
    REQUIRE_FALSE(list->files[2].videoMediaMetadata.has_value());  // missing nested object → nullopt
    REQUIRE(list->files[1].shortcutDetails->targetId == "1AbCvideo");
    REQUIRE(list->files[2].parents->size() == 2);

    auto about = json::read<wire::About>(test::read_fixture("about.json"));
    REQUIRE(about);
    REQUIRE(about->user.permissionId == "01234567890123456789");
    REQUIRE(about->storageQuota->limit == "16106127360");

    auto changes = json::read<wire::ChangeList>(test::read_fixture("changes.json"));
    REQUIRE(changes);
    REQUIRE(changes->changes.size() == 3);
    REQUIRE(changes->newStartPageToken == "1002");

    auto token = json::read<wire::TokenResponse>(test::read_fixture("token.json"));
    REQUIRE(token);
    REQUIRE(token->expires_in == 3599);
    REQUIRE(token->refresh_token);

    auto info = json::read<wire::ytdlp::InfoDict>(test::read_fixture("ytdlp_merged.json"));
    REQUIRE(info);
    REQUIRE(info->requested_formats->size() == 2);
}

TEST_CASE("Type mismatches are rejected with a typed error", "[cloud][json]") {
    auto r = json::read<wire::FileList>(R"({"files":[{"id":1}]})");
    REQUIRE_FALSE(r);
    REQUIRE(r.error().code == ErrorCode::Parse);
    REQUIRE(r.error().message.starts_with("json: "));
    REQUIRE_FALSE(json::read<wire::About>("not json"));
    REQUIRE_FALSE(json::read<wire::About>(""));
    // Error messages never echo payload bytes (tokens, §10.1).
    auto t = json::read<wire::TokenResponse>(R"({"access_token":"SECRET-TOKEN","expires_in":"soon"})");
    REQUIRE_FALSE(t);
    REQUIRE(t.error().message.find("SECRET") == std::string::npos);
}

TEST_CASE("Write then read round-trips with escaping", "[cloud][json]") {
    wire::UploadMeta m;
    m.name = "a \"b\".mkv";
    m.mimeType = "video/x-matroska";
    m.parents = std::vector<std::string>{"P1"};
    m.appProperties = std::map<std::string, std::string>{{"mpvx_src", "Youtube:x"}};
    const std::string s = json::write(m);
    REQUIRE(s.find(R"("name":"a \"b\".mkv")") != std::string::npos);
    REQUIRE(s.find("description") == std::string::npos);  // nullopt members are skipped
    auto back = json::read<wire::UploadMeta>(s);
    REQUIRE(back);
    REQUIRE(back->name == m.name);
    REQUIRE(back->appProperties->at("mpvx_src") == "Youtube:x");
}

TEST_CASE("Every JSON read goes through the SDK's json functions", "[cloud][plugin][json]") {
    // §9.2: glaze's default options reject unknown keys, so a direct read would break on new API
    // fields. Only sdk/json.hpp may call glz::read.
    const std::filesystem::path source(MPVX_SOURCE_DIR);
    const std::regex direct(R"(glz::read(_json)?\s*[<(])");
    int checked = 0;
    for (const auto& dir : {source / "src", source / "sdk"}) {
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
