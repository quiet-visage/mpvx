// gdrive:// streaming (docs/google-drive-spec.md §5, §12.1 "DriveStream", §12.2 libmpv integration).
#include "cloud/drive_stream.hpp"
#include "cloud/oauth.hpp"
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
        int64_t total = 0;
        while (true) {
            const int64_t n = s.read(buf.data(), buf.size());
            if (n <= 0) {
                got.set_value(n);
                return;
            }
            total += n;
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

    test::CloudTempDir tmp("mpv");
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
    REQUIRE(test::wait_until([&] {
        char* t = mpv_get_property_string(h, "media-title");
        const bool ok = t && std::string_view(t) == "My Clip.mkv";  // force-media-title from the Drive name
        mpv_free(t);
        return ok;
    }, std::chrono::seconds(5)));

    for (const double pct : {10.0, 50.0, 90.0}) {
        if (pct == 50.0) g.fail({.path_prefix = "/drive/v3/files/clip1", .status = 401, .reason = "authError", .count = 1, .only_media = true});
        const std::string target = std::format("{}", pct);
        const char* seek[] = {"seek", target.c_str(), "absolute-percent", nullptr};
        REQUIRE(mpv_command(h, seek) >= 0);
        REQUIRE(wait_event(h, MPV_EVENT_PLAYBACK_RESTART));
        double pos = 0;
        mpv_get_property(h, "time-pos", MPV_FORMAT_DOUBLE, &pos);
        INFO(pct);
        REQUIRE(std::abs(pos - duration * pct / 100.0) < 2.0);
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
