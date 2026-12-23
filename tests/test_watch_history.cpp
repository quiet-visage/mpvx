#include "fs_util.hpp"
#include "mpvx/library.hpp"
#include "mpvx/watch_history.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using mpvx::test::TempDir;

void write_file_bytes(const std::filesystem::path& p, std::string_view data) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
}

} // namespace

TEST_CASE("Hybrid threshold matrix and policy invariants", "[watch_history][policy]") {
    using namespace mpvx;

    // Default policy across 0s..10h durations
    CHECK(watch_start_threshold_sec(0.0) == Catch::Approx(0.0));
    CHECK(watch_end_remaining_sec(0.0) == Catch::Approx(0.0));
    CHECK_FALSE(is_watch_position_past_start(0.0, 0.0));
    CHECK_FALSE(is_watch_position_completed(0.0, 0.0));

    CHECK(watch_start_threshold_sec(1.0) == Catch::Approx(0.05));
    CHECK(watch_end_remaining_sec(1.0) == Catch::Approx(0.05));

    CHECK(watch_start_threshold_sec(10.0) == Catch::Approx(0.5));
    CHECK(watch_end_remaining_sec(10.0) == Catch::Approx(0.5));

    CHECK(watch_start_threshold_sec(60.0) == Catch::Approx(3.0));
    CHECK(watch_end_remaining_sec(60.0) == Catch::Approx(3.0));

    CHECK(watch_start_threshold_sec(1200.0) == Catch::Approx(60.0));
    CHECK(watch_end_remaining_sec(1200.0) == Catch::Approx(60.0));

    CHECK(watch_start_threshold_sec(2400.0) == Catch::Approx(60.0));
    CHECK(watch_end_remaining_sec(2400.0) == Catch::Approx(120.0));

    CHECK(watch_start_threshold_sec(7200.0) == Catch::Approx(60.0));
    CHECK(watch_end_remaining_sec(7200.0) == Catch::Approx(120.0));

    CHECK(watch_start_threshold_sec(36000.0) == Catch::Approx(60.0));
    CHECK(watch_end_remaining_sec(36000.0) == Catch::Approx(120.0));

    // Uncapped mode (cap == 0)
    const WatchThresholdPolicy uncapped{.start_ratio = 0.05, .start_max_sec = 0.0, .end_ratio = 0.05, .end_max_sec = 0.0};
    CHECK(watch_start_threshold_sec(7200.0, uncapped) == Catch::Approx(360.0));
    CHECK(watch_end_remaining_sec(7200.0, uncapped) == Catch::Approx(360.0));

    // Mathematical invariant: start < dur - end for every valid config range & positive duration
    const double durations[] = {0.1, 1.0, 10.0, 60.0, 1200.0, 2400.0, 7200.0, 36000.0};
    const WatchThresholdPolicy policies[] = {
        kDefaultWatchThresholdPolicy,
        uncapped,
        WatchThresholdPolicy{.start_ratio = 0.25, .start_max_sec = 300.0, .end_ratio = 0.25, .end_max_sec = 600.0},
        WatchThresholdPolicy{.start_ratio = 0.0, .start_max_sec = 0.0, .end_ratio = 0.01, .end_max_sec = 10.0},
    };
    for (const auto& pol : policies) {
        for (double d : durations) {
            const double s = watch_start_threshold_sec(d, pol);
            const double e = watch_end_remaining_sec(d, pol);
            REQUIRE(s < d - e);
        }
    }

    // Double precision boundary (fixes B9 float rounding drift near 0.95)
    WatchHistoryEntry near_end{.position_sec = 949.9999, .duration_sec = 1000.0, .last_watched_at = 100, .watched = false};
    CHECK(near_end.is_in_progress());
    WatchHistoryEntry at_end{.position_sec = 950.0, .duration_sec = 1000.0, .last_watched_at = 100, .watched = false};
    CHECK_FALSE(at_end.is_in_progress());
}

TEST_CASE("Brief open below start threshold preserves prior progress and watched state", "[watch_history][policy]") {
    mpvx::WatchHistoryStore store;

    // Brand-new video below start threshold creates no entry
    REQUIRE(store.record_progress("/v/new.mkv", 10.0, 3600.0, 1000) == mpvx::RecordOutcome::Ignored);
    REQUIRE_FALSE(store.get("/v/new.mkv").has_value());
    REQUIRE_FALSE(store.is_dirty());

    // Existing 40% in-progress entry survives a brief 10s open
    REQUIRE(store.record_progress("/v/movie.mkv", 1440.0, 3600.0, 2000) == mpvx::RecordOutcome::Updated);
    REQUIRE(store.record_progress("/v/movie.mkv", 10.0, 3600.0, 2500) == mpvx::RecordOutcome::Ignored);
    auto cur = store.get("/v/movie.mkv");
    REQUIRE(cur.has_value());
    CHECK(cur->position_sec == Catch::Approx(1440.0));
    CHECK(cur->last_watched_at == 2000);
    CHECK_FALSE(cur->watched);

    // Existing watched entry survives a brief 10s open
    REQUIRE(store.record_completed("/v/done.mkv", 3600.0, 3000));
    REQUIRE(store.record_progress("/v/done.mkv", 10.0, 3600.0, 3500) == mpvx::RecordOutcome::Ignored);
    auto done = store.get("/v/done.mkv");
    REQUIRE(done.has_value());
    CHECK(done->watched);
    CHECK(done->position_sec == Catch::Approx(3600.0));
    CHECK(done->last_watched_at == 3000);

    // Rewatching a watched video past start threshold re-enters in-progress
    REQUIRE(store.record_progress("/v/done.mkv", 120.0, 3600.0, 4000) == mpvx::RecordOutcome::Updated);
    done = store.get("/v/done.mkv");
    REQUIRE(done.has_value());
    CHECK_FALSE(done->watched);
    CHECK(done->position_sec == Catch::Approx(120.0));
    CHECK(done->last_watched_at == 4000);

    // Live stream (dur <= 0) or non-finite inputs are ignored
    CHECK(store.record_progress("/v/live.mkv", 50.0, 0.0, 5000) == mpvx::RecordOutcome::Ignored);
    CHECK(store.record_progress("/v/nan.mkv", std::numeric_limits<double>::quiet_NaN(), 100.0, 5000) == mpvx::RecordOutcome::Ignored);
    CHECK(store.record_progress("/v/inf.mkv", 50.0, std::numeric_limits<double>::infinity(), 5000) == mpvx::RecordOutcome::Ignored);
}

TEST_CASE("Resume rewind clamping and privacy pause mode", "[watch_history][config]") {
    mpvx::WatchHistoryEntry e{.position_sec = 75.0, .duration_sec = 1000.0, .last_watched_at = 100, .watched = false};
    CHECK(e.effective_resume_position(0.0) == Catch::Approx(75.0));
    CHECK(e.effective_resume_position(10.0) == Catch::Approx(65.0));
    CHECK(e.effective_resume_position(200.0) == Catch::Approx(0.0));

    mpvx::WatchHistoryEntry finished{.position_sec = 1000.0, .duration_sec = 1000.0, .last_watched_at = 100, .watched = true};
    CHECK(finished.effective_resume_position(5.0) == Catch::Approx(0.0));

    mpvx::WatchHistoryStore store;
    REQUIRE(store.record_progress("/v/a.mkv", 200.0, 1000.0, 1000) == mpvx::RecordOutcome::Updated);

    mpvx::WatchHistoryConfig cfg = store.config();
    cfg.record_watch_history = false;
    store.set_config(cfg);

    // Privacy mode pauses progress & EOF writes without erasing existing entries
    CHECK(store.record_progress("/v/a.mkv", 500.0, 1000.0, 2000) == mpvx::RecordOutcome::Ignored);
    CHECK(store.record_progress("/v/b.mkv", 300.0, 1000.0, 2000) == mpvx::RecordOutcome::Ignored);
    CHECK_FALSE(store.record_completed("/v/a.mkv", 1000.0, 2000));

    auto a = store.get("/v/a.mkv");
    REQUIRE(a.has_value());
    CHECK(a->position_sec == Catch::Approx(200.0));
    CHECK_FALSE(a->watched);
    CHECK_FALSE(store.get("/v/b.mkv").has_value());
}

TEST_CASE("Strict TSV parser, 2 MiB load, 16 MiB circuit breaker, and O(N) eviction", "[watch_history][io]") {
    // 1. Strict parser validation & latest-duplicate-wins & w_flag preservation
    const std::string tsv =
        "# comment line\n"
        "\n"
        "/v/good.mkv\t120.5\t1000\t100\t0\r\n"
        "/v/good.mkv\t340.5\t1000\t200\t0\n"          // newer duplicate wins
        "/v/good.mkv\t50.0\t1000\t150\t0\n"           // older duplicate ignored
        "/v/wflag0.mkv\t960\t1000\t300\t0\n"          // w_flag=0 preserved (not eagerly promoted)
        "/v/nan.mkv\tnan\t1000\t100\t0\n"
        "/v/inf.mkv\t10\tinf\t100\t0\n"
        "/v/neg.mkv\t-5\t1000\t100\t0\n"
        "/v/trail.mkv\t10abc\t1000\t100\t0\n"
        "/v/badw.mkv\t10\t1000\t100\t2\n"
        "/v/extra.mkv\t10\t1000\t100\t0\textra\n"
        + std::string(mpvx::kMaxHistoryLineBytes + 10, 'x') + "\t10\t1000\t100\t0\n";

    uint64_t rejected = 0;
    const auto parsed = mpvx::parse_watch_history(tsv, &rejected);
    REQUIRE(parsed.size() == 2);
    CHECK(rejected == 7);

    const auto& good = parsed.at("/v/good.mkv");
    CHECK(good.position_sec == Catch::Approx(340.5));
    CHECK(good.last_watched_at == 200);
    CHECK_FALSE(good.watched);

    const auto& wf0 = parsed.at("/v/wflag0.mkv");
    CHECK_FALSE(wf0.watched);
    CHECK_FALSE(wf0.is_in_progress());
    // Loosening end threshold recovers progress when w_flag was 0!
    mpvx::WatchThresholdPolicy loose{.start_ratio = 0.05, .start_max_sec = 60.0, .end_ratio = 0.01, .end_max_sec = 10.0};
    CHECK(wf0.is_in_progress(loose));

    // 2. 2 MiB file loads cleanly (fixes B5 1 MiB cliff)
    TempDir tmp("large_and_breaker");
    {
        const auto hist_2m = tmp.path / "history_2m.tsv";
        std::string payload;
        payload.reserve(2 * 1024 * 1024 + 65536);
        int i = 0;
        while (payload.size() < 2 * 1024 * 1024) {
            payload += std::format("/media/library/season_01/video_entry_long_name_{:06d}.mkv\t150\t1000\t{}\t0\n",
                                   i, 100000 + i);
            ++i;
        }
        write_file_bytes(hist_2m, payload);
        mpvx::WatchHistoryStore store;
        REQUIRE(store.load_from_disk(hist_2m));
        CHECK_FALSE(store.load_failed());
        CHECK(store.size() == static_cast<std::size_t>(i));
    }

    // 3. >16 MiB file triggers circuit breaker and refuses to overwrite disk
    {
        const auto hist_huge = tmp.path / "history_huge.tsv";
        std::string huge(mpvx::kMaxWatchHistoryFileBytes + 64, '#');
        write_file_bytes(hist_huge, huge);

        mpvx::WatchHistoryStore store;
        REQUIRE_FALSE(store.load_from_disk(hist_huge));
        CHECK(store.load_failed());
        CHECK(store.stats().load_failed);

        REQUIRE(store.record_progress("/v/x.mkv", 200.0, 1000.0, 9999) == mpvx::RecordOutcome::Updated);
        CHECK_FALSE(store.flush_to_disk(hist_huge, mpvx::FlushMode::Durable));
        CHECK(std::filesystem::file_size(hist_huge) == huge.size());
    }

    // 4. O(N) eviction preserves in-progress items over older watched items
    mpvx::WatchHistoryMap m;
    for (int i = 0; i < 6; ++i) {
        m.emplace(std::format("/v/watched_{}.mkv", i),
                  mpvx::WatchHistoryEntry{1000.0, 1000.0, 1000 + i, true});
    }
    for (int i = 0; i < 4; ++i) {
        m.emplace(std::format("/v/inprog_{}.mkv", i),
                  mpvx::WatchHistoryEntry{300.0, 1000.0, 100 + i, false});  // older timestamps than watched!
    }
    const std::size_t evicted = mpvx::evict_excess_history_entries(m, 5);
    REQUIRE(evicted == 5);
    REQUIRE(m.size() == 5);
    // All 4 in-progress items survive, plus the newest watched item (watched_5)
    for (int i = 0; i < 4; ++i) {
        CHECK(m.contains(std::format("/v/inprog_{}.mkv", i)));
    }
    CHECK(m.contains("/v/watched_5.mkv"));
}

TEST_CASE("CoW snapshot immutability and zero-copy pointer reuse", "[watch_history]") {
    mpvx::WatchHistoryStore store;
    REQUIRE(store.record_progress("/v/a.mkv", 200.0, 1000.0, 1000) == mpvx::RecordOutcome::Updated);

    auto s1 = store.snapshot();
    auto s2 = store.snapshot();
    REQUIRE(s1.get() == s2.get());
    REQUIRE(s1->size() == 1);

    REQUIRE(store.record_progress("/v/b.mkv", 300.0, 1000.0, 2000) == mpvx::RecordOutcome::Updated);
    auto s3 = store.snapshot();
    REQUIRE(s3.get() != s1.get());
    CHECK(s1->size() == 1);
    CHECK(s3->size() == 2);
}

TEST_CASE("Multi-instance concurrent merge under flock with zero lost updates or leaked tmp files",
          "[watch_history][concurrency]") {
    TempDir tmp("multi_instance");
    const auto hist_file = tmp.path / "watch-history.tsv";

    // Seed shared baseline
    {
        mpvx::WatchHistoryStore seed;
        REQUIRE(seed.record_progress("/v/shared_keep.mkv", 200.0, 1000.0, 100) == mpvx::RecordOutcome::Updated);
        REQUIRE(seed.record_progress("/v/shared_delete.mkv", 200.0, 1000.0, 100) == mpvx::RecordOutcome::Updated);
        REQUIRE(seed.flush_to_disk(hist_file, mpvx::FlushMode::Durable));
    }

    mpvx::WatchHistoryStore inst_a;
    mpvx::WatchHistoryStore inst_b;
    REQUIRE(inst_a.load_from_disk(hist_file));
    REQUIRE(inst_b.load_from_disk(hist_file));

    constexpr int kItemsPerInstance = 40;
    std::thread t1([&]() {
        for (int i = 0; i < kItemsPerInstance; ++i) {
            (void)inst_a.record_progress(std::format("/v/a_{:03d}.mkv", i), 250.0 + i, 1000.0, 1000 + i);
            if (i == 10) (void)inst_a.remove_entry("/v/shared_delete.mkv");
            if (i % 5 == 0) (void)inst_a.flush_to_disk(hist_file, mpvx::FlushMode::NonDurable);
        }
        (void)inst_a.flush_to_disk(hist_file, mpvx::FlushMode::Durable);
    });
    std::thread t2([&]() {
        for (int i = 0; i < kItemsPerInstance; ++i) {
            (void)inst_b.record_progress(std::format("/v/b_{:03d}.mkv", i), 350.0 + i, 1000.0, 2000 + i);
            if (i % 5 == 0) (void)inst_b.flush_to_disk(hist_file, mpvx::FlushMode::NonDurable);
        }
        (void)inst_b.flush_to_disk(hist_file, mpvx::FlushMode::Durable);
    });
    t1.join();
    t2.join();

    // Reload from disk into a fresh instance and verify zero lost updates
    mpvx::WatchHistoryStore verify;
    REQUIRE(verify.load_from_disk(hist_file));
    CHECK(verify.get("/v/shared_keep.mkv").has_value());
    CHECK_FALSE(verify.get("/v/shared_delete.mkv").has_value());
    for (int i = 0; i < kItemsPerInstance; ++i) {
        CHECK(verify.get(std::format("/v/a_{:03d}.mkv", i)).has_value());
        CHECK(verify.get(std::format("/v/b_{:03d}.mkv", i)).has_value());
    }
    CHECK((inst_a.stats().multi_instance_merges + inst_b.stats().multi_instance_merges) >= 1);

    // Zero leaked .tmp files in directory
    for (const auto& entry : std::filesystem::directory_iterator(tmp.path)) {
        CHECK_FALSE(entry.path().filename().string().ends_with(".tmp"));
    }
}

TEST_CASE("Entries of a removed plugin keep their keys", "[watch_history][plugin]") {
    // They were once turned into "<current folder>/foo:abc" on load, and that was saved.
    TempDir tmp("unknown_keys");
    const auto hist_file = tmp.path / "watch-history.tsv";
    mpvx::WatchHistoryStore seed;
    for (const char* key : {"foo:s1:abc", "gdrive:AbC", "https://x/y"}) {
        REQUIRE(seed.record_progress(key, 200.0, 1000.0, 100) == mpvx::RecordOutcome::Updated);
    }
    REQUIRE(seed.flush_to_disk(hist_file, mpvx::FlushMode::Durable));

    mpvx::WatchHistoryStore store;
    REQUIRE(store.load_from_disk(hist_file));
    REQUIRE(store.record_progress("/v/a.mkv", 200.0, 1000.0, 200) == mpvx::RecordOutcome::Updated);
    REQUIRE(store.flush_to_disk(hist_file, mpvx::FlushMode::Durable));
    mpvx::WatchHistoryStore again;
    REQUIRE(again.load_from_disk(hist_file));
    for (const char* key : {"foo:s1:abc", "gdrive:AbC", "https://x/y", "/v/a.mkv"}) {
        INFO(key);
        CHECK(again.get(key).has_value());
    }
    // A file with such a name, given as a relative path on the command line, is still a file.
    const auto before = std::filesystem::current_path();
    write_file_bytes(tmp.path / "ep1:part.mkv", "x");
    std::filesystem::current_path(tmp.path);
    const std::string key = mpvx::history_key_for("ep1:part.mkv");
    std::filesystem::current_path(before);
    CHECK(key == (std::filesystem::canonical(tmp.path) / "ep1:part.mkv").string());
}

TEST_CASE("Watch history micro-benchmarks against spec §8.3 budgets", "[watch_history][perf]") {
    constexpr std::size_t kCount = 10000;
    mpvx::WatchHistoryMap map;
    map.reserve(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        map.emplace(
            std::format("/media/library/series_{:02d}/Episode {:04d} [1080p].mkv", i % 50, i),
            mpvx::WatchHistoryEntry{
                .position_sec = (i % 3 == 0) ? 1000.0 : 420.5,
                .duration_sec = 1000.0,
                .last_watched_at = 1700000000LL + static_cast<int64_t>(i),
                .watched = (i % 3 == 0),
            });
    }

    const auto t0 = std::chrono::steady_clock::now();
    const std::string tsv = mpvx::serialize_watch_history(map);
    const auto t1 = std::chrono::steady_clock::now();
    const auto parsed = mpvx::parse_watch_history(tsv);
    const auto t2 = std::chrono::steady_clock::now();

    REQUIRE(parsed.size() == kCount);

    const double ser_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double parse_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
    INFO("serialize 10k: " << ser_ms << " ms, parse 10k: " << parse_ms << " ms");

    // 100k steady-state record_progress() hits
    mpvx::WatchHistoryStore store;
    REQUIRE(store.record_progress("/media/hot.mkv", 100.0, 3600.0, 1000) == mpvx::RecordOutcome::Updated);
    const auto t3 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100000; ++i) {
        (void)store.record_progress("/media/hot.mkv", 100.0 + (i % 2000), 3600.0, 1000 + i);
    }
    const auto t4 = std::chrono::steady_clock::now();
    const double rec_ns = std::chrono::duration<double, std::nano>(t4 - t3).count() / 100000.0;
    INFO("record_progress avg: " << rec_ns << " ns");

    // 10k-entry History view bounded scan in LibraryService
    TempDir tmp("perf_history_scan");
    const auto root = tmp.path / "root";
    const auto state = tmp.path / "state";
    const auto cache = tmp.path / "cache";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(state);
    write_file_bytes(state / "watch-history.tsv", tsv);

    mpvx::LibraryService lib;
    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<const mpvx::LibraryViewSnapshot> got_hist;
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot> s) {
        std::lock_guard lk(mu);
        if (s->nav_kind == mpvx::LibraryNavKind::History) {
            got_hist = std::move(s);
            cv.notify_all();
        }
    };
    cbs.on_schedule_ui_flush = [&]() { lib.flush_pending_updates_on_gui_thread(); };
    lib.initialize(std::move(cbs), {root.string()}, state, cache, /*enable_thumb_workers=*/false);

    const auto t5 = std::chrono::steady_clock::now();
    lib.navigate(mpvx::LibraryNavKind::History);
    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&]() { return got_hist != nullptr; }));
    }
    const auto t6 = std::chrono::steady_clock::now();
    const double scan_ms = std::chrono::duration<double, std::milli>(t6 - t5).count();
    INFO("10k History view scan (bounded to 500): " << scan_ms << " ms");
    REQUIRE(got_hist->direct_videos.size() == mpvx::kHistoryViewLimit);
    lib.shutdown();

#ifdef NDEBUG
    // Release-mode SLO checks (spec §8.3)
    CHECK(ser_ms < 50.0);
    CHECK(parse_ms < 50.0);
    CHECK(rec_ns < 2000.0);
    CHECK(scan_ms < 100.0);
#endif
}

TEST_CASE("Content URIs normalise to authority and document id (Android, android-port-spec §6.4)",
          "[watch_history][media_key]") {
    using mpvx::content_media_key;
    using mpvx::history_key_for;
    // The same document through a tree grant and a single-document grant: one key.
    const std::string tree = "content://com.android.externalstorage.documents/tree/primary%3AMovies/document/"
                             "primary%3AMovies%2Fa.mkv";
    const std::string single = "content://com.android.externalstorage.documents/document/primary%3AMovies%2Fa.mkv";
    const std::string key = "content://com.android.externalstorage.documents/primary%3AMovies%2Fa.mkv";
    REQUIRE(content_media_key(tree) == key);
    REQUIRE(content_media_key(single) == key);
    REQUIRE(history_key_for(tree) == key);
    REQUIRE(history_key_for(single) == key);
    // A tree root and MediaStore ids are kept as they are.
    const std::string root = "content://com.android.externalstorage.documents/tree/primary%3AMovies";
    REQUIRE(content_media_key(root) == root);
    REQUIRE(content_media_key("content://media/external/video/media/42") == "content://media/external/video/media/42");
    // Not a content URI.
    REQUIRE_FALSE(content_media_key("/home/a.mkv").has_value());
    REQUIRE_FALSE(content_media_key("gdrive://acc/file/1").has_value());
}
