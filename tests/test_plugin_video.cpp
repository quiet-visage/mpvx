// A plugin that provides videos, with the real library and the real player
// (docs/plugin-system-spec.md §8, §9, §12.3).
#include "app/plugin_bridge.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"
#include "support/media_util.hpp"
#include "support/range_server.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

using namespace mpvx::test;
using namespace std::chrono_literals;
using mpvx::plugin::LibraryFolderView;
using mpvx::plugin::PluginState;
namespace fs = std::filesystem;
namespace plugin = mpvx::plugin;

namespace {

constexpr const char* kRoot = "foo://1/top";

struct World {
    TempDir tmp{"plugin-video"};
    std::string content = read_text(write_wav(tmp.path / "a.wav", 600));  // 4.6 MiB, so more than one request
    RangeServer server;
    plugin::HostOptions options;
    std::mutex mu;
    std::vector<std::string> user;
    std::shared_ptr<mpvx::Player> player = std::make_shared<mpvx::Player>();
    std::shared_ptr<mpvx::LibraryService> library = std::make_shared<mpvx::LibraryService>();
    std::shared_ptr<plugin::PluginHost> host;

    explicit World(bool isolated, std::string_view more = "", RangeServer::Handler handler = {}) : server(content, std::move(handler)) {
        const fs::path folder = tmp.path / "plugin";
        fs::create_directories(folder);
        fs::copy_file(MPVX_VIDEO_PLUGIN, folder / "main.py");
        std::ofstream(folder / "video.json") << std::format(R"({{"url":"{}","size":{},"name":"Movie.wav"{}}})", server.url(), content.size(), more);
        std::ofstream(folder / "mpvx-plugin.json")
            << R"({"id":"foo","name":"Foo","version":"1.0.0","protocol":1,"run":{"runtime":"python3","entry":"main.py"},"activation":["scheme","command"],
                   "permissions":["library.provide"],"stream_hosts":["video.example.com"],"links":["https://foo.example.com/v/*"],
                   "schemes":[{"scheme":"foo","file":"foo://{space}/file/{id}","folder":"foo://{space}/folder/{id}","roots":["foo://{space}/top"],"history_key":"foo:{id}"}]})";
        options.state_dir = tmp.path / "state";
        options.cache_dir = tmp.path / "cache";
        options.data_dir = tmp.path / "data";
        options.runtime_dir = tmp.path / "run";
        options.launcher = MPVX_PLUGIN_LAUNCH;
        options.dev = plugin::DevPlugin{folder, isolated};
        options.allow_loopback_http = true;
        options.time_scale = 0.5;
    }
    void start(bool with_library = true) {
        plugin::AppBridge bridge;
        bridge.library_roots = [this] {
            std::lock_guard lock(mu);
            return user;
        };
        bridge.change_library_roots = [this](const std::vector<std::string>& add, const std::vector<std::string>&) {
            std::lock_guard lock(mu);
            user.append_range(add);
        };
        bridge.sources_changed = [lib = std::weak_ptr(library), this] {
            if (const auto l = lib.lock()) l->set_roots(roots());
        };
        host = plugin::PluginHost::create(options, std::move(bridge));
        library->set_source_factory([h = host](std::string_view uri) { return h->make_source(uri); });
        library->set_mpv_handle_hook([h = host](mpv_handle* m) { (void)h->register_schemes(m, false); });
        if (with_library) library->initialize({}, roots(), tmp.path / "library-state", tmp.path / "library-cache", false);
        mpvx::PlayerOptions o = silent_options();
        o.on_handle_created = [h = host](mpv_handle* m) { REQUIRE(h->register_schemes(m, true)); };
        REQUIRE(player->initialize(o));
        host->app_ready();
    }
    ~World() {
        if (!host) return;
        host->begin_shutdown();
        player->shutdown();
        host->shutdown();
        library->shutdown();
        mpvx::install_scheme_table(mpvx::SchemeTable::builtin());
    }
    std::vector<std::string> roots() {
        std::lock_guard lock(mu);
        return user;
    }
    PluginState state() const { return host->plugins().empty() ? PluginState::Stopped : host->plugins().front().state; }
    std::string asked() const { return read_text(options.state_dir / "plugins/foo/asked"); }
    std::vector<std::string> found(std::string_view text) const {
        std::vector<std::string> out;
        mpvx::LibraryQuery q;
        q.kind = mpvx::LibraryQuery::Kind::Search;
        q.text = text;
        for (const auto& e : library->query(q).entries) out.push_back(e.path);
        return out;
    }
    bool plays_beyond(double seconds) const {
        return wait_until([&] { return player->media_state().position > seconds; }, 20s);
    }
};

} // namespace

TEST_CASE("Videos from a plugin: its folder is listed, and mpv plays from it", "[plugin][host][video]") {
    const bool isolated = GENERATE(false, true);
    World w(isolated);
    w.user = {kRoot};
    w.start();
    REQUIRE(wait_until([&] { return w.state() == PluginState::Ready || w.state() == PluginState::Blocked; }));
    if (w.state() == PluginState::Blocked) SKIP("bwrap can't isolate plugins on this system: " << w.host->plugins().front().message);

    REQUIRE(wait_until([&] { return w.found("Movie") == std::vector<std::string>{"foo://1/file/a"}; }));
    const LibraryFolderView folder = w.host->library_folder(kRoot);
    REQUIRE(folder.name == "Foo videos");
    REQUIRE(folder.detail == "me");
    REQUIRE(folder.state == LibraryFolderView::State::Ready);

    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(w.plays_beyond(0.1));
    REQUIRE(wait_until([&] { return w.player->media_state().title == "The name"; }));
    REQUIRE(w.server.requests().front().headers.contains("x-key"));
    REQUIRE_FALSE(w.host->last_stream_error("foo://1/file/a"));

    std::promise<std::vector<std::string>> subtitles, linked;
    w.host->find_subtitles("foo://1/file/a", [&](std::vector<std::string> uris) { subtitles.set_value(std::move(uris)); });
    REQUIRE(subtitles.get_future().get() == std::vector<std::string>{"foo://1/file/s"});
    REQUIRE_FALSE(w.asked().contains("source.sidecars"));  // the list has them
    w.host->find_subtitles("foo://1/file/unknown", [&](std::vector<std::string> uris) { linked.set_value(std::move(uris)); });
    REQUIRE(linked.get_future().get() == std::vector<std::string>{"foo://1/file/x"});  // only its own addresses
}

TEST_CASE("Videos from a plugin: one goes on where it was stopped", "[plugin][host][video]") {
    World w(false);
    w.user = {kRoot};
    w.start();
    REQUIRE(wait_until([&] { return w.found("Movie").size() == 1; }));
    const std::string file = "foo://1/file/a";
    REQUIRE(w.player->load_file(file));
    REQUIRE(w.plays_beyond(0.1));
    const double middle = w.player->duration() / 2;
    REQUIRE(w.player->seek(middle, true));
    REQUIRE(w.plays_beyond(middle));
    w.library->record_playback_progress(file, w.player->time_pos(), w.player->duration(), true);
    REQUIRE(w.player->stop());
    REQUIRE(wait_until([&] { return w.player->state() == mpvx::PlaybackState::Idle; }));

    // Until it is there, its beginning must not be taken for the new position.
    std::atomic<bool> from_the_start{false};
    mpvx::PlayerCallbacks callbacks;
    callbacks.on_time_pos = [&](double pos) {
        if (w.player->can_record_progress() && pos < 1.0) from_the_start = true;
    };
    w.player->set_callbacks(std::move(callbacks));
    const auto entry = w.library->get_watch_entry(file);
    REQUIRE(entry);
    REQUIRE(entry->is_in_progress());
    w.player->set_pending_resume(entry->position_sec);
    REQUIRE(w.player->load_file(file));
    REQUIRE(wait_until([&] { return w.player->can_record_progress(); }));
    REQUIRE(w.player->time_pos() >= middle - 2.0);
    REQUIRE_FALSE(from_the_start);
    w.player->set_callbacks({});
}

TEST_CASE("Videos from a plugin: a video that is gone, and links", "[plugin][host][video]") {
    World w(false);
    w.start(false);
    // Nothing of it is in use, so it doesn't run.
    std::this_thread::sleep_for(200ms);
    REQUIRE(w.state() == PluginState::Stopped);

    REQUIRE(w.player->load_file("foo://1/file/none"));
    REQUIRE(wait_until([&] { return w.host->last_stream_error("foo://1/file/none").has_value(); }));
    const auto e = w.host->last_stream_error("foo://1/file/none");
    REQUIRE(e->user_message == "This video is gone.");
    REQUIRE(e->action);
    REQUIRE(e->action->command == "look");

    const auto open = [&](std::string_view url) {
        std::promise<mpvx::plugin::Result<plugin::OpenedLink>> p;
        w.host->open_link(url, [&](mpvx::plugin::Result<plugin::OpenedLink> r) { p.set_value(std::move(r)); });
        return p.get_future().get();
    };
    const auto link = open("https://foo.example.com/v/a");
    REQUIRE(link);
    REQUIRE(link->uri == "foo://1/file/a");
    REQUIRE(link->name == "Linked");
    REQUIRE_FALSE(link->is_folder);
    REQUIRE(open("https://foo.example.com/other").error().code == plugin::ErrorCode::NotFound);
    REQUIRE(open("https://foo.example.com/v/..").error().user_message == "Foo can't open this link.");
}

TEST_CASE("Videos from a plugin: playback survives the plugin's crash", "[plugin][host][video]") {
    // The first address works for one request. The plugin dies when it is asked for another one, and
    // is started again.
    std::atomic<int> served{0};
    std::string first;
    std::mutex mu;
    World w(false, R"(,"dies-on-renew":true)", [&](const RangeServer::Request& r) -> std::optional<RangeServer::Reply> {
        std::lock_guard lock(mu);
        const std::string key = r.headers.at("x-key");
        if (first.empty()) first = key;
        if (key == first && ++served > 1) return RangeServer::Reply{.status = 401};
        return std::nullopt;
    });
    w.start(false);
    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(w.plays_beyond(0.1));
    REQUIRE(w.player->seek(500));
    REQUIRE(w.plays_beyond(500.1));
    REQUIRE(fs::exists(w.options.state_dir / "plugins/foo/died"));
    REQUIRE_FALSE(w.host->last_stream_error("foo://1/file/a"));
}

TEST_CASE("Videos from a plugin: a download that breaks off isn't the end of the video", "[plugin][host][video]") {
    // The start can be loaded, and at first nothing more. To mpv, that is where the file ends, so the host has to know better.
    std::atomic<bool> refuses{true};
    World w(false, "", [&](const RangeServer::Request& r) -> std::optional<RangeServer::Reply> {
        const std::string range = r.headers.at("range");  // "bytes=0-99"
        if (refuses && std::stoull(range.substr(range.find('=') + 1)) >= 1'000'000) return RangeServer::Reply{.status = 403};
        return std::nullopt;
    });
    w.start(false);
    REQUIRE(wait_until([&] { return !w.host->plugins().empty(); }));  // so that the player knows the address as a remote one
    const auto broke = [&] { return w.host->last_stream_error("foo://1/file/a").has_value(); };
    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(wait_until(broke));
    REQUIRE(w.plays_beyond(0.1));  // what was loaded
    REQUIRE(w.host->last_stream_error("foo://1/file/a")->user_message == "The server answered with an error (403).");

    // mpv doesn't ask for more of a file that has ended, but the user can open it again.
    refuses = false;
    const auto before = w.player->media_state().load;
    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(wait_until([&] { return w.player->media_state().load > before && w.player->media_state().position > 0; }));
    REQUIRE_FALSE(broke());
    REQUIRE(w.player->seek(300));
    REQUIRE(w.plays_beyond(300.1));
    REQUIRE_FALSE(broke());
}

TEST_CASE("Videos from a plugin: the folder of a plugin that is turned off or missing", "[plugin][host][video]") {
    World w(false);
    w.user = {kRoot};
    w.start();
    REQUIRE(wait_until([&] { return w.host->library_folder(kRoot).state == LibraryFolderView::State::Ready; }));
    w.host->set_enabled("foo", false);
    REQUIRE(wait_until([&] { return w.host->library_folder(kRoot).state == LibraryFolderView::State::Missing; }));
    REQUIRE(w.host->library_folder(kRoot).fix == LibraryFolderView::Fix::TurnOn);
    REQUIRE(w.host->library_folder(kRoot).name == "Foo videos");
    REQUIRE(w.host->library_folder(kRoot).message == "Foo is turned off.");
    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(wait_until([&] { return w.host->last_stream_error("foo://1/file/a").has_value(); }));
    REQUIRE(w.host->last_stream_error("foo://1/file/a")->user_message == "Foo: It is turned off.");
    REQUIRE(w.host->library_folder("nobody://1/top").state == LibraryFolderView::State::Missing);
}

TEST_CASE("Videos from a plugin: quitting while it opens a video", "[plugin][host][video]") {
    World w(false);
    std::ofstream(w.tmp.path / "plugin/main.py") << "import sys, time\nsys.stdin.readline()\ntime.sleep(60)\n";  // never ready
    w.start(false);
    REQUIRE(w.player->load_file("foo://1/file/a"));
    REQUIRE(wait_until([&] { return w.state() == PluginState::Starting; }));
    std::this_thread::sleep_for(100ms);
    const auto began = std::chrono::steady_clock::now();
    w.host->begin_shutdown();
    w.player->shutdown();
    REQUIRE(std::chrono::steady_clock::now() - began < 1s);  // E-52
}
