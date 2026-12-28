// What Drive's lists of files mean (docs/google-drive-spec.md §6.3).
#include "cloud/json.hpp"
#include "cloud/listing.hpp"
#include "fixtures.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace mpvx;
using namespace mpvx::cloud;

TEST_CASE("Classifier and wire mapping", "[gdrive][index]") {
    REQUIRE(classify("a.mkv", "application/octet-stream") == NodeKind::Video);
    REQUIRE(classify("clip", "video/mp4") == NodeKind::Video);
    REQUIRE(classify("a.en.srt", "text/plain") == NodeKind::Subtitle);
    REQUIRE(classify("cover.jpg", "image/jpeg") == NodeKind::Image);
    REQUIRE(classify("x", std::string(kFolderMime)) == NodeKind::Folder);
    REQUIRE_FALSE(classify("notes.txt", "text/plain").has_value());
    REQUIRE(parse_rfc3339_ns("1970-01-01T00:00:01.500Z") == 1'500'000'000);

    auto list = json::read<wire::FileList>(test::read_fixture("files_list.json"));
    REQUIRE(list);
    auto n = node_from_wire(list->files[0]);
    REQUIRE(n);
    REQUIRE(n->kind == NodeKind::Video);
    REQUIRE(n->size == 734003200);
    REQUIRE(n->hint->duration_sec == Catch::Approx(1440.0));
    REQUIRE(n->hint->width == 1920);
    REQUIRE(n->md5 == "d41d8cd98f00b204e9800998ecf8427e");
    REQUIRE(node_from_wire(list->files[1])->kind == NodeKind::Shortcut);
    wire::File bad;
    bad.id = "a/b";
    bad.name = "x.mkv";
    REQUIRE_FALSE(node_from_wire(bad));  // IDs outside the §3.3 charset never enter the index
}

TEST_CASE("thumbnail_at_size rewrites Drive thumbnail size suffix", "[gdrive][api]") {
    REQUIRE(thumbnail_at_320("https://lh3.googleusercontent.com/abc=s220") ==
            "https://lh3.googleusercontent.com/abc=s320");
    REQUIRE(thumbnail_at_size("https://lh3.googleusercontent.com/abc=s220", 1280) ==
            "https://lh3.googleusercontent.com/abc=s1280");
    REQUIRE(thumbnail_at_size("https://lh3.googleusercontent.com/abc", 1280) ==
            "https://lh3.googleusercontent.com/abc=s1280");
}
