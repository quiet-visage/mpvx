// Drive share links (docs/google-drive-spec.md §5.7, §12.1 "links").
#include "cloud/links.hpp"

#include <catch2/catch_test_macros.hpp>

using mpvx::cloud::parse_drive_link;

TEST_CASE("The four Drive link shapes parse", "[gdrive][links]") {
    auto a = parse_drive_link("https://drive.google.com/file/d/1AbC-d_EfG/view?usp=sharing");
    REQUIRE(a);
    REQUIRE(a->id == "1AbC-d_EfG");
    REQUIRE_FALSE(a->folder);
    REQUIRE(parse_drive_link("https://drive.google.com/open?id=XyZ123")->id == "XyZ123");
    REQUIRE(parse_drive_link("https://drive.google.com/uc?id=Qq9&export=download")->id == "Qq9");
    auto f = parse_drive_link("https://drive.google.com/drive/folders/0BxFolder");
    REQUIRE(f);
    REQUIRE(f->folder);
    REQUIRE(f->id == "0BxFolder");
    REQUIRE(parse_drive_link("https://drive.google.com/drive/u/1/folders/0BxFolder?resourcekey=x")->folder);
    REQUIRE(parse_drive_link("https://drive.google.com/u/0/open?id=abc")->id == "abc");
    REQUIRE(parse_drive_link("https://drive.google.com/file/d/abc")->id == "abc");
}

TEST_CASE("Links outside the allowed charset or hosts are rejected", "[gdrive][links]") {
    for (const char* bad : {"https://drive.google.com/file/d/ab%2Fc/view", "https://drive.google.com/open?id=a/b",
                            "https://drive.google.com/open?id=", "https://evil.com/file/d/abc", "ftp://drive.google.com/file/d/abc",
                            "https://drive.google.com/", "https://drive.google.com/file/x/abc", "https://drive.google.com.evil.com/file/d/a",
                            "https://drive.google.com/file/d/a..b", "drive.google.com/file/d/abc", ""}) {
        INFO(bad);
        REQUIRE_FALSE(parse_drive_link(bad));
    }
}
