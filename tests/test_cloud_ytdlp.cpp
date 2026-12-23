// yt-dlp planning, command lines, progress and processes (docs/google-drive-spec.md §7.2–7.6, §12.1).
#include "cloud/recent_cache.hpp"
#include "cloud/ytdlp.hpp"
#include "support/cloud_test_util.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <thread>

using namespace mpvx;
using namespace mpvx::cloud;

namespace {
std::string fake_ytdlp() { return std::string(MPVX_SOURCE_DIR) + "/tests/support/fake-yt-dlp"; }
}

TEST_CASE("plan_transfer chooses Direct or Staged and refuses live and DRM", "[cloud][ytdlp]") {
    auto single = plan_transfer(*parse_info_json(test::read_fixture("ytdlp_single_https.json")));
    REQUIRE(single);
    REQUIRE(single->kind == TransferKind::Direct);
    REQUIRE(single->media_url == "https://cdn.example.com/v.mp4");
    REQUIRE(single->size == 1048576u);
    REQUIRE(single->http_headers.at("Referer") == "https://example.com/");
    REQUIRE(single->source_key == "Generic:abc123");

    auto merged = plan_transfer(*parse_info_json(test::read_fixture("ytdlp_merged.json")));
    REQUIRE(merged->kind == TransferKind::Staged);
    REQUIRE(merged->format_ids == std::vector<std::string>{"137", "140"});
    REQUIRE(merged->size == 12000000u);
    REQUIRE(merged->media_url.empty());  // media URLs expire: never kept

    REQUIRE(plan_transfer(*parse_info_json(test::read_fixture("ytdlp_hls.json")))->kind == TransferKind::Staged);
    auto live = plan_transfer(*parse_info_json(test::read_fixture("ytdlp_live.json")));
    REQUIRE(live.error().code == ErrorCode::Refused);
    REQUIRE(live.error().message == "Live streams can't be saved.");
    REQUIRE(plan_transfer(*parse_info_json(test::read_fixture("ytdlp_drm.json"))).error().message == "This video is DRM-protected.");
}

TEST_CASE("Progress lines parse totally", "[cloud][ytdlp]") {
    auto p = parse_progress_line("mpvx\tdownloading\t1024\t4096\tNA\t512.5\t6\n");
    REQUIRE(p);
    REQUIRE(p->status == "downloading");
    REQUIRE(p->downloaded == 1024);
    REQUIRE(p->total == 4096);
    REQUIRE(p->speed == Catch::Approx(512.5));
    REQUIRE(p->eta == Catch::Approx(6.0));
    auto est = parse_progress_line("mpvx\tdownloading\t10\tNA\t2000.0\tNA\tNA");
    REQUIRE(est->total == 2000);  // falls back to total_bytes_estimate
    REQUIRE(est->eta == Catch::Approx(-1.0));
    for (const char* bad : {"", "mpvx", "mpvx\tdownloading", "x\tdownloading\t1\t2\t3\t4\t5", "mpvx\t\t1\t2\t3\t4\t5",
                            "mpvx\tdownloading\t1\t2\t3\t4\t5\textra", "[download]  10.0% of 1MiB", "mpvx\td\t-5\t2\t3\t4\t5"}) {
        INFO(bad);
        if (std::string_view(bad) == "mpvx\td\t-5\t2\t3\t4\t5") {
            REQUIRE(parse_progress_line(bad)->downloaded == 0);  // negative numbers are ignored, not trusted
        } else {
            REQUIRE_FALSE(parse_progress_line(bad));
        }
    }
}

TEST_CASE("Command lines always put -- before the URL", "[cloud][ytdlp]") {
    YtdlpConfig c{"yt-dlp", "firefox"};
    for (const auto& argv : {resolve_argv(c, "-evil", "bv*+ba/b", false), resolve_argv(c, "-evil", "", true),
                             download_argv(c, "-evil", {"137", "140"}, false, "/tmp/s/id", true, {"eng"}, true)}) {
        REQUIRE(argv.size() >= 3);
        REQUIRE(argv[argv.size() - 2] == "--");
        REQUIRE(argv.back() == "-evil");
        REQUIRE(std::ranges::find(argv, std::string("--cookies-from-browser")) != argv.end());
    }
    auto d = download_argv({}, "https://x", {"137", "140"}, true, "/s/id", false, {}, true);
    REQUIRE(std::ranges::find(d, std::string("137+140")) != d.end());
    REQUIRE(std::ranges::find(d, std::string("mp4")) != d.end());
    REQUIRE(std::ranges::find(d, std::string("-c")) != d.end());
    REQUIRE(std::ranges::find(d, std::string("/s/id/result.txt")) != d.end());
    // Subtitles: embedded tracks, never left as separate files.
    const auto subbed = download_argv({}, "https://x", {"137", "140"}, false, "/s/id", true, {"eng"}, true);
    REQUIRE(std::ranges::find(subbed, std::string("--embed-subs")) != subbed.end());
    REQUIRE(std::ranges::find(subbed, std::string("--write-subs")) == subbed.end());
    REQUIRE(std::ranges::find(d, std::string("--embed-subs")) == d.end());  // subtitles off
    // Cover art: embedded, and kept as a JPEG for the Drive thumbnail.
    REQUIRE(std::ranges::find(d, std::string("--embed-thumbnail")) != d.end());
    REQUIRE(std::ranges::find(d, std::string("--write-thumbnail")) != d.end());
    const auto conv = std::ranges::find(d, std::string("--convert-thumbnails"));
    REQUIRE(conv != d.end());
    REQUIRE(*(conv + 1) == "jpg");
    // Without ffmpeg, every postprocessor that needs it is left out (yt-dlp would fail the
    // download): the cover is only written, and subtitles can't be embedded.
    const auto bare = download_argv({}, "https://x", {"18"}, true, "/s/id", true, {"eng"}, false);
    REQUIRE(std::ranges::find(bare, std::string("--write-thumbnail")) != bare.end());
    for (const char* flag : {"--embed-thumbnail", "--convert-thumbnails", "--embed-subs", "--convert-subs", "--sub-langs"}) {
        INFO(flag);
        REQUIRE(std::ranges::find(bare, std::string(flag)) == bare.end());
    }
    REQUIRE(effective_format("", true) == "bv*+ba/b");
    REQUIRE(effective_format("best", true) == "best");
    REQUIRE(effective_format("bv*+ba/b", false) == "b");
}

TEST_CASE("Drive names are sanitized", "[cloud][ytdlp]") {
    REQUIRE(sanitize_drive_name("a\x01/b\nc", "mkv") == "a/bc.mkv");  // '/' is fine on Drive
    REQUIRE(sanitize_drive_name("", "mp4") == "video.mp4");
    std::string long_title;
    for (int i = 0; i < 100; ++i) long_title += "日本";  // 3-byte code points
    const std::string n = sanitize_drive_name(long_title, "mkv");
    REQUIRE(n.size() <= 200);
    REQUIRE(n.ends_with(".mkv"));
    const std::string stem = n.substr(0, n.size() - 4);
    REQUIRE(stem.size() % 3 == 0);  // cut on a code-point boundary
    REQUIRE(mime_for_ext("mkv") == "video/x-matroska");
    REQUIRE(mime_for_ext("weird") == "application/octet-stream");
}

TEST_CASE("Processes: exit codes, stderr tail, PYTHON* stripped, cancel", "[cloud][ytdlp]") {
    REQUIRE(probe_ytdlp_version(fake_ytdlp()) == "2026.10.21");
    REQUIRE(probe_ytdlp_version("/nonexistent/yt-dlp").empty());
    ::setenv("PYTHONPATH", "/leak", 1);
    ::setenv("FAKE_YTDLP_JSON", (std::string(MPVX_TEST_DATA_DIR) + "/cloud/ytdlp_single_https.json").c_str(), 1);
    auto r = run_process(resolve_argv({fake_ytdlp(), ""}, "https://x", "", false), true, {}, nullptr);
    ::unsetenv("PYTHONPATH");
    REQUIRE(r);
    REQUIRE(r->exit_code == 0);  // the child never saw PYTHONPATH
    REQUIRE(parse_info_json(r->stdout_data));

    ::setenv("FAKE_YTDLP_MODE", "fail", 1);
    auto f = run_process(resolve_argv({fake_ytdlp(), ""}, "https://x", "", false), true, {}, nullptr);
    ::unsetenv("FAKE_YTDLP_MODE");
    REQUIRE(f->exit_code == 1);
    REQUIRE(f->tail.back().starts_with("ERROR:"));

    std::atomic<bool> cancel{false};
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        cancel.store(true);
    });
    const auto t0 = std::chrono::steady_clock::now();
    auto c = run_process({"/bin/sh", "-c", "sleep 30 & sleep 30"}, false, {}, &cancel);
    t.join();
    REQUIRE(c.error().code == ErrorCode::Cancelled);
    REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(4));  // SIGTERM to the whole group
    REQUIRE_FALSE(find_executable("sh").empty());
}

TEST_CASE("RecentCache keeps a few entries and drops the oldest and the expired", "[cloud][ytdlp][memory]") {
    using namespace std::chrono_literals;
    using Cache = RecentCache<std::string>;
    const Cache::Clock::time_point t0{};

    Cache c(3, 10min);
    c.put("a", "1", t0);
    c.put("b", "2", t0 + 1min);
    c.put("c", "3", t0 + 2min);
    c.put("a", "1b", t0 + 3min);  // replaced, and now the newest
    REQUIRE(c.size() == 3);
    REQUIRE(c.find("a") == "1b");
    c.put("d", "4", t0 + 4min);
    REQUIRE(c.size() == 3);
    REQUIRE_FALSE(c.find("b"));

    // An expired entry is not fresh, but stays readable until the next put.
    REQUIRE(c.find_fresh("c", t0 + 11min) == "3");
    REQUIRE_FALSE(c.find_fresh("c", t0 + 12min));
    REQUIRE(c.find("c") == "3");
    c.put("e", "5", t0 + 13min);
    REQUIRE(c.size() == 2);  // c and a expired
    REQUIRE(c.find("d") == "4");
    c.erase("d");
    REQUIRE_FALSE(c.find("d"));
    REQUIRE(c.size() == 1);

    Cache forever(2);
    forever.put("x", "1", t0);
    forever.put("y", "2", t0 + 100h);
    REQUIRE(forever.find_fresh("x", t0 + 200h) == "1");
}
