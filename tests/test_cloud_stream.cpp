// gdrive:// streaming (docs/google-drive-spec.md §5, §12.1 "DriveStream", §12.2 libmpv integration).
#include "cloud/drive_stream.hpp"
#include "cloud/oauth.hpp"
#include "mpvx/cloud.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/renderer.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"

#include <mpv/client.h>

#include <catch2/catch_test_macros.hpp>

#include <future>
#include <random>
#include <thread>

using namespace mpvx;
using namespace mpvx::cloud;

namespace {

std::shared_ptr<DriveApi> api_for(test::FakeGoogle& g) {
    auto ep = g.endpoints();
    auto tp = std::make_shared<TokenProvider>([ep]() -> cloud::Result<std::pair<std::string, int64_t>> {
        auto t = oauth::refresh(ep, "cid", "secret", "rt-1");
        if (!t) return std::unexpected(t.error());
        return std::pair{t->access_token, t->expires_in};
    }, TokenProvider::Clock{}, 0.0);
    return std::make_shared<DriveApi>(ep, tp, 0.0);
}

std::string pattern(std::size_t n) {
    std::string s(n, '\0');
    std::mt19937 rng(42);
    for (auto& c : s) c = static_cast<char>(rng());
    return s;
}

std::string read_all(DriveStream& s, std::size_t chunk = 65536) {
    std::string out;
    std::string buf(chunk, '\0');
    while (true) {
        const int64_t n = s.read(buf.data(), buf.size());
        if (n <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return out;
}

StreamParams small_windows() {
    StreamParams p;
    p.first_window = 64 * 1024;
    p.max_window = 256 * 1024;
    p.backoff_scale = 0.0;
    p.retry_budget = std::chrono::milliseconds(3000);
    return p;
}

} // namespace

TEST_CASE("DriveStream reads a whole file with slow-start windows", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(1'500'000);
    g.add_file({.id = "vid1", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
    DriveStream s(api_for(g), "vid1", content.size(), false, small_windows());
    REQUIRE(s.size() == static_cast<int64_t>(content.size()));
    REQUIRE(read_all(s) == content);
    const auto sizes = s.window_sizes();
    REQUIRE(sizes.size() >= 4);
    REQUIRE(sizes[0] == 64 * 1024);
    REQUIRE(sizes[1] == 128 * 1024);
    REQUIRE(sizes[2] == 256 * 1024);
    REQUIRE(sizes[3] <= 256 * 1024);  // capped
    REQUIRE_FALSE(s.error());
    char b;
    REQUIRE(s.read(&b, 1) == 0);  // EOF
}

TEST_CASE("DriveStream seeks inside and outside the buffer", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(2'000'000);
    g.add_file({.id = "vid2", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
    DriveStream s(api_for(g), "vid2", content.size(), false, small_windows());
    std::string buf(1000, '\0');
    REQUIRE(s.read(buf.data(), 1000) == 1000);
    REQUIRE(buf == content.substr(0, 1000));
    // Inside the first window: no new request.
    REQUIRE(s.seek(5000) == 5000);
    REQUIRE(s.read(buf.data(), 1000) == 1000);
    REQUIRE(buf == content.substr(5000, 1000));
    // Far away: slow start restarts at the new offset.
    const auto before = s.window_sizes().size();
    REQUIRE(s.seek(1'800'000) == 1'800'000);
    int64_t n = s.read(buf.data(), 1000);
    REQUIRE(n > 0);
    REQUIRE(std::string_view(buf.data(), static_cast<std::size_t>(n)) == std::string_view(content).substr(1'800'000, static_cast<std::size_t>(n)));
    const auto sizes = s.window_sizes();
    REQUIRE(sizes.size() > before);
    REQUIRE(std::ranges::find(sizes.begin() + static_cast<std::ptrdiff_t>(before), sizes.end(), 64 * 1024) != sizes.end());
    REQUIRE(s.seek(-1) < 0);
    REQUIRE(s.seek(static_cast<int64_t>(content.size()) + 1) < 0);
    REQUIRE(s.seek(static_cast<int64_t>(content.size())) == static_cast<int64_t>(content.size()));
    REQUIRE(s.read(buf.data(), 10) == 0);
}

TEST_CASE("DriveStream integrity checks", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(300'000);
    SECTION("Content-Range total changed: the file was replaced") {
        g.add_file({.id = "vid3", .name = "v.mkv", .mime = "video/x-matroska", .content = content, .size_override = content.size() + 7});
        DriveStream s(api_for(g), "vid3", content.size(), false, small_windows());
        std::string buf(1000, '\0');
        REQUIRE(s.read(buf.data(), buf.size()) == -1);
        REQUIRE(s.error()->code == ErrorCode::FileChanged);
        REQUIRE(s.error()->message == "This file changed on Drive. Reopen it to play the new version.");
    }
    SECTION("A 200 for an offset > 0 is an error, never a silent read from byte 0") {
        g.add_file({.id = "vid4", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
        g.set_ignore_range(true);
        DriveStream s(api_for(g), "vid4", content.size(), false, small_windows());
        REQUIRE(s.seek(100'000) == 100'000);
        std::string buf(1000, '\0');
        REQUIRE(s.read(buf.data(), buf.size()) == -1);
        REQUIRE(s.error());
    }
    SECTION("404 maps to NotFound") {
        DriveStream s(api_for(g), "missing", content.size(), false, small_windows());
        std::string buf(10, '\0');
        REQUIRE(s.read(buf.data(), buf.size()) == -1);
        REQUIRE(s.error()->code == ErrorCode::NotFound);
    }
}

TEST_CASE("DriveStream recovers from 401 and transient failures", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(600'000);
    g.add_file({.id = "vid5", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
    auto api = api_for(g);
    // First request: an expired token; then a 503 and a reset connection.
    g.fail({.path_prefix = "/drive/v3/files/vid5", .status = 401, .reason = "authError", .count = 1, .only_media = true});
    g.fail({.path_prefix = "/drive/v3/files/vid5", .status = 503, .reason = "backendError", .count = 1, .only_media = true});
    g.fail({.path_prefix = "/drive/v3/files/vid5", .status = 0, .reason = "", .count = 1, .only_media = true});
    DriveStream s(api, "vid5", content.size(), false, small_windows());
    REQUIRE(read_all(s) == content);
    REQUIRE_FALSE(s.error());
    REQUIRE(g.refreshes() >= 2);  // initial token + the refresh after the 401
}

TEST_CASE("Cancel unblocks a blocked reader quickly", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(4'000'000);
    g.add_file({.id = "vid6", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
    g.set_trickle_ms(200);  // 16 KiB per 200 ms: the reader blocks
    DriveStream s(api_for(g), "vid6", content.size(), false, small_windows());
    std::promise<int64_t> got;
    std::thread reader([&] {
        std::string buf(2'000'000, '\0');
        while (true) {
            const int64_t n = s.read(buf.data(), buf.size());
            if (n <= 0) {
                got.set_value(n);
                return;
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto t0 = std::chrono::steady_clock::now();
    s.cancel();
    auto f = got.get_future();
    REQUIRE(f.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready);
    REQUIRE(f.get() == -1);
    REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(150));
    reader.join();
}

TEST_CASE("DriveRangeReader serves the cover probe", "[cloud][stream]") {
    test::FakeGoogle g;
    const std::string content = pattern(1'000'000);
    g.add_file({.id = "vid7", .name = "v.mkv", .mime = "video/x-matroska", .content = content});
    DriveRangeReader r(api_for(g), "vid7", content.size());
    std::array<std::byte, 16> buf{};
    REQUIRE(r.read_at(500'000, buf) == 16u);
    REQUIRE(std::memcmp(buf.data(), content.data() + 500'000, 16) == 0);
    REQUIRE(r.read_at(500'016, buf) == 16u);  // from the cached window
    REQUIRE(g.count("GET", "/drive/v3/files/vid7") == 1);
    REQUIRE(r.read_at(content.size() - 4, buf) == 4u);
    REQUIRE(r.read_at(content.size(), buf) == 0u);
}

// --- libmpv + gdrive:// + fake_google (§12.2) ------------------------------------------------

namespace {

bool wait_event(mpv_handle* h, mpv_event_id want, double timeout_s = 15.0) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_s);
    while (std::chrono::steady_clock::now() < end) {
        mpv_event* e = mpv_wait_event(h, 0.1);
        if (e->event_id == want) return true;
        if (e->event_id == MPV_EVENT_END_FILE && want != MPV_EVENT_END_FILE) {
            const auto* ef = static_cast<mpv_event_end_file*>(e->data);
            if (ef->reason == MPV_END_FILE_REASON_ERROR) return false;
        }
    }
    return false;
}

template <typename T>
cloud::Result<T> await(const std::function<void(Callback<T>)>& start) {
    auto p = std::make_shared<std::promise<cloud::Result<T>>>();
    auto f = p->get_future();
    start([p](cloud::Result<T> r) { p->set_value(std::move(r)); });
    if (f.wait_for(std::chrono::seconds(15)) != std::future_status::ready) return fail(ErrorCode::Timeout, "test timeout");
    return f.get();
}

} // namespace

TEST_CASE("libmpv plays and seeks a gdrive:// file, surviving a 401", "[cloud][stream][integration]") {
    std::ifstream in(std::filesystem::path(MPVX_TEST_DATA_DIR) / "clip.mkv", std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string clip = ss.str();
    REQUIRE(clip.size() > 10'000);

    test::TempDir tmp("mpv");
    test::FakeGoogle g;
    g.add_file({.id = "clip1", .name = "My Clip.mkv", .mime = "video/x-matroska", .parents = {"0ARootFolder"}, .content = clip});
    CloudOptions o;
    o.state_dir = tmp.path / "state";
    o.cache_dir = tmp.path / "cache";
    o.endpoints = g.endpoints();
    o.force_file_secrets = true;
    o.open_browser = test::fake_browser(g);
    o.backoff_scale = 0.0;
    auto svc = CloudService::create(o);
    REQUIRE(await<std::string>([&](Callback<std::string> cb) { svc->import_client(test::read_fixture("client_secret_installed.json"), cb); }));
    auto acct = await<Account>([&](Callback<Account> cb) { svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb); });
    REQUIRE(acct);

    mpv_handle* h = mpv_create();
    REQUIRE(h);
    mpv_set_option_string(h, "vo", "null");
    mpv_set_option_string(h, "ao", "null");
    mpv_set_option_string(h, "ytdl", "no");
    mpv_set_option_string(h, "load-scripts", "no");
    mpv_set_option_string(h, "keep-open", "yes");
    REQUIRE(mpv_initialize(h) >= 0);
    svc->register_gdrive(h, /*is_player=*/true);

    const std::string uri = std::format("gdrive://{}/file/clip1", acct->id);
    const char* cmd[] = {"loadfile", uri.c_str(), "replace", "-1", "cache=yes", nullptr};
    REQUIRE(mpv_command(h, cmd) >= 0);
    REQUIRE(wait_event(h, MPV_EVENT_FILE_LOADED));
    double duration = 0;
    mpv_get_property(h, "duration", MPV_FORMAT_DOUBLE, &duration);
    REQUIRE(duration > 9.0);
    const auto named = [&] {
        char* t = mpv_get_property_string(h, "media-title");
        const bool ok = t && std::string_view(t) == "My Clip.mkv";  // force-media-title from the Drive name
        mpv_free(t);
        return ok;
    };
    REQUIRE(test::wait_until(named, std::chrono::seconds(5)));

    // The subtitles next to it don't give the video their name.
    g.add_file({.id = "sub1", .name = "My Clip.en.srt", .mime = "application/x-subrip", .parents = {"0ARootFolder"},
                .content = "1\n00:00:00,000 --> 00:00:01,000\nHello\n\n"});
    const std::string subtitles = std::format("gdrive://{}/file/sub1", acct->id);
    const char* add[] = {"sub-add", subtitles.c_str(), "auto", nullptr};
    REQUIRE(mpv_command(h, add) >= 0);
    REQUIRE_FALSE(test::wait_until([&] { return !named(); }, std::chrono::milliseconds(300)));

    for (const int pct : {10, 50, 90}) {
        if (pct == 50) g.fail({.path_prefix = "/drive/v3/files/clip1", .status = 401, .reason = "authError", .count = 1, .only_media = true});
        const std::string target = std::format("{}", pct);
        const char* seek[] = {"seek", target.c_str(), "absolute-percent", nullptr};
        REQUIRE(mpv_command(h, seek) >= 0);
        REQUIRE(wait_event(h, MPV_EVENT_PLAYBACK_RESTART));
        double pos = 0;
        mpv_get_property(h, "time-pos", MPV_FORMAT_DOUBLE, &pos);
        INFO(pct);
        REQUIRE(std::abs(pos - duration * static_cast<double>(pct) / 100.0) < 2.0);
    }
    REQUIRE_FALSE(svc->last_stream_error(uri));

    // An unknown file fails to open with the "no longer available" message.
    const std::string missing = std::format("gdrive://{}/file/nope", acct->id);
    const char* cmd2[] = {"loadfile", missing.c_str(), "replace", nullptr};
    REQUIRE(mpv_command(h, cmd2) >= 0);
    REQUIRE(wait_event(h, MPV_EVENT_END_FILE));
    REQUIRE(test::wait_until([&] { return svc->last_stream_error(missing).has_value(); }, std::chrono::seconds(5)));
    REQUIRE(svc->last_stream_error(missing)->message == "This file is no longer available to me@example.com.");

    mpv_terminate_destroy(h);
    svc->shutdown();
}

TEST_CASE("thumbnail_at_size rewrites Drive thumbnail size suffix", "[cloud][api]") {
    REQUIRE(thumbnail_at_320("https://lh3.googleusercontent.com/abc=s220") ==
            "https://lh3.googleusercontent.com/abc=s320");
    REQUIRE(thumbnail_at_size("https://lh3.googleusercontent.com/abc=s220", 1280) ==
            "https://lh3.googleusercontent.com/abc=s1280");
    REQUIRE(thumbnail_at_size("https://lh3.googleusercontent.com/abc", 1280) ==
            "https://lh3.googleusercontent.com/abc=s1280");
}

TEST_CASE("End-to-end gdrive:// resume starts at saved position without 0.0 clobber and stores captured frame",
          "[cloud][stream][resume][integration]") {
    std::ifstream in(std::filesystem::path(MPVX_TEST_DATA_DIR) / "clip.mkv", std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string clip = ss.str();
    REQUIRE(clip.size() > 10'000);

    test::TempDir tmp("gdrive_resume");
    test::FakeGoogle g;
    g.add_file({.id = "clipR1", .name = "Resume Clip.mkv", .mime = "video/x-matroska",
                .parents = {"0ARootFolder"}, .content = clip});
    CloudOptions o;
    o.state_dir = tmp.path / "state";
    o.cache_dir = tmp.path / "cache";
    o.endpoints = g.endpoints();
    o.force_file_secrets = true;
    o.open_browser = test::fake_browser(g);
    o.backoff_scale = 0.0;
    auto svc = CloudService::create(o);
    REQUIRE(await<std::string>([&](Callback<std::string> cb) {
        svc->import_client(test::read_fixture("client_secret_installed.json"), cb);
    }));
    auto acct = await<Account>([&](Callback<Account> cb) {
        svc->sign_in("c1", std::nullopt, ScopeSet::ReadAndAppFiles, cb);
    });
    REQUIRE(acct);

    const std::string root_uri = std::format("gdrive://{}/root", acct->id);
    const std::string file_uri = std::format("gdrive://{}/file/clipR1", acct->id);

    // Sync Drive index so LibraryService can resolve file_uri -> cache_key.
    svc->refresh(/*force=*/true);

    std::mutex ui_mu;
    std::condition_variable ui_cv;
    bool got_thumb = false;
    bool got_hero = false;
    std::string captured_id_hex;

    mpvx::LibraryService library;
    library.set_source_factory([&](std::string_view uri) { return svc->make_source(uri); });
    mpvx::LibraryServiceCallbacks lib_cbs;
    lib_cbs.on_thumbnail_updates = [&](std::vector<mpvx::ThumbnailUpdate> updates) {
        std::lock_guard lock(ui_mu);
        for (const auto& u : updates) {
            if (u.path == file_uri && u.has_pixels) {
                got_thumb = true;
                captured_id_hex = u.id_hex;
            }
        }
        ui_cv.notify_all();
    };
    lib_cbs.on_hero_still = [&](uint64_t, slint::SharedPixelBuffer<slint::Rgba8Pixel>) {
        std::lock_guard lock(ui_mu);
        got_hero = true;
        ui_cv.notify_all();
    };
    lib_cbs.on_schedule_ui_flush = [&]() { library.flush_pending_updates_on_gui_thread(); };
    library.initialize(std::move(lib_cbs), {root_uri}, tmp.path / "lib_state", tmp.path / "lib_cache", true);

    // Wait for Drive index to contain clipR1.
    REQUIRE(test::wait_until([&] {
        auto src = svc->make_source(root_uri);
        bool found = false;
        if (src) src->visit_file(file_uri, [&](mpvx::SourceEntry&) { found = true; return false; });
        return found;
    }, std::chrono::seconds(10)));

    mpvx::Player player;
    mpvx::PlayerOptions opts;
    opts.on_handle_created = [&](mpv_handle* h) { svc->register_gdrive(h, /*is_player=*/true); };
    REQUIRE(player.initialize(opts).has_value());
    mpv_set_property_string(player.handle(), "ao", "null");
    mpvx::VideoRenderer renderer;
    REQUIRE(renderer.initialize(player.handle(), 320, 180).has_value());

    // 1. Play gdrive:// clip, seek to 50%, capture rendered frame and record progress.
    REQUIRE(player.load_file(file_uri).has_value());
    REQUIRE(test::wait_until([&] { return player.can_record_progress() && player.duration() > 9.0; },
                             std::chrono::seconds(10)));
    const double target_sec = player.duration() * 0.5;
    REQUIRE(player.seek(target_sec, true).has_value());
    REQUIRE(test::wait_until([&] {
        return std::abs(player.time_pos() - target_sec) < 1.5 && renderer.latest_frame().has_value();
    }, std::chrono::seconds(10)));

    const double saved_pos = player.time_pos();
    const double saved_dur = player.duration();
    library.record_playback_progress(file_uri, saved_pos, saved_dur, true);
    auto captured = renderer.latest_frame();
    REQUIRE(captured.has_value());
    library.save_playback_frame(file_uri, std::move(*captured));

    {
        std::unique_lock lock(ui_mu);
        REQUIRE(ui_cv.wait_for(lock, std::chrono::seconds(10), [&] { return got_thumb && got_hero; }));
    }
    REQUIRE_FALSE(captured_id_hex.empty());
    REQUIRE(std::filesystem::exists(tmp.path / "lib_cache" / "thumbnails" / (captured_id_hex + ".mpxt")));
    REQUIRE(std::filesystem::exists(tmp.path / "lib_cache" / "thumbnails" / (captured_id_hex + ".mpxh")));

    // 2. Stop and resume from saved watch entry: must land near saved_pos and never record ~0.0.
    renderer.suspend_output();
    REQUIRE(player.stop().has_value());
    REQUIRE(test::wait_until([&] { return player.state() == mpvx::PlaybackState::Idle; }, std::chrono::seconds(5)));

    std::atomic<bool> saw_clobber_zero{false};
    mpvx::PlayerCallbacks pcbs;
    pcbs.on_time_pos = [&](double pos) {
        if (player.can_record_progress() && pos < 1.0) {
            saw_clobber_zero.store(true);
        }
    };
    player.set_callbacks(std::move(pcbs));

    const auto entry = library.get_watch_entry(file_uri);
    REQUIRE(entry.has_value());
    REQUIRE(entry->is_in_progress());
    player.set_pending_resume(entry->position_sec);
    REQUIRE(player.load_file(file_uri).has_value());
    REQUIRE(test::wait_until([&] { return player.can_record_progress(); }, std::chrono::seconds(10)));
    REQUIRE_FALSE(saw_clobber_zero.load());
    REQUIRE(std::abs(player.time_pos() - saved_pos) < 2.0);

    renderer.shutdown();
    player.shutdown();
    library.shutdown();
    svc->shutdown();
}
