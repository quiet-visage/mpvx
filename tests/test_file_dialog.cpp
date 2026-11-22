#include "mpvx/file_dialog.hpp"
#include "mpvx/library.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

using mpvx::DialogRequest;
using mpvx::file_uri_to_path;

TEST_CASE("File URI decoding", "[file-dialog]") {
    CHECK(file_uri_to_path("file:///home/user/movie.mkv") == "/home/user/movie.mkv");
    CHECK(file_uri_to_path("file://localhost/home/user/movie.mkv") == "/home/user/movie.mkv");
    CHECK(file_uri_to_path("file:///home/user/My%20Movie%20%5B1080p%5D.mkv") == "/home/user/My Movie [1080p].mkv");
    CHECK(file_uri_to_path("file:///v/%E6%98%A0%E7%94%BB.mp4") == "/v/\xE6\x98\xA0\xE7\x94\xBB.mp4");
    CHECK(file_uri_to_path("file:///v/100%25.mp4") == "/v/100%.mp4");
    CHECK(file_uri_to_path("file:///a%2fb") == "/a/b");
}

TEST_CASE("File URI decoding rejects what is not a local path", "[file-dialog]") {
    CHECK_FALSE(file_uri_to_path("").has_value());
    CHECK_FALSE(file_uri_to_path("/home/user/movie.mkv").has_value());
    CHECK_FALSE(file_uri_to_path("https://example.com/movie.mkv").has_value());
    CHECK_FALSE(file_uri_to_path("file://otherhost/home/movie.mkv").has_value());
    CHECK_FALSE(file_uri_to_path("file://").has_value());
    CHECK_FALSE(file_uri_to_path("file:///bad%2").has_value());
    CHECK_FALSE(file_uri_to_path("file:///bad%").has_value());
    CHECK_FALSE(file_uri_to_path("file:///bad%zz.mkv").has_value());
    CHECK_FALSE(file_uri_to_path("file:///nul%00.mkv").has_value());
}

TEST_CASE("Portal request path is derived from the unique bus name and token", "[file-dialog]") {
    CHECK(mpvx::portal_request_path(":1.42", "mpvx_abc") == "/org/freedesktop/portal/desktop/request/1_42/mpvx_abc");
    CHECK(mpvx::portal_request_path(":1.2.3", "t") == "/org/freedesktop/portal/desktop/request/1_2_3/t");
}

TEST_CASE("Helper tool arguments are passed as argv, never through a shell", "[file-dialog]") {
    const DialogRequest file_request{
        .title = R"(Open "Media"; $(rm -rf ~) `x`)",
        .directory = false,
        .start_dir = {},
        .filters = {{.name = "Video files", .globs = {"*.mkv", "*.mp4"}}, {.name = "All files", .globs = {"*"}}},
    };

    const auto zenity = mpvx::zenity_dialog_argv(file_request);
    REQUIRE(zenity.size() == 5);
    CHECK(zenity[0] == "zenity");
    CHECK(zenity[1] == "--file-selection");
    CHECK(zenity[2] == "--title=" + file_request.title); // one argv entry, verbatim
    CHECK(zenity[3] == "--file-filter=Video files | *.mkv *.mp4");
    CHECK(zenity[4] == "--file-filter=All files | *");

    const auto kdialog = mpvx::kdialog_dialog_argv(file_request);
    CHECK(kdialog == std::vector<std::string>{"kdialog", "--title", file_request.title, "--getopenfilename", "."});

    const DialogRequest dir_request{
        .title = "Open Video Folder", .directory = true, .start_dir = {}, .filters = file_request.filters};
    CHECK(mpvx::zenity_dialog_argv(dir_request) ==
          std::vector<std::string>{"zenity", "--file-selection", "--title=Open Video Folder", "--directory"});
    CHECK(mpvx::kdialog_dialog_argv(dir_request) ==
          std::vector<std::string>{"kdialog", "--title", "Open Video Folder", "--getexistingdirectory", "."});
}

TEST_CASE("Subtitle picker starts in the folder of the playing video", "[file-dialog]") {
    const auto dir = std::filesystem::temp_directory_path() / "mpvx-picker-start dir";
    std::filesystem::create_directories(dir);

    CHECK(mpvx::picker_start_dir_for((dir / "Movie [1080p].mkv").string()) == dir.string());
    CHECK(mpvx::picker_start_dir_for("").empty());
    CHECK(mpvx::picker_start_dir_for("https://example.com/stream/movie.mkv").empty());
    CHECK(mpvx::picker_start_dir_for("/nonexistent-mpvx-dir/movie.mkv").empty());

    const DialogRequest request{.title = "Subs", .directory = false, .start_dir = dir.string(), .filters = {}};
    CHECK(mpvx::zenity_dialog_argv(request) ==
          std::vector<std::string>{"zenity", "--file-selection", "--title=Subs", "--filename=" + dir.string() + "/"});
    CHECK(mpvx::kdialog_dialog_argv(request) ==
          std::vector<std::string>{"kdialog", "--title", "Subs", "--getopenfilename", dir.string()});

    std::filesystem::remove(dir);
}

TEST_CASE("Picker filters match the formats the library accepts", "[file-dialog]") {
    const auto video = mpvx::video_file_filters();
    REQUIRE(video.size() == 2);
    CHECK(video[0].name == "Video files");
    CHECK(video[0].globs.size() == 18);
    for (const auto& glob : video[0].globs) {
        INFO(glob);
        REQUIRE(glob.starts_with("*."));
        CHECK(mpvx::is_supported_video_extension("clip" + glob.substr(1)));
    }
    CHECK(std::ranges::contains(video[0].globs, std::string("*.mkv")));
    CHECK(std::ranges::contains(video[0].globs, std::string("*.MKV")));
    CHECK(video[1].globs == std::vector<std::string>{"*"});

    const auto subs = mpvx::subtitle_file_filters();
    REQUIRE(subs.size() == 2);
    CHECK(std::ranges::contains(subs[0].globs, std::string("*.srt")));
    CHECK(std::ranges::contains(subs[0].globs, std::string("*.ass")));
    CHECK(subs[1].name == "All files");
}

TEST_CASE("No display means no picker", "[file-dialog]") {
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    const std::string saved_display = display != nullptr ? display : "";
    const std::string saved_wayland = wayland != nullptr ? wayland : "";
    unsetenv("DISPLAY");
    unsetenv("WAYLAND_DISPLAY");

    const auto result = mpvx::run_file_dialog_blocking(DialogRequest{.title = "x", .directory = false, .start_dir = {}, .filters = {}}, std::stop_token{});
    CHECK(result.status == mpvx::DialogStatus::Unavailable);
    CHECK(result.path.empty());

    if (display != nullptr) {
        setenv("DISPLAY", saved_display.c_str(), 1);
    }
    if (wayland != nullptr) {
        setenv("WAYLAND_DISPLAY", saved_wayland.c_str(), 1);
    }
}
