#include "mpvx/file_dialog.hpp"
#include "app/queue_builder.hpp"
#include "mpvx/library.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mpv/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <format>
#include <future>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using mpvx::test::TempDir;

void write_dummy_file(const std::filesystem::path& p, std::string_view content = "dummy") {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

} // namespace

TEST_CASE("XDG user-dirs.dirs zero-regex parser", "[library][xdg][linux]") {
    TempDir tmp("xdg");
    const auto home = tmp.path / "home";
    const auto custom_movies = home / "MyMovies";
    const auto fallback_videos = home / "Videos";
    std::filesystem::create_directories(custom_movies);
    std::filesystem::create_directories(fallback_videos);

    // 1. Direct env override takes priority if it exists
    REQUIRE(mpvx::resolve_xdg_videos_dir(custom_movies.string(), "", home.string()) == custom_movies);

    // 2. user-dirs.dirs parsing with comments, whitespace, and $HOME expansion
    const std::string user_dirs =
        "# Commented out XDG_VIDEOS_DIR=\"$HOME/Wrong\"\n"
        "   XDG_DOCUMENTS_DIR=\"$HOME/Documents\"\n"
        "   XDG_VIDEOS_DIR=\"$HOME/MyMovies\"\n";
    REQUIRE(mpvx::resolve_xdg_videos_dir("", user_dirs, home.string()) == custom_movies);

    // 3. ${HOME} expansion
    const std::string user_dirs_braced = "XDG_VIDEOS_DIR=\"${HOME}/MyMovies\"\n";
    REQUIRE(mpvx::resolve_xdg_videos_dir("", user_dirs_braced, home.string()) == custom_movies);

    // 4. Non-existent configured dir falls back to $HOME/Videos
    const std::string missing_dirs = "XDG_VIDEOS_DIR=\"$HOME/DoesNotExist\"\n";
    REQUIRE(mpvx::resolve_xdg_videos_dir("", missing_dirs, home.string()) == fallback_videos);
}

TEST_CASE("Branchless video extension classifier & arena title normalizer", "[library][parser]") {
    REQUIRE(mpvx::is_supported_video_extension("movie.mp4"));
    REQUIRE(mpvx::is_supported_video_extension("episode.MKV"));
    REQUIRE(mpvx::is_supported_video_extension("clip.WebM"));
    REQUIRE(mpvx::is_supported_video_extension("take.m4v"));
    REQUIRE(mpvx::is_supported_video_extension("stream.ts"));
    REQUIRE_FALSE(mpvx::is_supported_video_extension("subs.srt"));
    REQUIRE_FALSE(mpvx::is_supported_video_extension("poster.jpg"));
    REQUIRE_FALSE(mpvx::is_supported_video_extension(".mp4"));
    REQUIRE_FALSE(mpvx::is_supported_video_extension("no_extension"));

    mpvx::StringArena arena;
    const auto s1 = mpvx::normalize_video_title_to("01_Introduction_to_C++26.mp4", arena);
    REQUIRE(arena.view(s1) == "01 Introduction to C++26");

    const auto s2 = mpvx::normalize_video_title_to("Blade.Runner.2049.2160p.mkv", arena);
    REQUIRE(arena.view(s2) == "Blade Runner 2049 2160p");

    const auto s3 = mpvx::normalize_video_title_to("Version.2.5_Release.webm", arena);
    REQUIRE(arena.view(s3) == "Version 2.5 Release");
}

TEST_CASE("64-bit media cache key determinism & invalidation", "[library][cache]") {
    const uint64_t k1 = mpvx::compute_media_cache_key("/videos/test.mkv", 1700000000123456789LL, 1048576ULL);
    const uint64_t k2 = mpvx::compute_media_cache_key("/videos/test.mkv", 1700000000123456789LL, 1048576ULL);
    const uint64_t k_mtime = mpvx::compute_media_cache_key("/videos/test.mkv", 1700000000123456790LL, 1048576ULL);
    const uint64_t k_size = mpvx::compute_media_cache_key("/videos/test.mkv", 1700000000123456789LL, 1048577ULL);
    const uint64_t k_path = mpvx::compute_media_cache_key("/videos/other.mkv", 1700000000123456789LL, 1048576ULL);

    REQUIRE(k1 == k2);
    REQUIRE(k1 != k_mtime);
    REQUIRE(k1 != k_size);
    REQUIRE(k1 != k_path);
}

TEST_CASE("Two-stage scanner: Depth-2 sidebar tree & shelf discovery", "[library][scanner]") {
    TempDir tmp("scanner");
    const auto root = tmp.path / "Videos";
    const auto state_dir = tmp.path / "state";
    const auto cache_dir = tmp.path / "cache";

    write_dummy_file(root / "root_video.mp4");
    write_dummy_file(root / "notes.txt");
    write_dummy_file(root / ".hidden.mkv");
    write_dummy_file(root / "Movies" / "Sci-Fi" / "Dune.mkv");
    write_dummy_file(root / "Movies" / "Sci-Fi" / "Deep" / "Nested" / "HiddenDeep.mp4");
    write_dummy_file(root / "Anime" / "Ep01.mp4");

    std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::shared_ptr<const mpvx::LibraryViewSnapshot>> snapshots;

    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
        std::lock_guard lock(mtx);
        snapshots.push_back(std::move(snap));
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&]() {
        svc.flush_pending_updates_on_gui_thread();
    };

    svc.initialize(std::move(cbs), {root.string()}, state_dir, cache_dir, /*enable_thumb_workers=*/false);

    {
        std::unique_lock lock(mtx);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&]() {
            return !snapshots.empty() && snapshots.back()->shelves_complete;
        }));
    }

    const auto& final_snap = snapshots.back();
    REQUIRE(final_snap->direct_videos.size() == 1);
    REQUIRE(final_snap->arena.view(final_snap->direct_videos[0].title) == "root video");

    // Sidebar has depth-1 folders ("Anime", "Movies") without deep depth-3/4 nodes
    REQUIRE(final_snap->sidebar_folders.size() == 2);
    REQUIRE(final_snap->arena.view(final_snap->sidebar_folders[0].name) == "Anime");
    REQUIRE(final_snap->arena.view(final_snap->sidebar_folders[1].name) == "Movies");
    REQUIRE(final_snap->sidebar_folders[1].has_children == true);

    // Shelves discover Anime & Movies (and recursively find Sci-Fi/Dune.mkv)
    REQUIRE(final_snap->shelves.size() == 2);
    REQUIRE(final_snap->shelves[0].total_count == 1);
    REQUIRE(final_snap->shelves[1].total_count == 2);

    svc.shutdown();
}

namespace {

// Collects snapshots and waits for the next complete one after a command.
struct SnapshotSink {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::shared_ptr<const mpvx::LibraryViewSnapshot>> snaps;

    void attach(mpvx::LibraryService& svc, mpvx::LibraryServiceCallbacks& cbs) {
        cbs.on_snapshot = [this](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
            std::lock_guard lock(mtx);
            snaps.push_back(std::move(snap));
            cv.notify_all();
        };
        cbs.on_schedule_ui_flush = [&svc]() { svc.flush_pending_updates_on_gui_thread(); };
    }
    // The latest snapshot with `pred` true, waiting up to 5 s.
    std::shared_ptr<const mpvx::LibraryViewSnapshot> wait(auto pred) {
        std::unique_lock lock(mtx);
        std::shared_ptr<const mpvx::LibraryViewSnapshot> found;
        cv.wait_for(lock, std::chrono::seconds(5), [&] {
            for (auto it = snaps.rbegin(); it != snaps.rend(); ++it) {
                if (pred(**it)) {
                    found = *it;
                    return true;
                }
            }
            return false;
        });
        return found;
    }
};

std::vector<std::string> crumb_names(const mpvx::LibraryViewSnapshot& s) {
    std::vector<std::string> out;
    for (auto c : s.breadcrumbs) out.emplace_back(s.arena.view(c));
    return out;
}

} // namespace

TEST_CASE("Multi-root scan: roots as shelves, sidebar nodes and breadcrumbs", "[library][scanner][roots]") {
    TempDir tmp("multiroot");
    const auto a = tmp.path / "Films";
    const auto b = tmp.path / "Shows";
    write_dummy_file(a / "Arrival.mkv");
    write_dummy_file(a / "Noir" / "Laura.mp4");
    write_dummy_file(b / "Show" / "S01" / "Show.S01E01.mkv");
    write_dummy_file(b / ".hidden" / "skip.mkv");

    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    SnapshotSink sink;
    sink.attach(svc, cbs);
    svc.initialize(std::move(cbs), {a.string(), b.string() + "/", (tmp.path / "Missing").string()}, tmp.path / "state",
                   tmp.path / "cache", /*enable_thumb_workers=*/false);

    auto home = sink.wait([](const auto& s) { return s.shelves_complete && s.nav_kind == mpvx::LibraryNavKind::Home; });
    REQUIRE(home);
    REQUIRE(home->arena.view(home->root_path).empty());   // several roots: Home is not a folder
    REQUIRE(home->direct_videos.empty());
    REQUIRE(crumb_names(*home) == std::vector<std::string>{"Library"});

    // One shelf per root, in config order; the missing root is an empty shelf.
    REQUIRE(home->shelves.size() == 3);
    REQUIRE(home->arena.view(home->shelves[0].title) == "Films");
    REQUIRE(home->shelves[0].total_count == 2);
    REQUIRE(home->arena.view(home->shelves[1].title) == "Shows");
    REQUIRE(home->arena.view(home->shelves[1].folder_path) == b.string());  // trailing slash dropped
    REQUIRE(home->shelves[1].total_count == 2);  // recursive walks descend into dot-folders, as before
    REQUIRE(home->shelves[2].total_count == 0);

    // Sidebar: the roots at depth 1, not expanded.
    REQUIRE(home->sidebar_folders.size() == 3);
    REQUIRE(home->sidebar_folders[0].is_root);
    REQUIRE(home->arena.view(home->sidebar_folders[0].name) == "Films");
    REQUIRE(home->sidebar_folders[0].has_children);
    REQUIRE(home->sidebar_folders[2].availability == mpvx::SourceAvailability::Missing);
    REQUIRE(svc.root_uris().size() == 3);
    REQUIRE_FALSE(svc.all_roots_missing());

    // Expanding a root lists its subfolders at depth 2 (dot-folders hidden).
    svc.toggle_folder_expanded(b.string());
    auto expanded = sink.wait([](const auto& s) { return s.sidebar_folders.size() == 4; });
    REQUIRE(expanded);
    REQUIRE(expanded->arena.view(expanded->sidebar_folders[2].name) == "Show");
    REQUIRE(expanded->sidebar_folders[2].depth == 2);

    // A folder inside a root: crumbs are Library › root › path.
    const std::string season = (b / "Show" / "S01").string();
    svc.navigate(mpvx::LibraryNavKind::Folder, season);
    auto folder = sink.wait([&](const auto& s) {
        return s.nav_kind == mpvx::LibraryNavKind::Folder && s.arena.view(s.current_folder_path) == season;
    });
    REQUIRE(folder);
    REQUIRE(crumb_names(*folder) == std::vector<std::string>{"Library", "Shows", "Show", "S01"});
    REQUIRE(folder->direct_videos.size() == 1);
    // No subfolders means no Stage 2: the one snapshot is the complete view (empty state).
    REQUIRE(folder->shelves_complete);

    // Up twice reaches the root's own folder view, then Home.
    svc.navigate_up();
    REQUIRE(sink.wait([&](const auto& s) { return s.arena.view(s.current_folder_path) == (b / "Show").string(); }));
    svc.navigate_up();
    REQUIRE(sink.wait([&](const auto& s) { return s.arena.view(s.current_folder_path) == b.string(); }));
    svc.navigate_up();
    REQUIRE(sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::Home && s.shelves_complete; }));

    // Recent walks every root.
    svc.navigate(mpvx::LibraryNavKind::Recent);
    auto recent = sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::Recent; });
    REQUIRE(recent);
    REQUIRE(recent->direct_videos.size() == 4);

    // Back to one root: Home is that root's folder view again.
    svc.set_roots({a.string()});
    auto single = sink.wait([&](const auto& s) {
        return s.shelves_complete && s.nav_kind == mpvx::LibraryNavKind::Home && s.arena.view(s.root_path) == a.string();
    });
    REQUIRE(single);
    REQUIRE(single->direct_videos.size() == 1);
    REQUIRE(crumb_names(*single) == std::vector<std::string>{"Films"});
    svc.shutdown();
}

TEST_CASE("Watch-history keys for Drive files drop the account", "[library][history][roots]") {
    REQUIRE(mpvx::LibraryService::history_key_for("gdrive://0123/file/AbC") == "gdrive:AbC");
    // Not /home/…: that is a link to /var/home on Fedora Silverblue, and keys are canonical paths.
    REQUIRE(mpvx::LibraryService::history_key_for("/no-such-dir/a.mkv") == "/no-such-dir/a.mkv");
    REQUIRE(mpvx::LibraryService::history_key_for("https://x/y") == "https://x/y");
    REQUIRE(mpvx::LibraryService::history_key_for("gdrive://0123/root") == "gdrive://0123/root");
}

TEST_CASE("FileRangeReader reads ranges", "[library][roots]") {
    TempDir tmp("range");
    write_dummy_file(tmp.path / "f.bin", "0123456789");
    auto r = mpvx::FileRangeReader::open(tmp.path / "f.bin");
    REQUIRE(r);
    REQUIRE(r->size() == 10);
    std::array<std::byte, 4> buf{};
    REQUIRE(r->read_at(3, buf) == 4u);
    REQUIRE(static_cast<char>(buf[0]) == '3');
    REQUIRE(r->read_at(8, buf) == 2u);
    REQUIRE(r->read_at(20, buf) == 0u);
    REQUIRE_FALSE(mpvx::FileRangeReader::open(tmp.path));  // a directory
}

TEST_CASE("Watch-history zero-allocation round-trip & threshold rule", "[library][history]") {
    mpvx::WatchHistoryMap original;
    original["/home/user/Videos/Anime/Episode 01 [1080p] 日本語.mkv"] = mpvx::WatchHistoryEntry{
        600.5, 1440.0, 1700001234LL, false
    };
    original["/home/user/Videos/Completed.mp4"] = mpvx::WatchHistoryEntry{
        960.0, 1000.0, 1700005678LL, false // w_flag=0 preserved on parse (spec §1.3 #9), not in progress under default policy
    };
    original["/home/user/Videos/ExplicitWatched.mp4"] = mpvx::WatchHistoryEntry{
        1000.0, 1000.0, 1700007777LL, true
    };
    original["/home/user/Videos/AccidentalClick.mp4"] = mpvx::WatchHistoryEntry{
        2.0, 1000.0, 1700009999LL, false // < 5% -> not in progress
    };

    const std::string serialized = mpvx::serialize_watch_history(original);
    const auto parsed = mpvx::parse_watch_history(serialized);

    REQUIRE(parsed.size() == 4);
    const auto& ep1 = parsed.at("/home/user/Videos/Anime/Episode 01 [1080p] 日本語.mkv");
    REQUIRE(ep1.is_in_progress());
    REQUIRE_FALSE(ep1.watched);
    REQUIRE(ep1.last_watched_at == 1700001234LL);

    const auto& done = parsed.at("/home/user/Videos/Completed.mp4");
    REQUIRE_FALSE(done.watched);
    REQUIRE_FALSE(done.is_in_progress());

    const auto& exp_done = parsed.at("/home/user/Videos/ExplicitWatched.mp4");
    REQUIRE(exp_done.watched == true);
    REQUIRE_FALSE(exp_done.is_in_progress());
    REQUIRE(exp_done.progress() == Catch::Approx(1.0));

    const auto& acc = parsed.at("/home/user/Videos/AccidentalClick.mp4");
    REQUIRE_FALSE(acc.watched);
    REQUIRE_FALSE(acc.is_in_progress());
}

TEST_CASE("A media index that could not be written is written by the next flush", "[library][cache][io]") {
    TempDir tmp("index_retry");
    const auto index = tmp.path / "cache" / "media-index.bin";
    std::filesystem::create_directories(index / "child");  // a file can't replace a non-empty directory

    mpvx::LibraryService svc;
    svc.initialize({}, {}, tmp.path / "state", tmp.path / "cache", /*enable_thumb_workers=*/false);
    svc.clear_thumbnail_cache();  // rewrites the index on the scanner thread
    std::promise<void> cleared;
    svc.request_thumbnail_cache_size([&](uint64_t) { cleared.set_value(); });  // answered after it
    REQUIRE(cleared.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(std::filesystem::is_directory(index));

    std::filesystem::remove_all(index);
    svc.shutdown();
    REQUIRE(std::filesystem::is_regular_file(index));
}

TEST_CASE("L2 binary media index & .mpxt thumbnail cache atomic read/write", "[library][cache][io]") {
    TempDir tmp("cache_io");

    // 1. MediaIndexRecord round-trip & CRC rejection
    const auto idx_path = tmp.path / "media-index.bin";
    std::vector<mpvx::MediaIndexRecord> recs{
        mpvx::MediaIndexRecord{0x123456789ABCDEF0ULL, 123.45, 1920, 1080, 1, 0},
        mpvx::MediaIndexRecord{0x0FEDCBA987654321ULL, 456.78, 1280, 720, 1, 0},
    };
    REQUIRE(mpvx::write_media_index_file_atomic(idx_path, recs));

    const auto loaded_recs = mpvx::read_media_index_file(idx_path);
    REQUIRE(loaded_recs.size() == 2);
    REQUIRE(loaded_recs[0].cache_key == recs[0].cache_key);
    REQUIRE(loaded_recs[0].duration_sec == Catch::Approx(recs[0].duration_sec));
    REQUIRE(loaded_recs[1].width == 1280);

    // Corrupt a byte in payload and verify CRC check rejects it
    {
        std::fstream fs(idx_path, std::ios::in | std::ios::out | std::ios::binary);
        fs.seekp(static_cast<std::streamoff>(sizeof(mpvx::MediaIndexHeader) + 4));
        char bad = static_cast<char>(0xFF);
        fs.write(&bad, 1);
    }
    REQUIRE(mpvx::read_media_index_file(idx_path).empty());

    // 2. .mpxt thumbnail pixel round-trip
    const auto mpxt_path = tmp.path / "thumbnails" / "0011223344556677.mpxt";
    slint::SharedPixelBuffer<slint::Rgba8Pixel> pix(mpvx::kThumbnailWidth, mpvx::kThumbnailHeight);
    auto* data = pix.begin();
    for (uint32_t i = 0; i < mpvx::kThumbnailWidth * mpvx::kThumbnailHeight; ++i) {
        data[i] = slint::Rgba8Pixel{
            static_cast<uint8_t>(i & 0xFF),
            static_cast<uint8_t>((i >> 3) & 0xFF),
            static_cast<uint8_t>((i >> 5) & 0xFF),
            255
        };
    }
    REQUIRE(mpvx::write_mpxt_thumbnail_atomic(mpxt_path, pix));

    const auto loaded_pix = mpvx::read_mpxt_thumbnail(mpxt_path);
    REQUIRE(loaded_pix.has_value());
    REQUIRE(loaded_pix->width() == mpvx::kThumbnailWidth);
    REQUIRE(loaded_pix->height() == mpvx::kThumbnailHeight);
    REQUIRE(std::memcmp(pix.begin(), loaded_pix->begin(),
        mpvx::kThumbnailWidth * mpvx::kThumbnailHeight * sizeof(slint::Rgba8Pixel)) == 0);
}

TEST_CASE("Two-tier LIFO viewport priority preemption & zero dropped items", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(64);
    const uint64_t epoch = 1;

    for (uint64_t i = 1; i <= 100; ++i) {
        REQUIRE(sched.push_background(mpvx::ThumbnailJob{epoch, i, std::to_string(i), "/bg"}));
    }
    for (uint64_t i = 1001; i <= 1080; ++i) {
        REQUIRE(sched.push_viewport(mpvx::ThumbnailJob{epoch, i, std::to_string(i), "/vp"}));
    }
    REQUIRE(sched.pending_count() == 180);

    // First 64 popped items must be the newest 64 viewport items in LIFO order (1080 down to 1017)
    for (uint64_t expected = 1080; expected >= 1017; --expected) {
        auto job = sched.pop_next(epoch);
        REQUIRE(job.has_value());
        REQUIRE(job->cache_key == expected);
    }

    // Remaining 116 items (100 background + 16 demoted viewport items) must all drain without loss
    size_t remaining = 0;
    while (auto job = sched.pop_next(epoch)) {
        ++remaining;
    }
    REQUIRE(remaining == 116);
    REQUIRE(sched.empty());
}

TEST_CASE("Viewport request promotes a queued background job", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(64);
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 8, "8", "/bg"}));
    // The card's later request must not be dropped as a duplicate: Drive frame grabs need it.
    REQUIRE(sched.push_viewport(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.pending_count() == 2);
    auto job = sched.pop_next(1);
    REQUIRE(job.has_value());
    REQUIRE(job->cache_key == 7);
    REQUIRE(job->viewport);
    REQUIRE(sched.pop_next(1)->cache_key == 8);
    REQUIRE(sched.empty());
}

TEST_CASE("Viewport interest in a running job is remembered or the key is released", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(64);
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 9, "9", "gdrive://a/file/y"}));
    REQUIRE(sched.pop_next(1)->cache_key == 7);
    REQUIRE(sched.pop_next(1)->cache_key == 9);
    // 7 is requested by a visible card while it runs.
    REQUIRE_FALSE(sched.push_viewport(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.take_viewport_interest(7));
    // Nobody asked for 9: its key is released, so a later card request queues it again.
    REQUIRE_FALSE(sched.take_viewport_interest(9));
    REQUIRE(sched.push_viewport(mpvx::ThumbnailJob{1, 9, "9", "gdrive://a/file/y"}));
    REQUIRE(sched.pop_next(1)->cache_key == 9);
}

TEST_CASE("Deferred Drive frame grabs wait outside the queues until released", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(64);
    sched.defer_grab(mpvx::ThumbnailJob{1, 1, "1", "gdrive://a/file/1"});
    sched.defer_grab(mpvx::ThumbnailJob{1, 2, "2", "gdrive://a/file/2"});
    REQUIRE(sched.empty());  // workers must not spin on jobs waiting for the grab slot
    REQUIRE(sched.release_deferred_grabs() == 2);
    auto a = sched.pop_next(1);
    REQUIRE(a.has_value());
    REQUIRE(a->cache_key == 1);  // oldest deferral first
    REQUIRE(a->grab_only);
    REQUIRE(a->viewport);
    REQUIRE(sched.pop_next(1)->cache_key == 2);
    REQUIRE(sched.release_deferred_grabs() == 0);

    sched.defer_grab(mpvx::ThumbnailJob{1, 3, "3", "gdrive://a/file/3"});
    sched.reset_for_epoch();
    REQUIRE(sched.release_deferred_grabs() == 0);
}

TEST_CASE("Released Drive frame grabs respect the viewport queue's capacity", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(2);
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 100, "100", "/bg"}));
    for (uint64_t k = 1; k <= 5; ++k) sched.defer_grab(mpvx::ThumbnailJob{1, k, std::to_string(k), "gdrive://a/file"});
    REQUIRE(sched.release_deferred_grabs() == 5);
    REQUIRE(sched.pending_count() == 6);  // nothing dropped
    // Only the two oldest deferrals stay in the viewport queue (oldest first); the newer ones
    // overflow to the background queue behind the job that was already waiting there.
    std::vector<uint64_t> order;
    while (auto job = sched.pop_next(1)) order.push_back(job->cache_key);
    REQUIRE(order == std::vector<uint64_t>{1, 2, 100, 5, 4, 3});
}

TEST_CASE("A released key can be queued again in the same epoch", "[library][scheduler]") {
    mpvx::ThumbnailScheduler sched(64);
    REQUIRE(sched.push_background(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.pop_next(1)->cache_key == 7);
    REQUIRE_FALSE(sched.push_viewport(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));  // running
    sched.release_key(7);  // e.g. its account wasn't ready: not done
    REQUIRE(sched.push_viewport(mpvx::ThumbnailJob{1, 7, "7", "gdrive://a/file/x"}));
    REQUIRE(sched.pop_next(1)->cache_key == 7);
}

TEST_CASE("A finished thumbnail can be asked for again after it left the pixel cache", "[library][thumbnails][memory]") {
    // The picker drops thumbnails that are off screen and asks again when their card returns.
    TempDir tmp("thumb_again");
    const auto root = tmp.path / "Videos";
    constexpr size_t kVideos = mpvx::kL1PixelCacheCapacity + 40;
    write_dummy_file(root / "000-broken.mkv");  // no thumbnail on disk, nothing to decode
    for (size_t i = 0; i < kVideos; ++i) write_dummy_file(root / std::format("vid{:03}.mkv", i));

    std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::pair<std::string, std::string>> videos;  // (id, path)
    std::unordered_map<std::string, int> delivered;
    auto start = [&](mpvx::LibraryService& svc, bool workers) {
        mpvx::LibraryServiceCallbacks cbs;
        cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
            std::lock_guard lock(mtx);
            videos.clear();
            for (const auto& i : snap->direct_videos) videos.emplace_back(snap->arena.view(i.id_hex), snap->arena.view(i.path));
            cv.notify_all();
        };
        cbs.on_thumbnail_updates = [&](std::vector<mpvx::ThumbnailUpdate> batch) {
            std::lock_guard lock(mtx);
            for (const auto& u : batch) delivered[u.path] += u.has_pixels && u.has_bleed ? 1 : 0;
            cv.notify_all();
        };
        cbs.on_schedule_ui_flush = [&svc] { svc.flush_pending_updates_on_gui_thread(); };
        svc.initialize(std::move(cbs), {root.string()}, tmp.path / "state", tmp.path / "cache", workers);
    };
    const slint::SharedPixelBuffer<slint::Rgba8Pixel> pix(mpvx::kThumbnailWidth, mpvx::kThumbnailHeight);
    auto thumb_file = [&](const std::string& id) { return tmp.path / "cache" / "thumbnails" / (id + ".mpxt"); };
    {
        mpvx::LibraryService scan;  // only to learn the cache keys
        start(scan, false);
        std::unique_lock lock(mtx);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(10), [&] { return videos.size() == kVideos + 1; }));
        lock.unlock();
        scan.shutdown();
    }
    std::pair<std::string, std::string> broken;
    for (const auto& [id, path] : videos) {
        if (path.ends_with("broken.mkv")) broken = {id, path};
        else REQUIRE(mpvx::write_mpxt_thumbnail_atomic(thumb_file(id), pix));
    }

    mpvx::LibraryService svc;
    start(svc, true);
    auto all_delivered = [&] {
        std::unique_lock lock(mtx);
        return cv.wait_for(lock, std::chrono::seconds(20), [&] { return delivered.size() == kVideos; });
    };
    REQUIRE(all_delivered());
    std::vector<std::pair<std::string, std::string>> again;
    {
        std::lock_guard lock(mtx);
        delivered.clear();
        for (const auto& v : videos) if (v != broken) again.push_back(v);
    }
    for (const auto& [id, path] : again) svc.request_thumbnail(id, path);
    REQUIRE(all_delivered());  // the ones no longer in the pixel cache too

    // A failed one isn't tried again in this view (it would be found on disk now).
    REQUIRE(mpvx::write_mpxt_thumbnail_atomic(thumb_file(broken.first), pix));
    svc.request_thumbnail(broken.first, broken.second);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    svc.shutdown();
    REQUIRE_FALSE(delivered.contains(broken.second));
}

TEST_CASE("Concurrency stress test: rapid nav_epoch cancellation & zero deadlock", "[library][concurrency]") {
    TempDir tmp("stress");
    const auto root = tmp.path / "Videos";
    for (int i = 0; i < 20; ++i) {
        write_dummy_file(root / std::format("Folder{}", i) / std::format("vid{}.mp4", i));
    }

    mpvx::LibraryService svc;
    std::atomic<int> snapshots_received{0};
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot>) {
        snapshots_received.fetch_add(1, std::memory_order_relaxed);
    };
    cbs.on_schedule_ui_flush = [&]() {
        svc.flush_pending_updates_on_gui_thread();
    };

    svc.initialize(std::move(cbs), {root.string()}, tmp.path / "state", tmp.path / "cache", /*enable_thumb_workers=*/false);

    for (int i = 0; i < 200; ++i) {
        if (i % 3 == 0) {
            svc.set_search_query(std::format("vid{}", i % 10));
        } else if (i % 3 == 1) {
            svc.navigate(mpvx::LibraryNavKind::Folder, (root / std::format("Folder{}", i % 20)).string());
        } else {
            svc.navigate(mpvx::LibraryNavKind::Home);
        }
        svc.record_playback_progress((root / "Folder0" / "vid0.mp4").string(), static_cast<double>(i), 1000.0, false);
    }

    const auto t0 = std::chrono::steady_clock::now();
    svc.shutdown();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    REQUIRE(elapsed_ms < 500);
}

TEST_CASE("Embedded thumbnail track-list inspector prioritizes albumart/image over primary video", "[library][thumbnail]") {
    auto make_str_node = [](const char* s) {
        mpv_node n{};
        n.format = MPV_FORMAT_STRING;
        n.u.string = const_cast<char*>(s);
        return n;
    };
    auto make_int_node = [](int64_t v) {
        mpv_node n{};
        n.format = MPV_FORMAT_INT64;
        n.u.int64 = v;
        return n;
    };
    auto make_flag_node = [](bool b) {
        mpv_node n{};
        n.format = MPV_FORMAT_FLAG;
        n.u.flag = b ? 1 : 0;
        return n;
    };

    // Track 1: Primary 1920x1080 video stream (selected by default, not albumart)
    const char* t1_keys[] = {"id", "type", "selected", "albumart", "image", "demux-w", "demux-h"};
    mpv_node t1_vals[] = {
        make_int_node(1),
        make_str_node("video"),
        make_flag_node(true),
        make_flag_node(false),
        make_flag_node(false),
        make_int_node(1920),
        make_int_node(1080),
    };
    mpv_node_list t1_map{7, t1_vals, const_cast<char**>(t1_keys)};
    mpv_node t1_node{};
    t1_node.format = MPV_FORMAT_NODE_MAP;
    t1_node.u.list = &t1_map;

    // Track 2: Audio stream (ignored)
    const char* t2_keys[] = {"id", "type", "selected"};
    mpv_node t2_vals[] = {
        make_int_node(1),
        make_str_node("audio"),
        make_flag_node(true),
    };
    mpv_node_list t2_map{3, t2_vals, const_cast<char**>(t2_keys)};
    mpv_node t2_node{};
    t2_node.format = MPV_FORMAT_NODE_MAP;
    t2_node.u.list = &t2_map;

    // Track 3: Embedded cover art / attached picture (vid=2, albumart=true, 600x900 poster)
    const char* t3_keys[] = {"id", "type", "selected", "albumart", "image", "demux-w", "demux-h"};
    mpv_node t3_vals[] = {
        make_int_node(2),
        make_str_node("video"),
        make_flag_node(false),
        make_flag_node(true),
        make_flag_node(true),
        make_int_node(600),
        make_int_node(900),
    };
    mpv_node_list t3_map{7, t3_vals, const_cast<char**>(t3_keys)};
    mpv_node t3_node{};
    t3_node.format = MPV_FORMAT_NODE_MAP;
    t3_node.u.list = &t3_map;

    // Case A: Container with both primary video and embedded thumbnail
    mpv_node tracks_with_thumb[] = {t1_node, t2_node, t3_node};
    mpv_node_list list_with_thumb{3, tracks_with_thumb, nullptr};
    mpv_node root_with_thumb{};
    root_with_thumb.format = MPV_FORMAT_NODE_ARRAY;
    root_with_thumb.u.list = &list_with_thumb;

    const auto probe_a = mpvx::inspect_track_list_for_thumbnail(root_with_thumb);
    REQUIRE(probe_a.embedded_thumb_vid == 2);
    REQUIRE(probe_a.primary_video_vid == 1);
    REQUIRE(probe_a.selected_vid == 1);
    // Primary video dimensions are preserved rather than overwritten by the cover art dimensions
    REQUIRE(probe_a.primary_width == 1920);
    REQUIRE(probe_a.primary_height == 1080);

    // Case B: Container without embedded thumbnail (fallback to 10% frame on primary video)
    mpv_node tracks_no_thumb[] = {t1_node, t2_node};
    mpv_node_list list_no_thumb{2, tracks_no_thumb, nullptr};
    mpv_node root_no_thumb{};
    root_no_thumb.format = MPV_FORMAT_NODE_ARRAY;
    root_no_thumb.u.list = &list_no_thumb;

    const auto probe_b = mpvx::inspect_track_list_for_thumbnail(root_no_thumb);
    REQUIRE(probe_b.embedded_thumb_vid == -1);
    REQUIRE(probe_b.primary_video_vid == 1);
    REQUIRE(probe_b.selected_vid == 1);
    REQUIRE(probe_b.primary_width == 1920);
    REQUIRE(probe_b.primary_height == 1080);
}

TEST_CASE("End-to-end MKV embedded cover-art thumbnail extraction vs 10% fallback", "[library][thumbnail][integration]") {
    TempDir tmp("mkv_cover");
    const auto root = tmp.path / "Videos";
    const auto state_dir = tmp.path / "state";
    const auto cache_dir = tmp.path / "cache";
    std::filesystem::create_directories(root);

    const auto cover_png = tmp.path / "cover.png";
    const auto cover_webp = tmp.path / "cover.webp";
    const auto cover_jpg = tmp.path / "cover.jpg";
    const auto mkv_with_cover = root / "with_cover.mkv";
    const auto mkv_with_webp = root / "with_webp_cover.mkv";
    const auto mkv_generic_mime = root / "black_with_octet_webp.mkv";
    const auto mp4_with_cover = root / "with_cover.mp4";
    const auto mkv_no_cover = root / "no_cover.mkv";

    // Generate a solid pure-green cover image (R=0, G=255, B=0), a pure-red 2s video (R=255, G=0, B=0),
    // a black video with generic-MIME WebP cover, an MP4 with attached_pic, and an MKV without cover art
    // whose first 0.2s is RED and 0.2s..4s is BLUE (so t=0 would be RED while 10% = 0.4s is BLUE).
    const std::string cmd_cover = std::format(
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x00FF00:s=320x180 -frames:v 1 \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x00FF00:s=320x180 -frames:v 1 \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x00FF00:s=320x180 -frames:v 1 \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0xFF0000:s=320x180:d=2 -f lavfi -i anullsrc=r=48000:cl=stereo -t 2 "
        "-c:v libx264 -pix_fmt yuv420p -c:a aac -disposition:v:0 default "
        "-attach \"{}\" -metadata:s:t mimetype=image/png -metadata:s:t filename=cover.png \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0xFF0000:s=320x180:d=2 -f lavfi -i anullsrc=r=48000:cl=stereo -t 2 "
        "-c:v libx264 -pix_fmt yuv420p -c:a aac -disposition:v:0 default "
        "-attach \"{}\" -metadata:s:t mimetype=image/webp -metadata:s:t filename=cover.webp \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x000000:s=320x180:d=2 "
        "-c:v libx264 -pix_fmt yuv420p "
        "-attach \"{}\" -metadata:s:t mimetype=application/octet-stream -metadata:s:t filename=cover.webp \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0xFF0000:s=320x180:d=2 -i \"{}\" -map 0 -map 1 "
        "-c:v:0 libx264 -pix_fmt yuv420p -c:v:1 mjpeg -disposition:v:1 attached_pic \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0xFF0000:s=320x180:d=0.2 -f lavfi -i color=c=0x0000FF:s=320x180:d=3.8 "
        "-filter_complex \"[0:v][1:v]concat=n=2:v=1:a=0\" -c:v libx264 -g 5 -pix_fmt yuv420p \"{}\"",
        cover_png.string(), cover_webp.string(), cover_jpg.string(),
        cover_png.string(), mkv_with_cover.string(),
        cover_webp.string(), mkv_with_webp.string(),
        cover_webp.string(), mkv_generic_mime.string(),
        cover_jpg.string(), mp4_with_cover.string(),
        mkv_no_cover.string());

    if (std::system(cmd_cover.c_str()) != 0 || !std::filesystem::exists(mkv_with_cover)) {
        SKIP("ffmpeg not available for synthetic MKV attachment generation");
    }

    std::mutex mtx;
    std::condition_variable cv;
    std::unordered_map<std::string, mpvx::ThumbnailUpdate> updates;

    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    std::vector<std::string> snap_files;
    cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot> snap) {
        std::lock_guard lock(mtx);
        snap_files.clear();
        for (const auto& item : snap->direct_videos) {
            snap_files.push_back(std::string(snap->arena.view(item.path)));
        }
    };
    cbs.on_thumbnail_updates = [&](std::vector<mpvx::ThumbnailUpdate> batch) {
        std::lock_guard lock(mtx);
        for (auto& u : batch) {
            updates[u.path] = std::move(u);
        }
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&]() {
        svc.flush_pending_updates_on_gui_thread();
    };

    svc.initialize(std::move(cbs), {root.string()}, state_dir, cache_dir, /*enable_thumb_workers=*/true);

    {
        std::unique_lock lock(mtx);
        const bool all_arrived = cv.wait_for(lock, std::chrono::seconds(15), [&]() {
            return updates.contains(mkv_with_cover.string()) &&
                   updates.contains(mkv_with_webp.string()) &&
                   updates.contains(mkv_generic_mime.string()) &&
                   updates.contains(mp4_with_cover.string()) &&
                   updates.contains(mkv_no_cover.string());
        });
        if (!all_arrived) {
            std::string received;
            for (const auto& [k, v] : updates) {
                received += k + (v.has_pixels ? "(ok) " : "(nopix) ");
            }
            std::string scanned;
            for (const auto& s : snap_files) {
                scanned += s + " ";
            }
            FAIL("Timed out waiting for thumbnails."
                 << " scanned=[" << scanned << "] received=[" << received << "]");
        }
    }

    svc.shutdown();

    // Verify black MKV with application/octet-stream MIME cover.webp rendered GREEN cover (not black frame)
    const auto& generic_upd = updates.at(mkv_generic_mime.string());
    REQUIRE(generic_upd.has_pixels);
    const auto center_generic = generic_upd.pixels.begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(center_generic.g > 180);
    REQUIRE(center_generic.r < 80);
    REQUIRE(center_generic.a == 255);

    // Verify MKV with embedded PNG cover rendered the GREEN cover attachment (not the RED video stream)
    const auto& cov_upd = updates.at(mkv_with_cover.string());
    REQUIRE(cov_upd.has_pixels);
    const auto center_cov = cov_upd.pixels.begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(center_cov.g > 180);
    REQUIRE(center_cov.r < 80);
    REQUIRE(center_cov.a == 255);

    // Verify MKV with embedded WEBP cover (yt-dlp style) rendered the GREEN cover attachment
    const auto& webp_upd = updates.at(mkv_with_webp.string());
    REQUIRE(webp_upd.has_pixels);
    const auto center_webp = webp_upd.pixels.begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(center_webp.g > 180);
    REQUIRE(center_webp.r < 80);
    REQUIRE(center_webp.a == 255);

    // Verify MP4 with embedded attached_pic rendered the GREEN cover attachment
    const auto& mp4_upd = updates.at(mp4_with_cover.string());
    REQUIRE(mp4_upd.has_pixels);
    const auto center_mp4 = mp4_upd.pixels.begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(center_mp4.g > 180);
    REQUIRE(center_mp4.r < 80);
    REQUIRE(center_mp4.a == 255);

    // Verify MKV without embedded cover fell back to the 10% BLUE video frame (not t=0 RED)
    const auto& nocov_upd = updates.at(mkv_no_cover.string());
    REQUIRE(nocov_upd.has_pixels);
    const auto center_nocov = nocov_upd.pixels.begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(center_nocov.b > 180);
    REQUIRE(center_nocov.r < 80);
    REQUIRE(center_nocov.a == 255);
}

TEST_CASE("Zero-decoder EBML & ISOBMFF container probe extracts cover art, duration, and dimensions", "[library][thumbnail][probe]") {
    TempDir tmp("probe_container");
    const auto cover_webp = tmp.path / "cover.webp";
    const auto mkv_cov = tmp.path / "has_cover.mkv";
    const auto mkv_plain = tmp.path / "plain.mkv";
    const auto mp4_covr = tmp.path / "has_covr.mp4";

    const std::string cmd = std::format(
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x00FF00:s=640x360 -frames:v 1 \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0xFF0000:s=640x360:d=3 -c:v libx264 -pix_fmt yuv420p "
        "-attach \"{}\" -metadata:s:t mimetype=image/webp -metadata:s:t filename=cover.webp \"{}\" && "
        "ffmpeg -nostdin -v error -y -f lavfi -i color=c=0x0000FF:s=640x360:d=3 -c:v libx264 -pix_fmt yuv420p \"{}\"",
        cover_webp.string(), cover_webp.string(), mkv_cov.string(), mkv_plain.string());
    if (std::system(cmd.c_str()) != 0 || !std::filesystem::exists(mkv_cov)) {
        SKIP("ffmpeg not available for synthetic container generation");
    }

    // 1. MKV with embedded cover.webp
    const auto p_cov = mpvx::probe_container_for_thumbnail(mkv_cov);
    REQUIRE(p_cov.parsed);
    REQUIRE(p_cov.has_embedded_cover);
    REQUIRE(p_cov.cover_format == "webp");
    REQUIRE(!p_cov.cover_data.empty());
    REQUIRE(p_cov.duration_sec > 2.5);
    REQUIRE(p_cov.width == 640);
    REQUIRE(p_cov.height == 360);

    const auto decoded = mpvx::decode_and_resize_cover_image(p_cov.cover_data, p_cov.cover_format);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->width() == mpvx::kThumbnailWidth);
    REQUIRE(decoded->height() == mpvx::kThumbnailHeight);
    const auto px = decoded->begin()[(mpvx::kThumbnailHeight / 2) * mpvx::kThumbnailWidth + (mpvx::kThumbnailWidth / 2)];
    REQUIRE(px.g > 180);
    REQUIRE(px.r < 80);

    // 2. MKV without embedded cover: still parses duration & dimensions cleanly
    const auto p_plain = mpvx::probe_container_for_thumbnail(mkv_plain);
    REQUIRE(p_plain.parsed);
    REQUIRE_FALSE(p_plain.has_embedded_cover);
    REQUIRE(p_plain.cover_data.empty());
    REQUIRE(p_plain.duration_sec > 2.5);
    REQUIRE(p_plain.width == 640);
    REQUIRE(p_plain.height == 360);

    // 3. Synthetic ISOBMFF MP4 with `moov` after `mdat` and iTunes `udta/meta/ilst/covr` PNG payload
    auto append_be32 = [](std::vector<uint8_t>& out, uint32_t v) {
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    auto make_box = [&](const char tag[4], const std::vector<uint8_t>& body) {
        std::vector<uint8_t> box;
        append_be32(box, static_cast<uint32_t>(8 + body.size()));
        box.insert(box.end(), tag, tag + 4);
        box.insert(box.end(), body.begin(), body.end());
        return box;
    };

    // Minimal valid 1x1 green PNG
    const std::vector<uint8_t> png_1x1 = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xDE,
        0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54,
        0x08, 0xD7, 0x63, 0x60, 0xF8, 0x0F, 0x00, 0x01,
        0x04, 0x01, 0x00, 0xA8, 0x6B, 0x77, 0x68,
        0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44,
        0xAE, 0x42, 0x60, 0x82
    };

    std::vector<uint8_t> data_body(8, 0);
    data_body[3] = 14; // PNG type indicator
    data_body.insert(data_body.end(), png_1x1.begin(), png_1x1.end());
    auto covr_box = make_box("covr", make_box("data", data_body));
    auto ilst_box = make_box("ilst", covr_box);
    std::vector<uint8_t> meta_body(4, 0); // FullBox version+flags
    meta_body.insert(meta_body.end(), ilst_box.begin(), ilst_box.end());
    auto udta_box = make_box("udta", make_box("meta", meta_body));

    std::vector<uint8_t> mvhd_body(100, 0);
    // timescale = 1000 at +12, duration = 45000 (45.0s) at +16
    mvhd_body[14] = 0x03; mvhd_body[15] = 0xE8;
    mvhd_body[18] = 0xAF; mvhd_body[19] = 0xC8;
    auto mvhd_box = make_box("mvhd", mvhd_body);

    std::vector<uint8_t> moov_body = mvhd_box;
    moov_body.insert(moov_body.end(), udta_box.begin(), udta_box.end());
    auto moov_box = make_box("moov", moov_body);

    auto ftyp_box = make_box("ftyp", {'i', 's', 'o', 'm', 0, 0, 2, 0});
    auto mdat_box = make_box("mdat", std::vector<uint8_t>(256, 0));

    {
        std::ofstream ofs(mp4_covr, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(ftyp_box.data()), static_cast<std::streamsize>(ftyp_box.size()));
        ofs.write(reinterpret_cast<const char*>(mdat_box.data()), static_cast<std::streamsize>(mdat_box.size()));
        ofs.write(reinterpret_cast<const char*>(moov_box.data()), static_cast<std::streamsize>(moov_box.size()));
    }

    const auto p_mp4 = mpvx::probe_container_for_thumbnail(mp4_covr);
    REQUIRE(p_mp4.parsed);
    REQUIRE(p_mp4.has_embedded_cover);
    REQUIRE(p_mp4.cover_format == "png");
    REQUIRE(p_mp4.cover_data == png_1x1);
    REQUIRE(p_mp4.duration_sec == Catch::Approx(45.0));

    // 4. Classic QuickTime (.mov) starting with `wide` + `moov` (no `ftyp`) still probes cleanly
    const auto mov_no_ftyp = tmp.path / "classic.mov";
    auto wide_box = make_box("wide", {});
    {
        std::ofstream ofs(mov_no_ftyp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(wide_box.data()), static_cast<std::streamsize>(wide_box.size()));
        ofs.write(reinterpret_cast<const char*>(moov_box.data()), static_cast<std::streamsize>(moov_box.size()));
    }
    const auto p_mov = mpvx::probe_container_for_thumbnail(mov_no_ftyp);
    REQUIRE(p_mov.parsed);
    REQUIRE(p_mov.has_embedded_cover);
    REQUIRE(p_mov.cover_format == "png");
    REQUIRE(p_mov.duration_sec == Catch::Approx(45.0));

    // 5. Minimal MKV without a Tracks element must NOT set parsed=true (so Tier 2 inspects track-list)
    const auto mkv_no_tracks = tmp.path / "no_tracks.mkv";
    {
        // EBML header (1A 45 DF A3, size 0) + Segment (18 53 80 67, unknown size) + Void (EC, size 0)
        const std::vector<uint8_t> raw = {
            0x1A, 0x45, 0xDF, 0xA3, 0x80,
            0x18, 0x53, 0x80, 0x67, 0xFF,
            0xEC, 0x80, 0x00, 0x00, 0x00, 0x00
        };
        std::ofstream ofs(mkv_no_tracks, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }
    const auto p_notracks = mpvx::probe_container_for_thumbnail(mkv_no_tracks);
    REQUIRE_FALSE(p_notracks.parsed);
    REQUIRE_FALSE(p_notracks.has_embedded_cover);
}

TEST_CASE("resize_cover_rgba8 performs aspect-fill center crop and box downsample", "[library][thumbnail]") {
    // 640x480 image: top/bottom 60px bands are pure RED, middle 640x360 (16:9) band is pure GREEN
    slint::SharedPixelBuffer<slint::Rgba8Pixel> src(640, 480);
    auto* p = src.begin();
    for (uint32_t y = 0; y < 480; ++y) {
        const bool in_center_16_9 = (y >= 60 && y < 420);
        for (uint32_t x = 0; x < 640; ++x) {
            p[y * 640 + x] = in_center_16_9
                ? slint::Rgba8Pixel{0, 240, 0, 255}
                : slint::Rgba8Pixel{240, 0, 0, 255};
        }
    }

    const auto dst = mpvx::resize_cover_rgba8(src, 320, 180);
    REQUIRE(dst.width() == 320);
    REQUIRE(dst.height() == 180);
    // Top row & center must both come strictly from the cropped 16:9 green region
    REQUIRE(dst.begin()[0].g == 240);
    REQUIRE(dst.begin()[0].r == 0);
    REQUIRE(dst.begin()[179 * 320 + 319].g == 240);
    REQUIRE(dst.begin()[179 * 320 + 319].r == 0);
}

// ------------------------------------------------------------ queue building (playlists spec §3.1)

namespace {

struct QueueLib {
    TempDir tmp;
    std::filesystem::path root;
    mpvx::LibraryService svc;
    SnapshotSink sink;

    explicit QueueLib(std::string_view name) : tmp(name), root(tmp.path / "root") {}
    void start() {
        std::filesystem::create_directories(root);
        mpvx::LibraryServiceCallbacks cbs;
        sink.attach(svc, cbs);
        svc.initialize(std::move(cbs), {root.string()}, tmp.path / "state", tmp.path / "cache",
                       /*enable_thumb_workers=*/false);
    }
    mpvx::QueueResolution resolve(mpvx::QueueQuery q) {
        std::promise<mpvx::QueueResolution> p;
        auto f = p.get_future();
        svc.resolve_queue(std::move(q), [&p](mpvx::QueueResolution r) { p.set_value(std::move(r)); });
        REQUIRE(f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        return f.get();
    }
    ~QueueLib() { svc.shutdown(); }
};

std::vector<std::string> paths_of(const std::vector<mpvx::QueueItem>& items) {
    std::vector<std::string> out;
    for (const auto& i : items) out.push_back(i.path);
    return out;
}

} // namespace

TEST_CASE("Name sort keeps a show's episodes in episode order", "[library][queue][sort]") {
    QueueLib lib("queue_sort");
    for (const char* f : {"Show S01E10.mkv", "Show S01E02.mkv", "Show S01E01.mkv", "Show S01E09.mkv"}) {
        write_dummy_file(lib.root / f);
    }
    lib.start();
    auto snap = lib.sink.wait([](const auto& s) { return s.shelves_complete && s.direct_videos.size() == 4; });
    REQUIRE(snap);
    std::vector<std::string> codes;
    for (const auto& v : snap->direct_videos) codes.emplace_back(snap->arena.view(v.episode_code));
    REQUIRE(codes == std::vector<std::string>{"S01E01", "S01E02", "S01E09", "S01E10"});
}

TEST_CASE("Sibling resolution lists the clicked file's folder in name order", "[library][queue][resolve]") {
    QueueLib lib("queue_siblings");
    write_dummy_file(lib.root / "Anime" / "Frieren S01E03.mkv");
    write_dummy_file(lib.root / "Anime" / "Frieren S01E01.mkv");
    write_dummy_file(lib.root / "Anime" / "Frieren S01E02.mkv");
    write_dummy_file(lib.root / "Anime" / "notes.txt");
    write_dummy_file(lib.root / "Anime" / "Deeper" / "Other S01E01.mkv");  // not a sibling
    lib.start();

    mpvx::QueueQuery q;
    q.kind = mpvx::QueueQuery::Kind::Siblings;
    q.path = (lib.root / "Anime" / "Frieren S01E02.mkv").string();
    const auto res = lib.resolve(q);
    REQUIRE(res.folder == (lib.root / "Anime").string());
    REQUIRE(res.folder_name == "Anime");
    REQUIRE(paths_of(res.items) == std::vector<std::string>{
        (lib.root / "Anime" / "Frieren S01E01.mkv").string(),
        (lib.root / "Anime" / "Frieren S01E02.mkv").string(),
        (lib.root / "Anime" / "Frieren S01E03.mkv").string(),
    });
    REQUIRE(res.items[1].title == "Frieren \u00B7 S01E02");

    // A folder outside every root (Open file…) still resolves.
    TempDir outside("queue_outside");
    write_dummy_file(outside.path / "b.mkv");
    write_dummy_file(outside.path / "a.mkv");
    q.path = (outside.path / "b.mkv").string();
    REQUIRE(lib.resolve(q).items.size() == 2);

    // A missing folder gives an empty list (the provisional queue of one stays, §3.8).
    q.path = (lib.root / "Gone" / "x.mkv").string();
    REQUIRE(lib.resolve(q).items.empty());
}

TEST_CASE("R3: A shelf queue holds every video the shelf covers, not the 20 previews", "[library][queue][regression][R3]") {
    QueueLib lib("queue_shelf");
    for (int i = 1; i <= 25; ++i) {
        write_dummy_file(lib.root / "Big" / std::format("Long Show S01E{:02}.mkv", i));
    }
    write_dummy_file(lib.root / "Big" / "Extras" / "Long Show S00E01.mkv");  // shelves are recursive
    lib.start();
    auto snap = lib.sink.wait([](const auto& s) { return s.shelves_complete && !s.shelves.empty(); });
    REQUIRE(snap);
    const auto& shelf = snap->shelves.front();
    REQUIRE(shelf.total_count == 26);
    REQUIRE(shelf.items.size() == mpvx::kShelfPreviewCap);

    // R5: the section id of a shelf is its folder path.
    const std::string section(snap->arena.view(shelf.folder_path));
    const std::string clicked(snap->arena.view(shelf.items[4].path));
    auto req = mpvx::app::build_picker_queue(*snap, section, clicked);
    REQUIRE(req.resolve.has_value());
    REQUIRE(req.resolve->kind == mpvx::QueueQuery::Kind::ShelfFolder);
    REQUIRE(req.source.kind == mpvx::QueueSourceKind::Shelf);
    REQUIRE(req.source.name == "Big");
    REQUIRE(req.items.size() == 1);

    mpvx::PlaybackQueue queue;
    const auto gen = queue.replace(req.source, req.items, req.start, /*provisional=*/true);
    REQUIRE(queue.resolve(gen, lib.resolve(*req.resolve).items));
    REQUIRE(queue.size() == 26);
    REQUIRE(queue.current()->path == clicked);
    // Next reaches video 21, past the previews.
    for (std::size_t i = queue.position(); i < 20; ++i) REQUIRE(queue.advance(false) != nullptr);
    REQUIRE(queue.current()->path.find("S01E") != std::string::npos);
}

TEST_CASE("R4: A queue from a searched grid is the filtered list with a Search source", "[library][queue][regression][R4]") {
    QueueLib lib("queue_search");
    write_dummy_file(lib.root / "Alpha.mkv");
    write_dummy_file(lib.root / "Beta Movie.mkv");
    write_dummy_file(lib.root / "Gamma Movie.mkv");
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.direct_videos.size() == 3; }));
    lib.svc.set_search_query("movie");
    auto snap = lib.sink.wait([](const auto& s) {
        return s.shelves_complete && s.arena.view(s.search_query) == "movie" && s.direct_videos.size() == 2;
    });
    REQUIRE(snap);
    const std::string clicked(snap->arena.view(snap->direct_videos[1].path));
    auto req = mpvx::app::build_picker_queue(*snap, "grid", clicked);
    REQUIRE_FALSE(req.resolve.has_value());
    REQUIRE(req.source.kind == mpvx::QueueSourceKind::Search);
    REQUIRE(req.source.name == "Search: movie");
    REQUIRE(req.items.size() == 2);
    REQUIRE(req.items[req.start].path == clicked);
}

TEST_CASE("Continue Watching and the hero queue the clicked video's own folder", "[library][queue]") {
    QueueLib lib("queue_cw");
    write_dummy_file(lib.root / "A" / "Show S01E01.mkv");
    write_dummy_file(lib.root / "A" / "Show S01E02.mkv");
    lib.start();
    auto snap = lib.sink.wait([](const auto& s) { return s.shelves_complete && !s.shelves.empty(); });
    REQUIRE(snap);
    const std::string clicked(snap->arena.view(snap->shelves.front().items[1].path));
    for (std::string_view section : {"cw", "hero"}) {
        auto req = mpvx::app::build_picker_queue(*snap, section, clicked);
        REQUIRE(req.resolve.has_value());
        REQUIRE(req.resolve->kind == mpvx::QueueQuery::Kind::Siblings);
        REQUIRE(req.resolve->sort == mpvx::LibrarySortMode::Name);
        mpvx::PlaybackQueue queue;
        const auto gen = queue.replace(req.source, req.items, req.start, true);
        const auto res = lib.resolve(*req.resolve);
        REQUIRE(queue.resolve(gen, res.items, mpvx::QueueSource{req.source.kind, res.folder, res.folder_name}));
        REQUIRE(queue.size() == 2);
        REQUIRE(queue.position() == 1);
        REQUIRE(queue.source().name == "A");
    }
}

TEST_CASE("Continue Watching comes from the watch history, not the shelf previews", "[library][history][regression]") {
    // The Home row used to be filtered out of the shelves' first 20 cards by title, so a
    // video watched last but sorting past them (common on large Drive roots) never showed,
    // and an older in-progress video near the top of the alphabet held the hero.
    QueueLib lib("cw_history");
    for (int i = 1; i <= 25; ++i) {
        write_dummy_file(lib.root / "Big" / std::format("Long Show S01E{:02}.mkv", i));
    }
    write_dummy_file(lib.root / "Other" / "Done.mkv");
    write_dummy_file(lib.tmp.path / "outside" / "Elsewhere.mkv");
    const auto ep = [&](int i) { return (lib.root / "Big" / std::format("Long Show S01E{:02}.mkv", i)).string(); };
    const std::string done = (lib.root / "Other" / "Done.mkv").string();
    const std::string outside = (lib.tmp.path / "outside" / "Elsewhere.mkv").string();
    const std::string gone = (lib.root / "Big" / "Deleted.mkv").string();
    {
        std::filesystem::create_directories(lib.tmp.path / "state");
        std::ofstream h(lib.tmp.path / "state" / "watch-history.tsv");
        h << ep(1) << "\t300\t1000\t1000\t0\n"     // oldest in progress, inside the previews
          << ep(25) << "\t300\t1000\t3000\t0\n"    // newest in progress, past the previews
          << ep(22) << "\t200\t1000\t2000\t0\n"
          << done << "\t990\t1000\t5000\t1\n"      // watched: not in the row
          << outside << "\t300\t1000\t6000\t0\n"   // external existing local file: included (spec §1.3 #5, §6.2)
          << gone << "\t300\t1000\t7000\t0\n"      // file deleted: not in the row
          << ep(3) << "\t10\t1000\t8000\t0\n";      // under 5 %: not in the row
    }
    lib.start();
    auto snap = lib.sink.wait([](const auto& s) {
        return s.shelves_complete && s.nav_kind == mpvx::LibraryNavKind::Home && !s.continue_watching.empty();
    });
    REQUIRE(snap);
    std::vector<std::string> cw;
    for (const auto& i : snap->continue_watching) cw.emplace_back(snap->arena.view(i.path));
    REQUIRE(cw == std::vector<std::string>{mpvx::canonicalize_local_path(outside), ep(25), ep(22), ep(1)});

    // The Continue Watching view lists the same videos in the same order.
    lib.svc.navigate(mpvx::LibraryNavKind::ContinueWatching, "");
    auto view = lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::ContinueWatching; });
    REQUIRE(view);
    std::vector<std::string> listed;
    for (const auto& i : view->direct_videos) listed.emplace_back(view->arena.view(i.path));
    REQUIRE(listed == cw);
}

TEST_CASE("Unknown sections and stale paths fall back to a queue of one", "[library][queue]") {
    QueueLib lib("queue_fallback");
    write_dummy_file(lib.root / "x.mkv");
    lib.start();
    auto snap = lib.sink.wait([](const auto& s) { return s.shelves_complete && s.direct_videos.size() == 1; });
    REQUIRE(snap);
    auto req = mpvx::app::build_picker_queue(*snap, "grid", "/not/on/screen.mkv");
    REQUIRE(req.items.size() == 1);
    REQUIRE_FALSE(req.resolve.has_value());
    const std::string clicked(snap->arena.view(snap->direct_videos[0].path));
    req = mpvx::app::build_picker_queue(*snap, "/no/such/shelf", clicked);
    REQUIRE(req.items.size() == 1);
    REQUIRE(req.items[0].path == clicked);

    auto url = mpvx::app::sibling_queue("https://example.com/v", "v");
    REQUIRE(url.source.kind == mpvx::QueueSourceKind::Url);
    REQUIRE_FALSE(url.resolve.has_value());
    auto file = mpvx::app::sibling_queue("/v/a.mkv", "a");
    REQUIRE(file.resolve.has_value());
    REQUIRE(file.resolve->kind == mpvx::QueueQuery::Kind::Siblings);
}

// ------------------------------------------------------------ playlist views (playlists spec §5.6)

namespace {

struct FakePlaylists final : mpvx::PlaylistReader {
    mutable std::mutex mu;
    std::vector<mpvx::Playlist> lists;
    std::optional<mpvx::Playlist> get(std::string_view id) const override {
        std::lock_guard lock(mu);
        for (const auto& p : lists) {
            if (p.id == id) return p;
        }
        return std::nullopt;
    }
};

mpvx::PlaylistEntry entry_of(std::string id, const std::string& path, std::string title) {
    mpvx::PlaylistEntry e;
    e.id = std::move(id);
    e.key = path;
    e.path = path;
    e.title = std::move(title);
    e.duration_sec = 61;
    return e;
}

} // namespace

TEST_CASE("A playlist view lists its entries in order, duplicates and unavailable files included", "[library][playlists]") {
    QueueLib lib("playlist_view");
    write_dummy_file(lib.root / "Show S01E01.mkv");
    write_dummy_file(lib.root / "Show S01E02.mkv");
    auto reader = std::make_shared<FakePlaylists>();
    const std::string pid = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string e1 = "00000000000000000000000000000001";
    const std::string e2 = "00000000000000000000000000000002";
    const std::string e3 = "00000000000000000000000000000003";
    const std::string e4 = "00000000000000000000000000000004";
    const std::string ep2 = (lib.root / "Show S01E02.mkv").string();
    const std::string ep1 = (lib.root / "Show S01E01.mkv").string();
    mpvx::Playlist p;
    p.id = pid;
    p.name = "Rewatch";
    p.entries = {entry_of(e1, ep2, "Second"), entry_of(e2, (lib.root / "gone.mkv").string(), "Gone episode"),
                 entry_of(e3, ep1, "First"), entry_of(e4, ep2, "Second again")};
    reader->lists.push_back(p);
    lib.svc.set_playlist_reader(reader);
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete; }));

    lib.svc.navigate(mpvx::LibraryNavKind::Playlist, pid);
    auto snap = lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::Playlist && s.shelves_complete; });
    REQUIRE(snap);
    REQUIRE(crumb_names(*snap).back() == "Rewatch");
    REQUIRE(crumb_names(*snap)[1] == "Playlists");
    REQUIRE(snap->shelves.empty());
    REQUIRE(snap->direct_videos.size() == 4);
    const auto& v = snap->direct_videos;
    REQUIRE(snap->arena.view(v[0].path) == ep2);
    REQUIRE(snap->arena.view(v[0].entry_id) == e1);
    REQUIRE_FALSE(v[0].unavailable);
    REQUIRE(v[1].unavailable);
    REQUIRE(snap->arena.view(v[1].title) == "Gone episode");  // the stored title
    REQUIRE(snap->arena.view(v[1].unavailable_reason) == "File not found");
    REQUIRE(snap->arena.view(v[2].path) == ep1);
    // R11: the same video twice: same path and cache key, distinct entry ids.
    REQUIRE(snap->arena.view(v[3].path) == ep2);
    REQUIRE(v[3].cache_key == v[0].cache_key);
    REQUIRE(snap->arena.view(v[3].entry_id) == e4);

    // The queue skips unavailable entries and starts at the clicked copy (§3.1, §5.6, R11).
    auto req = mpvx::app::build_picker_queue(*snap, "entry:" + e4, ep2);
    REQUIRE(req.source.kind == mpvx::QueueSourceKind::Playlist);
    REQUIRE(req.source.id == pid);
    REQUIRE(req.source.name == "Rewatch");
    REQUIRE(paths_of(req.items) == std::vector<std::string>{ep2, ep1, ep2});
    REQUIRE(req.start == 2);
    REQUIRE(mpvx::app::build_picker_queue(*snap, "entry:" + e1, ep2).start == 0);

    // Up from a playlist is Home.
    lib.svc.navigate_up();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::Home && s.shelves_complete; }));
}

TEST_CASE("A missing playlist id shows an empty view", "[library][playlists]") {
    QueueLib lib("playlist_missing");
    lib.svc.set_playlist_reader(std::make_shared<FakePlaylists>());
    lib.start();
    lib.svc.navigate(mpvx::LibraryNavKind::Playlist, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    auto snap = lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::Playlist && s.shelves_complete; });
    REQUIRE(snap);
    REQUIRE(snap->direct_videos.empty());
}

TEST_CASE("Watch history hydrates synchronously on initialize and early progress is not clobbered",
          "[library][history][resume]") {
    TempDir tmp("sync_hist");
    const auto state_dir = tmp.path / "state";
    const auto cache_dir = tmp.path / "cache";
    const auto root_dir = tmp.path / "videos";
    std::filesystem::create_directories(state_dir);
    std::filesystem::create_directories(root_dir);

    mpvx::WatchHistoryMap seed;
    seed["gdrive:file123"] = mpvx::WatchHistoryEntry{420.5, 1200.0, 1700001000LL, false};
    {
        std::ofstream ofs(state_dir / "watch-history.tsv", std::ios::binary);
        ofs << mpvx::serialize_watch_history(seed);
    }

    SnapshotSink sink;
    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    sink.attach(svc, cbs);
    svc.initialize(std::move(cbs), {root_dir.string()}, state_dir, cache_dir, /*enable_thumb_workers=*/false);

    // Available immediately after initialize(), before scanner_loop finishes its first pass.
    const auto existing = svc.get_watch_entry("gdrive://acct1/file/file123");
    REQUIRE(existing.has_value());
    REQUIRE(existing->position_sec == Catch::Approx(420.5));
    REQUIRE(existing->is_in_progress());

    // Early progress recorded right after initialize() must survive scanner_loop startup.
    svc.record_playback_progress("gdrive://acct1/file/early456", 300.0, 1000.0, false);
    REQUIRE(sink.wait([](const auto& s) { return s.shelves_complete; }));

    const auto early = svc.get_watch_entry("gdrive://acct1/file/early456");
    REQUIRE(early.has_value());
    REQUIRE(early->position_sec == Catch::Approx(300.0));
    REQUIRE(svc.get_watch_entry("gdrive://acct1/file/file123").has_value());

    svc.shutdown();
}

TEST_CASE("Rewatching a watched video clears watched flag once past 5% and re-enters Continue Watching",
          "[library][history][resume]") {
    TempDir tmp("rewatch");
    const auto root_dir = tmp.path / "videos";
    std::filesystem::create_directories(root_dir);
    const std::string vid = (root_dir / "Movie.mkv").string();
    write_dummy_file(vid);

    mpvx::LibraryService svc;
    svc.initialize({}, {root_dir.string()}, tmp.path / "state", tmp.path / "cache", false);

    // 1. Finish the video (>= 95%) -> watched = true.
    svc.record_playback_progress(vid, 960.0, 1000.0, false);
    auto e = svc.get_watch_entry(vid);
    REQUIRE(e.has_value());
    REQUIRE(e->watched);
    REQUIRE_FALSE(e->is_in_progress());

    // 2. Accidental click (< 5%) keeps watched = true.
    svc.record_playback_progress(vid, 20.0, 1000.0, false);
    e = svc.get_watch_entry(vid);
    REQUIRE(e.has_value());
    REQUIRE(e->watched);
    REQUIRE_FALSE(e->is_in_progress());

    // 3. Genuine rewatch ([5%, 95%)) clears watched and becomes in-progress again.
    svc.record_playback_progress(vid, 250.0, 1000.0, false);
    e = svc.get_watch_entry(vid);
    REQUIRE(e.has_value());
    REQUIRE_FALSE(e->watched);
    REQUIRE(e->is_in_progress());
    REQUIRE(e->position_sec == Catch::Approx(250.0));

    // 4. Finishing again marks watched = true.
    svc.record_playback_progress(vid, 970.0, 1000.0, false);
    e = svc.get_watch_entry(vid);
    REQUIRE(e.has_value());
    REQUIRE(e->watched);

    svc.shutdown();
}

namespace {

// Minimal valid 1x1 red PNG for testing remote thumbnail decoding.
std::string minimal_red_png() {
    static constexpr uint8_t kPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
        0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08,
        0xD7, 0x63, 0xF8, 0xCF, 0xC0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0x18, 0xDD, 0x8D,
        0xB0, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
    };
    return std::string(reinterpret_cast<const char*>(kPng), sizeof(kPng));
}

class FakeRemoteSource final : public mpvx::LibrarySource {
public:
    std::string root = "gdrive://acct1/root";
    std::string file_id = "vid12345";
    std::string file_name = "Remote Show S01E01.mkv";
    std::string md5 = "deadbeef";
    uint64_t file_size = 4096;
    int64_t mtime_ns = 1700000000000000000LL;
    std::atomic<bool> ready{true};
    std::atomic<uint32_t> last_thumb_max_dim{0};
    std::optional<std::string> thumb_payload;
    std::vector<std::pair<std::string, std::string>> more;  // ID and name of its other files

    const std::string& root_uri() const noexcept override { return root; }
    std::string display_name() const override { return "My Drive"; }
    mpvx::SourceIcon icon() const noexcept override { return mpvx::SourceIcon::Cloud; }
    mpvx::SourceAvailability availability() const override { return mpvx::SourceAvailability::Ready; }
    bool contains(std::string_view folder) const override { return folder == root; }
    std::string parent_folder(std::string_view) const override { return {}; }
    std::vector<Crumb> crumbs(std::string_view) const override { return {{"My Drive", root}}; }
    void list(std::string_view, mpvx::EntryVisitor visit) override {
        mpvx::SourceEntry e;
        e.id = file_id;
        e.name = file_name;
        e.is_file = true;
        e.video = true;
        if (!visit(e)) return;
        for (const auto& [id, name] : more) {
            e.id = id;
            e.name = name;
            if (!visit(e)) return;
        }
    }
    void walk(std::string_view f, std::size_t, mpvx::EntryVisitor visit) override { list(f, visit); }
    void fill_details(mpvx::SourceEntry& e) override {
        e.size = file_size;
        e.mtime_ns = mtime_ns;
        e.content_tag = md5;
    }
    std::string folder_of(const mpvx::SourceEntry& e) const override { return "gdrive://acct1/folder/" + std::string(e.id); }
    std::string playback_uri(const mpvx::SourceEntry& e) const override { return "gdrive://acct1/file/" + std::string(e.id); }
    std::string history_key(const mpvx::SourceEntry& e) const override { return "gdrive:" + std::string(e.id); }
    std::unique_ptr<mpvx::RangeReader> open_range(std::string_view) override { return nullptr; }
    bool serves(std::string_view uri) const override { return uri == "gdrive://acct1/file/" + file_id; }
    bool visit_file(std::string_view uri, mpvx::EntryVisitor visit) override {
        if (!serves(uri)) return false;
        list(root, visit);
        return true;
    }
    bool visit_history_key(std::string_view key, mpvx::EntryVisitor visit) override {
        bool found = false;
        list(root, [&](mpvx::SourceEntry& e) {
            if (history_key(e) != key) return true;
            found = true;
            (void)visit(e);
            return false;
        });
        return found;
    }
    bool remote_ready() const override { return ready.load(); }
    bool allow_frame_grab() const override { return false; }
    std::optional<std::string> thumbnail_bytes(std::string_view, uint32_t max_dim) override {
        last_thumb_max_dim.store(max_dim);
        if (!ready.load()) return std::nullopt;
        return thumb_payload;
    }
};

} // namespace

TEST_CASE("save_playback_frame writes .mpxt and .mpxh and notifies UI for Drive and local files",
          "[library][thumbnails][resume]") {
    TempDir tmp("capture_frame");
    const auto local_dir = tmp.path / "videos";
    std::filesystem::create_directories(local_dir);
    const std::string local_file = (local_dir / "Clip.mkv").string();
    write_dummy_file(local_file, "0123456789abcdef");

    auto remote = std::make_shared<FakeRemoteSource>();
    const std::string drive_uri = "gdrive://acct1/file/" + remote->file_id;

    std::mutex mu;
    std::condition_variable cv;
    std::vector<mpvx::ThumbnailUpdate> thumb_updates;
    std::vector<uint64_t> hero_keys;

    mpvx::LibraryService svc;
    svc.set_source_factory([&](std::string_view uri) -> std::shared_ptr<mpvx::LibrarySource> {
        return uri == remote->root ? remote : nullptr;
    });
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_thumbnail_updates = [&](std::vector<mpvx::ThumbnailUpdate> updates) {
        std::lock_guard lock(mu);
        for (auto& u : updates) thumb_updates.push_back(std::move(u));
        cv.notify_all();
    };
    cbs.on_hero_still = [&](uint64_t key, slint::SharedPixelBuffer<slint::Rgba8Pixel>) {
        std::lock_guard lock(mu);
        hero_keys.push_back(key);
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&]() { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {local_dir.string(), remote->root}, tmp.path / "state", tmp.path / "cache", true);

    // Playback frame capture only persists for actively in-progress videos (spec §6.4, B7).
    svc.record_playback_progress(drive_uri, 300.0, 1000.0, true);
    svc.record_playback_progress(local_file, 300.0, 1000.0, true);

    slint::SharedPixelBuffer<slint::Rgba8Pixel> frame(320, 180);
    for (auto& p : std::span(frame.begin(), frame.width() * frame.height())) {
        p = slint::Rgba8Pixel{210, 45, 165, 255};
    }
    svc.save_playback_frame(drive_uri, frame);
    svc.save_playback_frame(local_file, frame);

    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] {
            return thumb_updates.size() >= 2 && hero_keys.size() >= 2;
        }));
    }

    const uint64_t drive_key = mpvx::compute_media_cache_key(
        "gdrive:" + remote->file_id + "#" + remote->md5, remote->mtime_ns, remote->file_size);
    const auto drive_hex = mpvx::format_cache_key_hex(drive_key);
    const auto mpxt = mpvx::read_mpxt_thumbnail(tmp.path / "cache" / "thumbnails" / (drive_hex + ".mpxt"));
    REQUIRE(mpxt.has_value());
    REQUIRE(mpxt->begin()[0].r == 210);
    REQUIRE(mpxt->begin()[0].g == 45);
    REQUIRE(mpxt->begin()[0].b == 165);
    REQUIRE(std::filesystem::exists(tmp.path / "cache" / "thumbnails" / (drive_hex + ".mpxh")));

    svc.shutdown();
}

TEST_CASE("Local and remote folders in one library, and the remote video watched last", "[library][roots][history][regression]") {
    TempDir tmp("mixed_roots");
    write_dummy_file(tmp.path / "Videos" / "Films" / "Arrival.mkv");
    auto remote = std::make_shared<FakeRemoteSource>();
    remote->file_id = "e01";
    remote->file_name = "Show.S01E01.mkv";
    for (int i = 2; i <= 30; ++i) remote->more.emplace_back(std::format("e{:02}", i), std::format("Show.S01E{:02}.mkv", i));
    std::filesystem::create_directories(tmp.path / "state");
    std::ofstream(tmp.path / "state" / "watch-history.tsv") << "gdrive:e01\t300\t1000\t1000\t0\n"
                                                            << "gdrive:e28\t300\t1000\t2000\t0\n"
                                                            << "gdrive:gone\t300\t1000\t3000\t0\n";
    mpvx::LibraryService svc;
    svc.set_source_factory([&](std::string_view uri) -> std::shared_ptr<mpvx::LibrarySource> { return uri == remote->root ? remote : nullptr; });
    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<const mpvx::LibraryViewSnapshot> last;
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_snapshot = [&](std::shared_ptr<const mpvx::LibraryViewSnapshot> s) {
        std::lock_guard lock(mu);
        last = std::move(s);
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&] { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {(tmp.path / "Videos").string(), remote->root}, tmp.path / "state", tmp.path / "cache", false);
    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return last && last->shelves_complete; }));
        REQUIRE(last->shelves.size() == 2);
        REQUIRE(last->arena.view(last->shelves[1].title) == "My Drive");
        REQUIRE(last->sidebar_folders[1].icon == mpvx::SourceIcon::Cloud);
        REQUIRE(last->shelves[1].items.size() == mpvx::kShelfPreviewCap);  // e28 isn't among them
        REQUIRE(last->continue_watching.size() == 2);
        REQUIRE(last->arena.view(last->continue_watching[0].path) == "gdrive://acct1/file/e28");
        REQUIRE(last->arena.view(last->continue_watching[1].path) == "gdrive://acct1/file/e01");
    }
    // The history belongs to the video, whichever account shows it.
    svc.record_playback_progress("gdrive://acct1/file/e05", 30, 100, true);
    REQUIRE(svc.get_watch_entry("gdrive://acct2/file/e05")->position_sec == Catch::Approx(30.0));
    svc.shutdown();
}

TEST_CASE("Drive hero still defers while remote_ready is false and requests hero resolution once ready",
          "[library][thumbnails][hero]") {
    TempDir tmp("drive_hero_retry");
    auto remote = std::make_shared<FakeRemoteSource>();
    remote->ready.store(false);
    remote->thumb_payload = minimal_red_png();

    std::mutex mu;
    std::condition_variable cv;
    std::optional<slint::SharedPixelBuffer<slint::Rgba8Pixel>> received;

    mpvx::LibraryService svc;
    svc.set_source_factory([&](std::string_view uri) -> std::shared_ptr<mpvx::LibrarySource> {
        return uri == remote->root ? remote : nullptr;
    });
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_hero_still = [&](uint64_t, slint::SharedPixelBuffer<slint::Rgba8Pixel> px) {
        std::lock_guard lock(mu);
        received = std::move(px);
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&]() { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {remote->root}, tmp.path / "state", tmp.path / "cache", true);

    const uint64_t key = mpvx::compute_media_cache_key(
        "gdrive:" + remote->file_id + "#" + remote->md5, remote->mtime_ns, remote->file_size);
    const std::string hex = mpvx::format_cache_key_hex(key);
    const std::string uri = "gdrive://acct1/file/" + remote->file_id;

    // 1. Account not ready yet: skips without marking failed.
    svc.request_hero_still(key, hex, uri);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    REQUIRE_FALSE(received.has_value());

    // 2. Account connects: retry succeeds and requests kHeroStillWidth (1280).
    remote->ready.store(true);
    svc.request_hero_still(key, hex, uri);
    {
        std::unique_lock lock(mu);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return received.has_value(); }));
    }
    REQUIRE(remote->last_thumb_max_dim.load() == mpvx::kHeroStillWidth);
    REQUIRE(received->width() == mpvx::kHeroStillWidth);
    REQUIRE(received->height() == mpvx::kHeroStillHeight);

    svc.shutdown();
}

TEST_CASE("Authoritative EOF completion, erase-on-reset, and clear_epoch guard", "[library][history][regression]") {
    QueueLib lib("eof_reset_clear");
    const std::string short_clip = (lib.root / "ShortClip.mkv").string();
    write_dummy_file(short_clip);
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete; }));

    // 1. Short clip ending with last time-pos < 95% is marked watched via authoritative EOF (B4)
    lib.svc.record_playback_progress(short_clip, 8.0, 10.0, false);
    auto before_eof = lib.svc.get_watch_entry(short_clip);
    REQUIRE(before_eof.has_value());
    REQUIRE_FALSE(before_eof->watched);
    REQUIRE(before_eof->is_in_progress());

    lib.svc.record_playback_completed(short_clip, 10.0);
    auto after_eof = lib.svc.get_watch_entry(short_clip);
    REQUIRE(after_eof.has_value());
    REQUIRE(after_eof->watched);
    REQUIRE_FALSE(after_eof->is_in_progress());
    REQUIRE(after_eof->position_sec == Catch::Approx(10.0));

    // 2. mark_watched(path, false) erases instead of leaving a ghost 0.0 entry (B15)
    lib.svc.mark_watched(short_clip, false);
    REQUIRE_FALSE(lib.svc.get_watch_entry(short_clip).has_value());

    // 3. clear_watch_history increments history_clear_epoch() (B14)
    const uint64_t ep0 = lib.svc.history_clear_epoch();
    lib.svc.record_playback_progress(short_clip, 5.0, 10.0, false);
    REQUIRE(lib.svc.get_watch_entry(short_clip).has_value());
    lib.svc.clear_watch_history();
    REQUIRE(lib.svc.history_clear_epoch() == ep0 + 1);
    REQUIRE_FALSE(lib.svc.get_watch_entry(short_clip).has_value());
}

TEST_CASE("Symlinked local paths canonicalize to one key and migrate legacy duplicates on load",
          "[library][history][symlink]") {
    TempDir tmp("symlink_canon");
    const auto real_root = tmp.path / "real_videos";
    const auto link_root = tmp.path / "link_videos";
    const auto state_dir = tmp.path / "state";
    const auto cache_dir = tmp.path / "cache";
    std::filesystem::create_directories(real_root);
    std::filesystem::create_directories(state_dir);
    std::filesystem::create_directory_symlink(real_root, link_root);

    const auto real_vid = real_root / "Episode 01.mkv";
    const auto link_vid = link_root / "Episode 01.mkv";
    write_dummy_file(real_vid);

    // Seed legacy TSV with both symlinked and real keys (symlinked key is newer)
    {
        std::ofstream ofs(state_dir / "watch-history.tsv", std::ios::binary);
        ofs << real_vid.string() << "\t100\t1000\t1000\t0\n"
            << link_vid.string() << "\t450\t1000\t2000\t0\n";
    }

    mpvx::LocalSource sym_src(link_root);
    CHECK(sym_src.contains(real_root.string()));
    CHECK(sym_src.contains(link_root.string()));

    SnapshotSink sink;
    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    sink.attach(svc, cbs);
    svc.initialize(std::move(cbs), {link_root.string()}, state_dir, cache_dir, /*enable_thumb_workers=*/false);

    // Both symlink and real paths resolve to the migrated newer entry
    const auto e_real = svc.get_watch_entry(real_vid.string());
    const auto e_link = svc.get_watch_entry(link_vid.string());
    REQUIRE(e_real.has_value());
    REQUIRE(e_link.has_value());
    CHECK(e_real->position_sec == Catch::Approx(450.0));
    CHECK(e_link->position_sec == Catch::Approx(450.0));

    // Continue Watching resolves the migrated key through the symlinked LocalSource
    auto snap = sink.wait([](const auto& s) {
        return s.shelves_complete && s.nav_kind == mpvx::LibraryNavKind::Home;
    });
    REQUIRE(snap);
    REQUIRE(snap->continue_watching.size() == 1);
    CHECK(snap->continue_watching[0].resumable);
    CHECK(snap->continue_watching[0].position_sec == Catch::Approx(450.0));

    svc.shutdown();
}

TEST_CASE("History view ordering, external/URL resolution, unavailable missing local cards, and prune",
          "[library][history][view]") {
    QueueLib lib("history_view");
    const auto in_lib = lib.root / "InLib.mkv";
    const auto ext_ok = lib.tmp.path / "external" / "ExternalShow.mkv";
    const auto ext_gone = lib.tmp.path / "external" / "DeletedFile.mkv";
    const std::string url = "https://example.com/videos/stream42";
    write_dummy_file(in_lib);
    write_dummy_file(ext_ok);

    {
        std::filesystem::create_directories(lib.tmp.path / "state");
        std::ofstream h(lib.tmp.path / "state" / "watch-history.tsv");
        h << mpvx::canonicalize_local_path(in_lib.string()) << "\t1000\t1000\t1000\t1\n"   // watched (oldest)
          << mpvx::canonicalize_local_path(ext_ok.string()) << "\t300\t1000\t2000\t0\n"    // external existing in-progress
          << ext_gone.string() << "\t400\t1000\t3000\t0\n"                                  // missing local
          << url << "\t250\t1000\t4000\t0\n";                                               // external URL in-progress (newest)
    }

    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.nav_kind == mpvx::LibraryNavKind::Home; }));

    // Continue Watching includes URL and external existing local, omits watched and missing local
    lib.svc.navigate(mpvx::LibraryNavKind::ContinueWatching);
    auto cw = lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::ContinueWatching; });
    REQUIRE(cw);
    REQUIRE(cw->direct_videos.size() == 2);
    CHECK(cw->arena.view(cw->direct_videos[0].path) == url);
    CHECK(cw->direct_videos[0].resumable);
    CHECK(cw->arena.view(cw->direct_videos[1].path) == mpvx::canonicalize_local_path(ext_ok.string()));

    // History view shows all 4 ordered by last_watched_at desc, with missing local marked unavailable
    lib.svc.navigate(mpvx::LibraryNavKind::History);
    auto hist = lib.sink.wait([](const auto& s) { return s.nav_kind == mpvx::LibraryNavKind::History; });
    REQUIRE(hist);
    REQUIRE(hist->direct_videos.size() == 4);
    CHECK(hist->arena.view(hist->direct_videos[0].path) == url);
    CHECK_FALSE(hist->direct_videos[0].unavailable);
    CHECK(hist->arena.view(hist->direct_videos[1].path) == mpvx::canonicalize_local_path(ext_gone.string()));
    CHECK(hist->direct_videos[1].unavailable);
    CHECK(hist->arena.view(hist->direct_videos[1].unavailable_reason) == "File not found");
    CHECK(hist->arena.view(hist->direct_videos[2].path) == mpvx::canonicalize_local_path(ext_ok.string()));
    CHECK(hist->arena.view(hist->direct_videos[3].path) == mpvx::canonicalize_local_path(in_lib.string()));
    CHECK(hist->direct_videos[3].watched);

    // Queue builder treats URLs in History as lone queues
    const auto qreq = mpvx::app::build_picker_queue(*hist, "grid", url);
    CHECK(qreq.source.kind == mpvx::QueueSourceKind::Url);
    CHECK_FALSE(qreq.resolve.has_value());

    // Prune missing removes only the deleted local file; URL & existing files stay
    std::mutex pmu;
    std::condition_variable pcv;
    std::optional<std::size_t> pruned;
    lib.svc.prune_missing_watch_history([&](std::size_t n) {
        std::lock_guard lk(pmu);
        pruned = n;
        pcv.notify_all();
    });
    {
        std::unique_lock lk(pmu);
        REQUIRE(pcv.wait_for(lk, std::chrono::seconds(5), [&] { return pruned.has_value(); }));
    }
    REQUIRE(*pruned == 1);
    auto hist2 = lib.sink.wait([](const auto& s) {
        return s.nav_kind == mpvx::LibraryNavKind::History && s.direct_videos.size() == 3;
    });
    REQUIRE(hist2);
}

TEST_CASE("Playback frame capture respects guards, preserves sidecar artwork, and reverts on watched/reset",
          "[library][thumbnails][resume][B7]") {
    TempDir tmp("frame_guard_b7");
    const auto local_dir = tmp.path / "videos";
    const auto state_dir = tmp.path / "state";
    const auto cache_dir = tmp.path / "cache";
    std::filesystem::create_directories(local_dir);

    const std::string plain_vid = mpvx::canonicalize_local_path((local_dir / "Plain.mkv").string());
    const std::string cover_vid = mpvx::canonicalize_local_path((local_dir / "WithCover.mkv").string());
    write_dummy_file(plain_vid, "0123456789abcdef");
    write_dummy_file(cover_vid, "fedcba9876543210");
    // Sidecar poster for WithCover.mkv
    write_dummy_file(local_dir / "WithCover.png", minimal_red_png());

    std::mutex mu;
    std::condition_variable cv;
    int thumb_count = 0;
    int invalid_count = 0;

    mpvx::LibraryService svc;
    mpvx::LibraryServiceCallbacks cbs;
    cbs.on_thumbnail_updates = [&](std::vector<mpvx::ThumbnailUpdate> updates) {
        std::lock_guard lk(mu);
        for (const auto& u : updates) {
            if (u.invalidated) ++invalid_count;
            else if (u.has_pixels) ++thumb_count;
        }
        cv.notify_all();
    };
    cbs.on_schedule_ui_flush = [&]() { svc.flush_pending_updates_on_gui_thread(); };
    svc.initialize(std::move(cbs), {local_dir.string()}, state_dir, cache_dir, /*enable_thumb_workers=*/true);

    slint::SharedPixelBuffer<slint::Rgba8Pixel> blue_frame(320, 180);
    for (auto& p : std::span(blue_frame.begin(), blue_frame.width() * blue_frame.height())) {
        p = slint::Rgba8Pixel{10, 20, 240, 255};
    }

    auto cache_hex = [](const std::string& p) {
        const auto ftime = std::filesystem::last_write_time(p);
        const int64_t mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();
        const uint64_t fsize = std::filesystem::file_size(p);
        return mpvx::format_cache_key_hex(mpvx::compute_media_cache_key(p, mtime_ns, fsize));
    };
    const auto plain_mpxt = cache_dir / "thumbnails" / (cache_hex(plain_vid) + ".mpxt");
    const auto cover_mpxt = cache_dir / "thumbnails" / (cache_hex(cover_vid) + ".mpxt");

    // 1. Below start threshold: save_playback_frame is ignored
    svc.record_playback_progress(plain_vid, 2.0, 1000.0, true);
    svc.save_playback_frame(plain_vid, blue_frame);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_FALSE(std::filesystem::exists(plain_mpxt));

    // 2. capture_playback_frames == false: ignored even when in-progress
    svc.record_playback_progress(plain_vid, 300.0, 1000.0, true);
    auto whc = svc.watch_history_config();
    whc.capture_playback_frames = false;
    svc.set_watch_history_config(whc);
    svc.save_playback_frame(plain_vid, blue_frame);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK_FALSE(std::filesystem::exists(plain_mpxt));

    // 3. Re-enable capture: plain video saves live frame, sidecar-covered video is preserved!
    whc.capture_playback_frames = true;
    svc.set_watch_history_config(whc);
    svc.record_playback_progress(cover_vid, 300.0, 1000.0, true);
    svc.save_playback_frame(cover_vid, blue_frame);
    svc.save_playback_frame(plain_vid, blue_frame);
    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] {
            return std::filesystem::exists(plain_mpxt);
        }));
    }
    // Sidecar cover was never overwritten by the blue playback frame
    if (auto cm = mpvx::read_mpxt_thumbnail(cover_mpxt)) {
        CHECK(cm->begin()[0].b != 240);
    }

    // 4. Completing/marking watched reverts the playback-captured .mpxt/.mpxh and notifies UI
    svc.mark_watched(plain_vid, true);
    {
        std::unique_lock lk(mu);
        REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] {
            return invalid_count >= 1;
        }));
    }
    CHECK_FALSE(std::filesystem::exists(plain_mpxt));

    svc.shutdown();
}

// --- Fuzzy search with folder results (docs/video-picker-ui-spec.md §8.5) ---------------------

namespace {

std::vector<std::string> raw_names(const mpvx::LibraryViewSnapshot& s) {
    std::vector<std::string> out;
    for (const auto& v : s.direct_videos) out.emplace_back(s.arena.view(v.raw_name));
    return out;
}

std::vector<std::string> shelf_titles(const mpvx::LibraryViewSnapshot& s) {
    std::vector<std::string> out;
    for (const auto& sh : s.shelves) out.emplace_back(s.arena.view(sh.title));
    return out;
}

bool searched(const mpvx::LibraryViewSnapshot& s, std::string_view q) {
    return s.shelves_complete && s.arena.view(s.search_query) == q;
}

} // namespace

TEST_CASE("Search: fuzzy matches rank best first and reach nested folders", "[library][search]") {
    QueueLib lib("search_rank");
    write_dummy_file(lib.root / "Animatrix.mkv");
    write_dummy_file(lib.root / "Zz Matrix.mkv");
    write_dummy_file(lib.root / "Interstellar.mkv");
    write_dummy_file(lib.root / "Deep" / "Er" / "Still" / "Matrix Hidden.mkv");
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.direct_videos.size() == 3; }));

    lib.svc.set_search_query("matrix");
    auto snap = lib.sink.wait([](const auto& s) { return searched(s, "matrix"); });
    REQUIRE(snap);
    const auto names = raw_names(*snap);
    REQUIRE(names.size() == 3);
    // Word-start matches beat the mid-word "Animatrix", whatever the name order says.
    REQUIRE(names.back() == "Animatrix.mkv");
    REQUIRE(std::ranges::find(names, std::string("Matrix Hidden.mkv")) != names.end());
    REQUIRE(snap->direct_videos.front().match_score > snap->direct_videos.back().match_score);

    // Letters in order, with gaps.
    lib.svc.set_search_query("intrstlr");
    snap = lib.sink.wait([](const auto& s) { return searched(s, "intrstlr"); });
    REQUIRE(snap);
    REQUIRE(raw_names(*snap) == std::vector<std::string>{"Interstellar.mkv"});
}

TEST_CASE("Search: matching folders become shelves showing their whole contents", "[library][search]") {
    QueueLib lib("search_folders");
    write_dummy_file(lib.root / "Anime" / "Frieren" / "01.mkv");
    write_dummy_file(lib.root / "Anime" / "Frieren" / "02.mkv");
    write_dummy_file(lib.root / "Anime" / "Other" / "Frieren Movie.mkv");
    write_dummy_file(lib.root / "Films" / "Dune.mkv");
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.shelves.size() == 2; }));

    lib.svc.set_search_query("frieren");
    auto snap = lib.sink.wait([](const auto& s) { return searched(s, "frieren"); });
    REQUIRE(snap);
    // The folder is a result, titled with its path below the search root...
    REQUIRE(shelf_titles(*snap) == std::vector<std::string>{"Anime › Frieren"});
    REQUIRE(snap->shelves[0].total_count == 2);
    REQUIRE(snap->arena.view(snap->shelves[0].folder_path) == (lib.root / "Anime" / "Frieren").string());
    // ...and the grid holds videos whose own names match; "01.mkv" isn't one of them.
    REQUIRE(raw_names(*snap) == std::vector<std::string>{"Frieren Movie.mkv"});

    // The folder's shelf queue is the folder, unfiltered, not a Search queue.
    const std::string clicked(snap->arena.view(snap->shelves[0].items[0].path));
    auto req = mpvx::app::build_picker_queue(*snap, snap->arena.view(snap->shelves[0].folder_path), clicked);
    REQUIRE(req.source.kind == mpvx::QueueSourceKind::Shelf);
    REQUIRE(req.resolve.has_value());
    REQUIRE(lib.resolve(*req.resolve).items.size() == 2);

    // A folder name plus a file name: the folder counts as context for the file.
    lib.svc.set_search_query("frieren 02");
    snap = lib.sink.wait([](const auto& s) { return searched(s, "frieren 02"); });
    REQUIRE(snap);
    REQUIRE(raw_names(*snap) == std::vector<std::string>{"02.mkv"});

    // Top-level folders match too.
    lib.svc.set_search_query("films");
    snap = lib.sink.wait([](const auto& s) { return searched(s, "films"); });
    REQUIRE(snap);
    REQUIRE(shelf_titles(*snap) == std::vector<std::string>{"Films"});
    REQUIRE(snap->direct_videos.empty());
}

TEST_CASE("Search: a query matching nothing leaves no videos and no shelves", "[library][search]") {
    QueueLib lib("search_none");
    write_dummy_file(lib.root / "Sub" / "Alpha.mkv");
    write_dummy_file(lib.root / "Beta.mkv");
    lib.start();
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.direct_videos.size() == 1; }));
    lib.svc.set_search_query("zzqq");
    auto snap = lib.sink.wait([](const auto& s) { return searched(s, "zzqq"); });
    REQUIRE(snap);
    REQUIRE(snap->direct_videos.empty());
    REQUIRE(snap->shelves.empty());
}

TEST_CASE("Document picker MIME types follow the first filter (Android SAF, android-port-spec §6.3)",
          "[file-dialog][android]") {
    using mpvx::DialogRequest;
    REQUIRE(mpvx::picker_mime_types(DialogRequest{.title = "", .directory = false, .start_dir = {},
                                                  .filters = mpvx::video_file_filters()}) ==
            std::vector<std::string>{"video/*"});
    REQUIRE(mpvx::picker_mime_types(DialogRequest{.title = "", .directory = false, .start_dir = {},
                                                  .filters = mpvx::subtitle_file_filters()}) ==
            std::vector<std::string>{"*/*"});
    const auto json = mpvx::picker_mime_types(DialogRequest{
        .title = "", .directory = false, .start_dir = {}, .filters = {{"OAuth client (JSON)", {"*.json"}}}});
    REQUIRE(std::ranges::find(json, std::string("application/json")) != json.end());
    REQUIRE(mpvx::picker_mime_types(DialogRequest{.title = "", .directory = true, .start_dir = {}, .filters = {}}) ==
            std::vector<std::string>{"*/*"});
}

// ------------------------------------------------------------ what plugins ask for (plugin spec §5.6)

namespace {

std::vector<std::string> titles_of(const mpvx::LibraryPage& page) {
    std::vector<std::string> out;
    for (const auto& e : page.entries) out.push_back((e.is_folder ? "/" : "") + e.title);
    return out;
}
using Kind = mpvx::LibraryQuery::Kind;

} // namespace

TEST_CASE("Query: a folder's list, in pages", "[library][query]") {
    QueueLib lib("query_list");
    for (const char* f : {"b.mkv", "a.mkv", "Show/Show S01E02.mkv", "Show/Show S01E01.mkv", ".hidden/x.mkv", "notes.txt", "Show/Extras/e.mkv"}) write_dummy_file(lib.root / f);
    lib.start();
    const auto top = lib.svc.query({Kind::List, {}, {}, 0, 50});
    REQUIRE(titles_of(top) == std::vector<std::string>{"/Show", "a", "b"});
    REQUIRE_FALSE(top.more);
    REQUIRE(top.entries[0].path == (lib.root / "Show").string());
    REQUIRE(top.entries[1].path == (lib.root / "a.mkv").string());
    REQUIRE(top.entries[1].folder == lib.root.string());

    const auto show = lib.svc.query({Kind::List, {}, top.entries[0].path, 0, 2});
    REQUIRE(titles_of(show) == std::vector<std::string>{"/Extras", "Show · S01E01"});
    REQUIRE(show.more);
    const auto rest = lib.svc.query({Kind::List, {}, top.entries[0].path, 2, 2});
    REQUIRE(titles_of(rest) == std::vector<std::string>{"Show · S01E02"});
    REQUIRE_FALSE(rest.more);
    REQUIRE(lib.svc.query({Kind::List, {}, {}, 99, 2}).entries.empty());  // E-32
    REQUIRE(lib.svc.query({Kind::List, {}, "/usr", 0, 50}).entries.empty());  // not in the library

    // Several roots: they are the top.
    std::filesystem::create_directories(lib.tmp.path / "second");
    lib.svc.set_roots({lib.root.string(), (lib.tmp.path / "second").string()});
    const auto roots = lib.svc.query({Kind::List, {}, {}, 0, 50});
    REQUIRE(titles_of(roots) == std::vector<std::string>{"/root", "/second"});
    REQUIRE(roots.entries[0].folder.empty());
}

TEST_CASE("Query: search finds videos and folders, the best first", "[library][query]") {
    QueueLib lib("query_search");
    for (const char* f : {"Frieren/Season 1/ep1.mkv", "Movies/Frieren the Movie.mkv", "Movies/Other.mkv"}) write_dummy_file(lib.root / f);
    lib.start();
    const auto found = lib.svc.query({Kind::Search, "frieren", {}, 0, 50});
    auto titles = titles_of(found);
    std::ranges::sort(titles);
    REQUIRE(titles == std::vector<std::string>{"/Frieren", "Frieren the Movie"});
    for (const auto& e : found.entries) {
        REQUIRE(e.folder == (e.is_folder ? lib.root : lib.root / "Movies").string());
    }
    const auto second = lib.svc.query({Kind::Search, "frieren", {}, 1, 1});
    REQUIRE(titles_of(second) == std::vector<std::string>{titles_of(found)[1]});
    REQUIRE_FALSE(second.more);
    const auto one = lib.svc.query({Kind::Search, "frieren", {}, 0, 1});
    REQUIRE(one.entries.size() == 1);
    REQUIRE(one.more);
    REQUIRE(one.entries[0].title == found.entries[0].title);
    REQUIRE(lib.svc.query({Kind::Search, "", {}, 0, 50}).entries.empty());  // E-33
    REQUIRE(lib.svc.query({Kind::Search, "nothing like it", {}, 0, 50}).entries.empty());
    // What is on screen didn't change.
    REQUIRE(lib.sink.wait([](const auto& s) { return s.shelves_complete && s.search_query.length == 0; }));
}

TEST_CASE("Query: continue watching, newest first, without web addresses", "[library][query]") {
    QueueLib lib("query_continue");
    for (const char* f : {"a.mkv", "b.mkv", "done.mkv"}) write_dummy_file(lib.root / f);
    write_dummy_file(lib.tmp.path / "outside.mkv");
    lib.start();
    const auto watch = [&](const std::string& path, double at) {
        lib.svc.record_playback_progress(path, at, 1000.0, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // the history counts seconds
    };
    watch((lib.root / "a.mkv").string(), 300);
    watch("https://user:secret@example.com/v.mkv", 300);
    watch((lib.tmp.path / "outside.mkv").string(), 400);
    lib.svc.mark_watched((lib.root / "done.mkv").string(), true);
    watch((lib.root / "b.mkv").string(), 500);
    const auto page = lib.svc.query({Kind::ContinueWatching, {}, {}, 0, 50});
    REQUIRE(titles_of(page) == std::vector<std::string>{"b", "outside", "a"});
    REQUIRE(page.entries[0].position == Catch::Approx(500));
    REQUIRE(page.entries[0].duration == Catch::Approx(1000));
    REQUIRE(page.entries[0].folder == lib.root.string());
    REQUIRE(page.entries[1].folder.empty());
    const auto first = lib.svc.query({Kind::ContinueWatching, {}, {}, 0, 2});
    REQUIRE(titles_of(first) == std::vector<std::string>{"b", "outside"});
    REQUIRE(first.more);
}

TEST_CASE("Query: a playlist in its order, in pages, with what is gone", "[library][query][playlists]") {
    QueueLib lib("query_playlist");
    for (const char* f : {"Show S01E01.mkv", "Show S01E02.mkv"}) write_dummy_file(lib.root / f);
    write_dummy_file(lib.tmp.path / "outside.mkv");
    const std::string ep1 = (lib.root / "Show S01E01.mkv").string(), ep2 = (lib.root / "Show S01E02.mkv").string();
    auto reader = std::make_shared<FakePlaylists>();
    mpvx::Playlist p;
    p.id = "p";
    p.name = "Rewatch";
    p.entries = {entry_of("1", ep2, "stored"), entry_of("2", (lib.root / "gone.mkv").string(), "Gone"), entry_of("3", ep1, "stored"),
                 entry_of("4", "https://example.com/v", "Web"), entry_of("5", (lib.tmp.path / "outside.mkv").string(), "stored"), entry_of("6", ep2, "stored")};
    reader->lists.push_back(p);
    lib.svc.set_playlist_reader(reader);
    lib.start();
    const auto all = lib.svc.query({Kind::Playlist, {}, "p", 0, 50});
    REQUIRE(titles_of(all) == std::vector<std::string>{"Show · S01E02", "Gone", "Show · S01E01", "Web", "outside", "Show · S01E02"});
    REQUIRE_FALSE(all.more);
    std::vector<bool> available;
    for (const auto& e : all.entries) available.push_back(e.available);
    REQUIRE(available == std::vector<bool>{true, false, true, true, true, true});
    REQUIRE(all.entries[0].path == ep2);
    REQUIRE(all.entries[0].folder == lib.root.string());
    REQUIRE(all.entries[4].folder.empty());

    const auto middle = lib.svc.query({Kind::Playlist, {}, "p", 1, 2});
    REQUIRE(titles_of(middle) == std::vector<std::string>{"Gone", "Show · S01E01"});
    REQUIRE(middle.more);
    const auto last = lib.svc.query({Kind::Playlist, {}, "p", 4, 2});
    REQUIRE(last.entries.size() == 2);
    REQUIRE_FALSE(last.more);
    REQUIRE(lib.svc.query({Kind::Playlist, {}, "p", 99, 2}).entries.empty());
    REQUIRE(lib.svc.query({Kind::Playlist, {}, "nope", 0, 50}).entries.empty());
}

TEST_CASE("Query: the player's file as bytes, and changes of the library", "[library][query]") {
    QueueLib lib("query_range");
    write_dummy_file(lib.root / "a.mkv");
    std::atomic<int> changes{0};
    std::filesystem::create_directories(lib.root);
    mpvx::LibraryServiceCallbacks callbacks;
    callbacks.on_changed = [&] { ++changes; };
    lib.svc.initialize(std::move(callbacks), {lib.root.string()}, lib.tmp.path / "state", lib.tmp.path / "cache", false);
    REQUIRE(changes == 0);
    lib.svc.request_refresh();
    lib.svc.set_roots({lib.root.string()});
    REQUIRE(changes == 2);

    const auto file = lib.svc.open_range((lib.root / "a.mkv").string());
    REQUIRE(file);
    REQUIRE((*file)->size() == std::filesystem::file_size(lib.root / "a.mkv"));
    REQUIRE(lib.svc.open_range((lib.root / "gone.mkv").string()).error() == mpvx::OpenRangeError::Unavailable);
    REQUIRE(lib.svc.open_range(lib.root.string()).error() == mpvx::OpenRangeError::Unavailable);
    REQUIRE(lib.svc.open_range("https://example.com/v").error() == mpvx::OpenRangeError::NotAFile);
    REQUIRE(lib.svc.open_range("gdrive://1/file/abc").error() == mpvx::OpenRangeError::Unavailable);  // no such account
}
