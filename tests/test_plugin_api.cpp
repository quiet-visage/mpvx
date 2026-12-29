// What plugins may ask for (docs/plugin-system-spec.md §5.6, §7.2, §26 E-18 to E-35).
#include "mpvx/library_source.hpp"
#include "plugin/dialogs.hpp"
#include "plugin/jobs.hpp"
#include "plugin/loop.hpp"
#include "plugin/manifest.hpp"
#include "plugin/remote_hub.hpp"
#include "plugin/secrets.hpp"
#include "plugin/sign_in.hpp"
#include "plugin/api.hpp"
#include "plugin/cookies.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace mpvx::plugin;
using mpvx::MediaState;
using mpvx::MediaTrack;

namespace {

// A file in memory, which counts how often it was opened.
struct FakeFile final : mpvx::RangeReader {
    std::string bytes;
    bool broken{false};
    std::optional<std::size_t> read_at(std::uint64_t offset, std::span<std::byte> out) override {
        if (broken) return std::nullopt;
        const std::size_t n = std::min(out.size(), bytes.size() - static_cast<std::size_t>(offset));
        std::memcpy(out.data(), bytes.data() + offset, n);
        return n;
    }
    std::uint64_t size() const noexcept override { return bytes.size(); }
};

// An app that records what it was told.
struct FakeApp {
    mpvx::test::TempDir tmp{"plugin-api"};
    mpvx::LibraryPage library;
    std::vector<mpvx::LibraryQuery> queries;
    std::shared_ptr<FakeFile> file = std::make_shared<FakeFile>();
    Result<void> can_open;
    std::vector<std::string> opened;
    std::vector<NewSubtitles> subtitles;
    std::shared_ptr<Usage> usage = std::make_shared<Usage>();
    std::size_t unread{0};
    bool commanding{false};
    Manifest manifest;
    std::int64_t requests{0};
    std::vector<PageSection> page;
    MediaState media;
    std::vector<std::string> done;
    std::deque<std::function<void()>> posted;
    QueueView queue;
    std::vector<PlaylistInfo> playlists;
    YtdlData ytdl;
    std::map<std::string, WatchInfo> watched;
    Result<void> queue_answer, edit_answer;
    mpvx::LoopMode loop_mode{mpvx::LoopMode::Off};
    AppBridge bridge;
    PlayerWatch watch;
    ItemIds items{"salt"};
    std::mutex posted_mutex;  // passwords are read on another thread
    std::function<void(std::function<void()>)> post = [this](std::function<void()> f) {
        std::lock_guard lock(posted_mutex);
        posted.push_back(std::move(f));
    };
    MediaAccess access{[this](const std::string& path) { return bridge.open_media(path); }, [this]() -> std::expected<std::filesystem::path, std::string> { return tmp.path; }, post, post};
    RemoteHub hub{{tmp.path, false, 1.0},
                  [](const std::string&, const std::string&, const Json&, std::chrono::milliseconds, const std::atomic<bool>*) {
                      return RemoteProvider::Reply{fail(ErrorCode::Unavailable, "not in this test"), true};
                  },
                  [](const std::string&) {}};
    RemoteSync sync{{.app = bridge,
                     .hub = hub,
                     .post = post,
                     .read = post,
                     .after = [](std::chrono::milliseconds, std::function<void()>) { return Loop::TimerId{1}; },
                     .cancel = [](Loop::TimerId) {},
                     .now = [] { return Loop::Time{}; },
                     .ask = [](const std::string&, std::string, Json, std::chrono::milliseconds, RemoteSync::Reply) {},
                     .suggested = [](const std::string&) { return std::vector<std::string>{}; },
                     .remember = [](const std::string&, std::vector<std::string>) {}}};
    Dialogs dialogs{[] {}};
    Jobs jobs;
    Secrets secrets{{.file = tmp.path / "secrets.json",
                     .open = [this] { return open_secret_store(tmp.path / "secrets.json", true); },
                     .post = post,
                     .in_file = [] {},
                     .locked = [] {}}};
    Loop loop;
    SignIn sign_in{loop, 1.0};
    CookieReader cookies{post, 1.0};
    ApiContext context{.app = bridge,
                       .watch = watch,
                       .items = items,
                       .with_app = [](const std::function<void()>& fn) { fn(); return true; },
                       .refresh_player = [this] { (void)watch.update(media, {}); },
                       .post = post,
                       .work = post,
                       .read = post,
                       .media = access,
                       .sync = sync,
                       .dialogs = dialogs,
                       .jobs = jobs,
                       .secrets = secrets,
                       .sign_in = sign_in,
                       .cookies = cookies,
                       .browser = [](const std::string&) { return BrowserSignIn{}; },
                       .granted = [](const std::string&, const std::string&) { return false; },
                       .grant = [](const std::string&, const std::string&) {},
                       .set_page = [this](const std::string&, std::vector<PageSection> p) { page = std::move(p); },
                       .changed_soon = [] {}};
    std::vector<Permission> all;

    FakeApp() {
        for (int i = 0; i <= static_cast<int>(Permission::BrowserCookies); ++i) all.push_back(static_cast<Permission>(i));
        const auto log = [this](std::string s) { done.push_back(std::move(s)); };
        bridge.media = [this] { return media; };
        bridge.set_paused = [=](bool p) { log(p ? "pause" : "play"); };
        bridge.stop = [=] { log("stop"); };
        bridge.step = [this, log](int by, AppBridge::Answer a) { log(by > 0 ? "next" : "previous"); a(queue_answer); };
        bridge.seek = [=](double to, bool exact) { log(std::format("seek {} {}", to, exact ? "exact" : "fast")); };
        bridge.set_volume = [=](double v) { log(std::format("volume {}", v)); };
        bridge.set_muted = [=](bool m) { log(m ? "mute" : "unmute"); };
        bridge.set_speed = [=](double v) { log(std::format("speed {}", v)); };
        bridge.loop = [this] { return loop_mode; };
        bridge.set_loop = [this](mpvx::LoopMode m) { loop_mode = m; };
        bridge.set_fullscreen = [this, log](bool on, AppBridge::Answer a) { log(on ? "fullscreen" : "window"); a(queue_answer); };
        bridge.set_track = [=](std::string_view t, std::optional<int> id) { log(std::format("track {} {}", t, id ? std::to_string(*id) : "off")); };
        bridge.open = [=](std::string p, std::string t) { log(std::format("open {} {}", p, t)); };
        bridge.ytdl = [this] { return ytdl; };
        bridge.queue = [this](std::function<void(QueueView)> a) { a(queue); };
        bridge.queue_add = [this, log](std::string p, std::string t, bool next, AppBridge::Answer a) { log(std::format("add {} {} {}", p, t, next)); a(queue_answer); };
        bridge.queue_remove = [this, log](std::size_t i, std::string p, AppBridge::Answer a) { log(std::format("remove {} {}", i, p)); a(queue_answer); };
        bridge.watch_info = [this](const std::string& path) { return watched[path]; };
        bridge.mark_watched = [log](const std::string& path, bool on) { log(std::format("{} {}", on ? "watched" : "unwatched", path)); };
        bridge.library = [this](const mpvx::LibraryQuery& q) { queries.push_back(q); return library; };
        bridge.open_media = [this](const std::string& path) -> Result<std::shared_ptr<mpvx::RangeReader>> {
            opened.push_back(path);
            if (!can_open) return std::unexpected(can_open.error());
            return file;
        };
        bridge.add_subtitles = [this](NewSubtitles s) { subtitles.push_back(std::move(s)); };
        bridge.notice = [=](PluginNotice n) { log("notice " + n.text); };
        bridge.notify = [=](const std::string& title, const std::string& body) { log("notify " + title + " | " + body); };
        bridge.open_url = [=](std::string url) { log("browser " + url); };
        bridge.queue_play = [this, log](std::optional<std::size_t> i, std::string p, AppBridge::Answer a) { log(std::format("play {} {}", i ? std::to_string(*i) : "current", p)); a(queue_answer); };
        bridge.playlists = [this] { return playlists; };
        bridge.play_playlist = [this, log](PlaylistInfo p, std::vector<QueueEntry> entries, std::size_t start, AppBridge::Answer a) {
            std::string paths;
            for (const auto& e : entries) paths += " " + e.path;
            log(std::format("playlist {} {}{}", p.name, start, paths));
            a(queue_answer);
        };
        const auto edit = [this, log](std::string what) { log(std::move(what)); return edit_answer; };
        bridge.playlist_create = [this, edit](const std::string& name) -> Result<std::string> {
            if (const auto r = edit("create " + name); !r) return std::unexpected(r.error());
            return "new";
        };
        bridge.playlist_add = [edit](const std::string& id, const std::vector<QueueEntry>& entries) -> Result<std::size_t> {
            std::string what = "add to " + id;
            for (const auto& e : entries) what += std::format(" {}={}", e.path, e.title);
            if (const auto r = edit(what); !r) return std::unexpected(r.error());
            return entries.size();
        };
        bridge.playlist_remove = [edit](const PlaylistPlace& p) { return edit(std::format("take {} {} {}", p.playlist, p.index, p.path)); };
        bridge.playlist_move = [edit](const PlaylistPlace& p, std::size_t to) { return edit(std::format("move {} {} {} {}", p.playlist, p.index, p.path, to)); };
        bridge.playlist_rename = [edit](const std::string& id, const std::string& name) { return edit(std::format("rename {} {}", id, name)); };
        bridge.playlist_delete = [edit](const std::string& id, const std::string& by) { return edit(std::format("delete {} by {}", id, by)); };
        bridge.playlist_restore = [edit](const std::string& id) { return edit("restore " + id); };
        bridge.queue_clear = [this, log](AppBridge::Answer a) { log("clear"); a(queue_answer); };
    }
    ~FakeApp() { loop.stop(); }  // sign_in ends its timers without it
    FakeApp(const FakeApp&) = delete;
    FakeApp& operator=(const FakeApp&) = delete;
    // As in mpvx: sign_in uses the loop's timers, which belong to its thread.
    void on_loop(const std::function<void()>& f) {
        std::promise<void> ran;
        loop.post([&] {
            f();
            ran.set_value();
        });
        ran.get_future().wait();
    }
    void open_file(std::uint64_t load) {
        media.load = load;
        media.path = "/videos/a.mkv";
        media.title = "A";
        media.duration = 100;
        media.position = 40;
        media.volume_max = 130;
        media.tracks.clear();
        for (const auto& [id, type] : {std::pair(1, "video"), std::pair(2, "audio"), std::pair(1, "sub")}) {
            MediaTrack t;
            t.id = id;
            t.type = type;
            media.tracks.push_back(std::move(t));
        }
    }
    void send(std::vector<Result<Json>>& replies, std::string_view method, Json params, const std::vector<Permission>& may) {
        on_loop([&] {
            dispatch(context, method, {may, std::move(params), [&](Result<Json> r) { replies.push_back(std::move(r)); }, [this](bool on) { done.push_back(on ? "autostart" : "no autostart"); },
                                       "foo", "Foo", usage, unread, commanding, &manifest, RequestId{++requests}});
        });
    }
    void run_posted() {
        for (;;) {
            std::function<void()> f;
            {
                std::lock_guard lock(posted_mutex);
                if (posted.empty()) return;
                f = std::move(posted.front());
                posted.pop_front();
            }
            f();
        }
    }
    // Every request gets exactly one reply.
    Result<Json> ask(std::string_view method, Json params = "", std::optional<std::vector<Permission>> may = {}) {
        std::vector<Result<Json>> replies;
        send(replies, method, std::move(params), may.value_or(all));
        run_posted();
        if (method.starts_with("secrets.") && replies.empty()) {
            (void)mpvx::test::wait_until([&] { return run_posted(), !replies.empty(); });
        }
        REQUIRE(replies.size() == 1);
        return replies[0];
    }
    ErrorCode error(std::string_view method, Json params = "", std::optional<std::vector<Permission>> may = {}) {
        const auto r = ask(method, std::move(params), std::move(may));
        INFO(method);
        REQUIRE_FALSE(r);
        return r.error().code;
    }
};

} // namespace

TEST_CASE("API: every method is refused without each of its permissions", "[plugin][api]") {
    FakeApp app;
    app.open_file(1);
    std::set<std::string_view> names;
    int checked = 0;
    const auto needs_none = [](std::string_view name) {
        return name.starts_with("plugin.") || name.starts_with("jobs.") || (name.starts_with("ui.") && name != "ui.notify");
    };
    for (const auto methods : all_methods()) {
        for (const Method& m : methods) {
            INFO(m.name);
            REQUIRE(names.insert(m.name).second);
            REQUIRE(find_method(m.name) == &m);
            // Only these may do without: new methods can't be forgotten.
            REQUIRE(m.needs.empty() == needs_none(m.name));
            for (const Permission missing : m.needs) {
                auto may = app.all;
                std::erase(may, missing);
                const auto r = app.ask(m.name, "{}", may);
                REQUIRE_FALSE(r);
                REQUIRE(r.error().code == ErrorCode::PermissionDenied);
                REQUIRE(r.error().permission == permission_name(missing));
                ++checked;
            }
            const auto with = app.ask(m.name, "{}", m.needs);  // the opposite: it gets further
            REQUIRE((with || with.error().code != ErrorCode::PermissionDenied));
        }
    }
    REQUIRE(names.size() == 56);
    REQUIRE(checked == 60);
    REQUIRE(app.error("player.fly", "{}", std::vector<Permission>{}) == ErrorCode::MethodNotFound);  // E-19
}

TEST_CASE("API: playback commands", "[plugin][api]") {
    FakeApp app;
    for (const auto m : {"player.pause", "player.stop", "player.set_mute", "player.ytdl", "player.chapters"}) {
        const Json p = std::string_view(m) == "player.set_mute" ? R"({"muted":true})" : "{}";
        REQUIRE(app.error(m, p) == ErrorCode::NotNow);  // E-24
    }
    REQUIRE(app.error("player.play", R"({"load":1})") == ErrorCode::Stale);
    REQUIRE(app.done.empty());
    app.open_file(7);  // the plugin's number is 1, whatever the player calls it
    REQUIRE(app.error("player.pause", R"({"load":7})") == ErrorCode::Stale);
    REQUIRE(app.ask("player.play") == Json("null"));
    REQUIRE(app.ask("player.pause", R"({"load":1})"));
    REQUIRE(app.ask("player.stop"));
    REQUIRE(app.ask("player.next"));
    REQUIRE(app.ask("player.previous"));
    REQUIRE(app.ask("player.set_mute", R"({"muted":true})"));
    REQUIRE(app.done == std::vector<std::string>{"play", "pause", "stop", "next", "previous", "mute"});
    app.open_file(8);
    REQUIRE(app.error("player.play", R"({"load":1})") == ErrorCode::Stale);
    REQUIRE(app.ask("player.play", R"({"load":2})"));
}

TEST_CASE("API: what was stopped can go on, because the queue is still there", "[plugin][api]") {
    FakeApp app;
    REQUIRE(app.ask("player.play") == Json("null"));
    REQUIRE(app.ask("player.next") == Json("null"));
    REQUIRE(app.ask("player.previous"));
    REQUIRE(app.done == std::vector<std::string>{"play current ", "next", "previous"});
    app.queue_answer = fail(ErrorCode::NotNow, "There is no next video in the queue.");
    for (const auto m : {"player.play", "player.next", "player.previous"}) {
        INFO(m);
        REQUIRE(app.error(m) == ErrorCode::NotNow);  // decided by the app
        REQUIRE(app.error(m, R"({"load":1})") == ErrorCode::Stale);
        REQUIRE(app.error(m, R"({"load":"1"})") == ErrorCode::InvalidParams);
    }
    app.open_file(1);
    REQUIRE(app.error("player.next") == ErrorCode::NotNow);  // the end of the queue isn't a success
}

TEST_CASE("API: chapters", "[plugin][api]") {
    FakeApp app;
    app.open_file(1);
    REQUIRE(*app.ask("player.chapters") == R"({"load":1,"chapters":[]})");
    const auto chapter = [](double at, const char* title, bool named) {
        mpvx::Chapter c;
        c.time = at;
        c.title = title;
        c.named = named;
        return c;
    };
    app.media.chapters = {chapter(0, "Opening", true), chapter(60, "Chapter 2", false)};
    REQUIRE(*app.ask("player.chapters") == R"({"load":1,"chapters":[{"title":"Opening","start":0,"end":60},{"title":"","start":60,"end":100}]})");
    app.media.duration = 0;
    REQUIRE(app.ask("player.chapters")->ends_with(R"({"title":"","start":60}]})"));
    REQUIRE(app.error("player.chapters", R"({"load":2})") == ErrorCode::Stale);
}

TEST_CASE("API: seeking", "[plugin][api]") {
    FakeApp app;
    app.open_file(1);
    REQUIRE(app.error("player.seek", "{}") == ErrorCode::InvalidParams);  // E-22
    REQUIRE(app.error("player.seek", R"({"to":1,"by":1})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.seek", R"({"to":"5"})") == ErrorCode::InvalidParams);  // E-17
    REQUIRE(app.error("player.seek", R"({"to":1e999})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.seek", R"({"to":5,"load":9})") == ErrorCode::Stale);
    REQUIRE(app.done.empty());
    for (const auto p : {R"({"to":10})", R"({"by":-10,"exact":true})", R"({"by":15.5})", R"({"to":-3})", R"({"by":-1000})", R"({"to":101})"}) REQUIRE(app.ask("player.seek", p));
    REQUIRE(app.done == std::vector<std::string>{"seek 10 fast", "seek 30 exact", "seek 55.5 fast", "seek 0 fast", "seek 0 fast", "seek 100 fast"});  // E-23
    app.media.duration = 0;  // a live stream: no end to stop at
    REQUIRE(app.ask("player.seek", R"({"to":500})"));
    REQUIRE(app.done.back() == "seek 500 fast");
}

TEST_CASE("API: volume, speed and tracks", "[plugin][api]") {
    FakeApp app;
    app.open_file(1);
    REQUIRE(app.error("player.set_volume", R"({"volume":-1})") == ErrorCode::InvalidParams);  // E-25
    REQUIRE(app.error("player.set_volume", "{}") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("player.set_volume", R"({"volume":500})"));
    REQUIRE(app.error("player.set_speed", R"({"speed":0.24})") == ErrorCode::InvalidParams);  // E-26
    REQUIRE(app.error("player.set_speed", R"({"speed":4.1})") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("player.set_speed", R"({"speed":0.25})"));
    REQUIRE(app.ask("player.set_speed", R"({"speed":4})"));
    REQUIRE(app.error("player.set_track", R"({"kind":"audio","id":1})") == ErrorCode::NotFound);  // E-27
    REQUIRE(app.error("player.set_track", R"({"kind":"sub","id":1})") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("player.set_track", R"({"kind":"audio","id":2})"));
    REQUIRE(app.ask("player.set_track", R"({"kind":"subtitle","id":1})"));
    REQUIRE(app.ask("player.set_track", R"({"kind":"subtitle","id":null})"));
    REQUIRE(app.done == std::vector<std::string>{"volume 130", "speed 0.25", "speed 4", "track audio 2", "track sub 1", "track sub off"});
}

TEST_CASE("API: loop modes and fullscreen", "[plugin][api]") {
    FakeApp app;  // nothing is open
    for (const auto& [name, mode] : {std::pair("video", mpvx::LoopMode::File), std::pair("queue", mpvx::LoopMode::Playlist), std::pair("off", mpvx::LoopMode::Off)}) {
        REQUIRE(app.ask("player.set_loop", std::format(R"({{"mode":"{}"}})", name)) == Json("null"));
        REQUIRE(app.loop_mode == mode);
        REQUIRE(app.ask("player.status")->contains(std::format(R"("loop":"{}")", name)));
    }
    for (const char* bad : {R"({"mode":"file"})", R"({"mode":""})", "{}"}) REQUIRE(app.error("player.set_loop", bad) == ErrorCode::InvalidParams);

    REQUIRE(app.ask("player.set_fullscreen", R"({"fullscreen":true})") == Json("null"));
    REQUIRE(app.ask("player.set_fullscreen", R"({"fullscreen":false})"));
    REQUIRE(app.done == std::vector<std::string>{"fullscreen", "window"});
    REQUIRE(app.error("player.set_fullscreen", "{}") == ErrorCode::InvalidParams);
    app.queue_answer = fail(ErrorCode::NotNow, "Nothing is open.");
    REQUIRE(app.error("player.set_fullscreen", R"({"fullscreen":true})") == ErrorCode::NotNow);
}

TEST_CASE("API: status, with the address only for those who may see it", "[plugin][api]") {
    FakeApp app;
    REQUIRE(*app.ask("player.status") == R"({"file":{"load":null},"clock":null,"chapter":null,"tracks":null,"volume":{"volume":100,"muted":false},"loop":"off"})");
    app.open_file(1);
    const auto with = app.ask("player.status");
    REQUIRE(with->contains(R"("uri":"/videos/a.mkv")"));
    REQUIRE(with->contains(R"("position":40)"));
    const auto without = app.ask("player.status", "", std::vector{Permission::PlayerObserve});
    REQUIRE(without->contains(R"("title":"A")"));
    REQUIRE_FALSE(without->contains("videos"));
}

TEST_CASE("API: opening", "[plugin][api]") {
    FakeApp app;
    const std::string id = app.items.id_for({"/videos/b.mkv", "B"});
    REQUIRE(app.ask("player.open", R"({"item":")" + id + R"("})"));
    REQUIRE(app.error("player.open", R"({"item":"0123"})") == ErrorCode::NotFound);  // E-28
    REQUIRE(app.error("player.open", "{}") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.open", R"({"item":")" + id + R"(","uri":"/a"})") == ErrorCode::InvalidParams);
    const auto denied = app.ask("player.open", R"({"uri":"/a.mkv"})", std::vector{Permission::PlayerControl});
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().permission == "player.open_uri");
    for (const auto bad : {"fd://3", "edl://a", "a.mkv", "file:///a", "", "HTTPS:", "foo://x/file/y", "-", "\\u0000"}) {  // E-29
        INFO(bad);
        REQUIRE(app.error("player.open", std::format(R"({{"uri":"{}"}})", bad)) == ErrorCode::InvalidParams);
    }
    for (const auto good : {"/a.mkv", "https://example.com/v", "gdrive://1/file/abc"}) REQUIRE(app.ask("player.open", std::format(R"({{"uri":"{}"}})", good)));
    REQUIRE(app.done == std::vector<std::string>{"open /videos/b.mkv B", "open /a.mkv ", "open https://example.com/v ", "open gdrive://1/file/abc "});
}

TEST_CASE("API: yt-dlp's data", "[plugin][api]") {
    FakeApp app;
    app.open_file(1);
    REQUIRE(app.error("player.ytdl") == ErrorCode::NotFound);  // E-30
    app.ytdl = {R"({"webpage_url":"https://example.com/v","formats":[{"url":"x"}]})", "22"};
    REQUIRE(*app.ask("player.ytdl") == R"({"load":1,"webpage_url":"https://example.com/v","format":"22","info":{"webpage_url":"https://example.com/v","formats":[{"url":"x"}]}})");
    app.ytdl.json = "{broken";
    REQUIRE(app.error("player.ytdl") == ErrorCode::Internal);
}

TEST_CASE("API: the queue names its videos by ID", "[plugin][api]") {
    FakeApp app;
    REQUIRE(*app.ask("queue.get") == R"({"items":[]})");
    app.queue = {{{"/v/a.mkv", "A"}, {"gdrive://1/file/x", "X"}}, 0};
    app.watched = {{"/v/a.mkv", {100, 12, false}}, {"gdrive://1/file/x", {0, 0, true}}};
    const auto r = *app.ask("queue.get");
    REQUIRE_FALSE(r.contains("/v/"));
    REQUIRE_FALSE(r.contains("gdrive"));
    const std::string a = app.items.id_for({"/v/a.mkv", "A"});
    const std::string x = app.items.id_for({"gdrive://1/file/x", "X"});
    REQUIRE(r == std::format(R"({{"items":[{{"item":"{}","title":"A","kind":"video","duration":100,"position":12,"watched":false}},{{"item":"{}","title":"X","kind":"video","watched":true}}],"current":0}})", a, x));

    REQUIRE(app.ask("queue.add", std::format(R"({{"item":"{}"}})", x)) == Json("null"));
    REQUIRE(app.ask("queue.add", std::format(R"({{"item":"{}","next":true}})", a)));
    REQUIRE(app.ask("queue.remove", std::format(R"({{"index":1,"item":"{}"}})", x)));
    REQUIRE(app.ask("queue.play", std::format(R"({{"index":1,"item":"{}"}})", x)));
    REQUIRE(app.ask("queue.clear"));
    REQUIRE(app.done == std::vector<std::string>{"add gdrive://1/file/x X false", "add /v/a.mkv A true", "remove 1 gdrive://1/file/x", "play 1 gdrive://1/file/x", "clear"});
    REQUIRE(app.error("queue.play", R"({"index":0,"item":"nope"})") == ErrorCode::Stale);
    REQUIRE(app.error("queue.play", "{}") == ErrorCode::InvalidParams);
    REQUIRE(app.error("queue.add", R"({"item":"nope"})") == ErrorCode::NotFound);
    REQUIRE(app.error("queue.remove", R"({"index":0,"item":"nope"})") == ErrorCode::Stale);  // E-34
    REQUIRE(app.error("queue.remove", std::format(R"({{"index":-1,"item":"{}"}})", a)) == ErrorCode::InvalidParams);
    app.queue_answer = fail(ErrorCode::NotNow, "The queue is full.");  // E-35, decided by the app
    REQUIRE(app.error("queue.add", std::format(R"({{"item":"{}"}})", a)) == ErrorCode::NotNow);
    REQUIRE(app.error("queue.add", std::format(R"({{"item":"{}"}})", a), std::vector{Permission::LibraryRead}) == ErrorCode::PermissionDenied);
}

TEST_CASE("API: playlists are listed and played", "[plugin][api][library]") {
    FakeApp app;
    REQUIRE(*app.ask("playlists.list") == R"({"playlists":[]})");
    app.playlists = {{"p1", "Rewatch", 4}, {"p2", "Empty", 0}};
    REQUIRE(*app.ask("playlists.list") == R"({"playlists":[{"playlist":"p1","name":"Rewatch","count":4},{"playlist":"p2","name":"Empty","count":0}]})");

    const std::string address = "https://user:secret@example.com/v";
    app.library.entries = {{"/v/gone.mkv", "Gone", "", false, 0, 0, false, false}, {"/v/a.mkv", "A", "", false, 100, 0, false}, {"/v/b.mkv", "B", "", false, 0, 0, false}, {address, address, "", false, 0, 0, false}};
    const std::string got = *app.ask("playlists.get", R"({"playlist":"p1","cursor":"2","limit":3})");
    REQUIRE(app.queries.back().kind == mpvx::LibraryQuery::Kind::Playlist);
    REQUIRE(app.queries.back().folder == "p1");
    REQUIRE(app.queries.back().offset == 2);
    REQUIRE(got.contains(R"("title":"Gone","kind":"video","watched":false,"index":2,"available":false})"));
    REQUIRE(got.contains(R"("title":"A","kind":"video","duration":100,"watched":false,"index":3})"));
    REQUIRE_FALSE(got.contains("secret"));
    REQUIRE_FALSE(got.contains("/v/"));
    REQUIRE(app.error("playlists.get", R"({"playlist":"nope"})") == ErrorCode::NotFound);

    const auto play = [&](int index, const std::string& path) {
        return std::format(R"({{"playlist":"p1","index":{},"item":"{}"}})", index, app.items.id_for({path, ""}));
    };
    REQUIRE(app.ask("playlists.play", R"({"playlist":"p1"})") == Json("null"));
    REQUIRE(app.ask("playlists.play", play(2, "/v/b.mkv")));
    // What is gone isn't in the queue, so the position there is another one.
    REQUIRE(app.done == std::vector<std::string>{"playlist Rewatch 0 /v/a.mkv /v/b.mkv " + address, "playlist Rewatch 1 /v/a.mkv /v/b.mkv " + address});
    REQUIRE(app.error("playlists.play", play(1, "/v/b.mkv")) == ErrorCode::Stale);
    REQUIRE(app.error("playlists.play", play(9, "/v/b.mkv")) == ErrorCode::Stale);
    REQUIRE(app.error("playlists.play", play(-1, "/v/b.mkv")) == ErrorCode::InvalidParams);
    REQUIRE(app.error("playlists.play", play(0, "/v/gone.mkv")) == ErrorCode::NotFound);
    REQUIRE(app.error("playlists.play", R"({"playlist":"p1","index":1})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("playlists.play", R"({"playlist":"nope"})") == ErrorCode::NotFound);
    app.library.entries.resize(1);
    REQUIRE(app.error("playlists.play", R"({"playlist":"p1"})") == ErrorCode::NotFound);
    REQUIRE(app.done.size() == 2);
}

TEST_CASE("API: videos are marked as watched", "[plugin][api][library]") {
    FakeApp app;
    const std::string a = app.items.id_for({"/videos/a.mkv", "A"}), b = app.items.id_for({"/videos/b.mkv", "B"}), c = app.items.id_for({"/videos/c.mkv", "C"});
    const std::string folder = app.items.id_for({"/videos", "V", true});
    app.watched["/videos/b.mkv"] = {100, 30, false};
    app.watched["/videos/c.mkv"] = {100, 100, true};
    const auto ask = [](const std::vector<std::string>& ids, bool on) {
        std::string list;
        for (const auto& id : ids) list += std::format("{}\"{}\"", list.empty() ? "" : ",", id);
        return std::format(R"({{"items":[{}],"watched":{}}})", list, on);
    };
    // Those that are so already are left alone.
    REQUIRE(app.ask("library.set_watched", ask({a, b, c}, true)) == Json("null"));
    REQUIRE(app.done == std::vector<std::string>{"watched /videos/a.mkv", "watched /videos/b.mkv"});
    app.done.clear();
    REQUIRE(app.ask("library.set_watched", ask({a, b, c}, false)));
    REQUIRE(app.done == std::vector<std::string>{"unwatched /videos/b.mkv", "unwatched /videos/c.mkv"});

    // All or nothing.
    app.done.clear();
    REQUIRE(app.error("library.set_watched", ask({b, folder}, true)) == ErrorCode::NotFound);
    REQUIRE(app.error("library.set_watched", ask({b, "nope"}, true)) == ErrorCode::NotFound);
    REQUIRE(app.error("library.set_watched", ask({}, true)) == ErrorCode::InvalidParams);
    REQUIRE(app.error("library.set_watched", std::format(R"({{"items":["{}"]}})", b)) == ErrorCode::InvalidParams);
    app.open_file(1);  // a.mkv
    REQUIRE(app.error("library.set_watched", ask({b, a}, true)) == ErrorCode::NotNow);
    REQUIRE(app.done.empty());
    app.watched["/videos/a.mkv"] = {100, 100, true};
    REQUIRE(app.ask("library.set_watched", ask({b, a}, true)));  // the open one is marked already
    REQUIRE(app.done == std::vector<std::string>{"watched /videos/b.mkv"});
    REQUIRE(app.error("library.set_watched", ask({b}, true), std::vector{Permission::LibraryRead, Permission::PlaylistsWrite}) == ErrorCode::PermissionDenied);
}

TEST_CASE("API: playlists are changed", "[plugin][api][library]") {
    FakeApp app;
    const std::string a = app.items.id_for({"/v/a.mkv", "A"}), b = app.items.id_for({"/v/b.mkv", "B"}), folder = app.items.id_for({"/v", "V", true});
    REQUIRE(*app.ask("playlists.create", R"({"name":"Empty"})") == R"({"playlist":"new","added":0})");
    REQUIRE(*app.ask("playlists.create", std::format(R"({{"name":"Two","items":["{}","{}"]}})", a, b)) == R"({"playlist":"new","added":2})");
    REQUIRE(*app.ask("playlists.add", std::format(R"({{"playlist":"p","items":["{}"]}})", b)) == R"({"added":1})");
    REQUIRE(app.ask("playlists.remove", std::format(R"({{"playlist":"p","index":3,"item":"{}"}})", a)) == Json("null"));
    REQUIRE(app.ask("playlists.move", std::format(R"({{"playlist":"p","index":3,"item":"{}","to":0}})", a)));
    REQUIRE(app.ask("playlists.rename", R"({"playlist":"p","name":"Other"})"));
    REQUIRE(app.ask("playlists.delete", R"({"playlist":"p"})"));
    REQUIRE(app.ask("playlists.restore", R"({"playlist":"p"})"));
    REQUIRE(app.done == std::vector<std::string>{"create Empty", "create Two", "add to new /v/a.mkv=A /v/b.mkv=B", "add to p /v/b.mkv=B", "take p 3 /v/a.mkv",
                                                 "move p 3 /v/a.mkv 0", "rename p Other", "delete p by Foo", "restore p"});

    // Nothing is made or added if one of the videos is unknown.
    app.done.clear();
    for (const std::string& bad : {folder, std::string("nope")}) {
        REQUIRE(app.error("playlists.create", std::format(R"({{"name":"X","items":["{}","{}"]}})", a, bad)) == ErrorCode::NotFound);
        REQUIRE(app.error("playlists.add", std::format(R"({{"playlist":"p","items":["{}","{}"]}})", a, bad)) == ErrorCode::NotFound);
    }
    REQUIRE(app.error("playlists.add", R"({"playlist":"p","items":[]})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("playlists.remove", R"({"playlist":"p","index":0,"item":"nope"})") == ErrorCode::Stale);
    REQUIRE(app.error("playlists.remove", std::format(R"({{"playlist":"p","index":-1,"item":"{}"}})", a)) == ErrorCode::InvalidParams);
    REQUIRE(app.error("playlists.move", std::format(R"({{"playlist":"p","index":0,"item":"{}","to":-1}})", a)) == ErrorCode::InvalidParams);
    REQUIRE(app.done.empty());
    app.edit_answer = fail(ErrorCode::NotNow, "It can't be changed.");
    for (const auto m : {"playlists.rename", "playlists.delete", "playlists.restore"}) REQUIRE(app.error(m, R"({"playlist":"p","name":"x"})") == ErrorCode::NotNow);
    // Reading them and controlling the player aren't enough.
    REQUIRE(app.error("playlists.delete", R"({"playlist":"p"})", std::vector{Permission::LibraryRead, Permission::PlayerControl}) == ErrorCode::PermissionDenied);
}

TEST_CASE("Item IDs: the same video has one ID, which depends on the installation", "[plugin][api]") {
    ItemIds one("salt 1"), again("salt 1"), other("salt 2");
    const auto id = one.id_for({"gdrive://1/file/abc", "A"});
    REQUIRE(id.size() == 32);
    REQUIRE(again.id_for({"gdrive://2/file/abc", "A"}) == id);  // another account, the same file
    REQUIRE(other.id_for({"gdrive://1/file/abc", "A"}) != id);
    REQUIRE(one.id_for({"gdrive://1/file/abd", "A"}) != id);
    REQUIRE(one.find(id)->path == "gdrive://1/file/abc");
    REQUIRE_FALSE(other.find(id));
    REQUIRE(random_hex_128() != random_hex_128());
}

TEST_CASE("API: autostart needs no permission", "[plugin][api]") {
    FakeApp app;
    REQUIRE(app.ask("plugin.set_autostart", R"({"enabled":true})", std::vector<Permission>{}));
    REQUIRE(app.ask("plugin.set_autostart", R"({"enabled":false})", std::vector<Permission>{}));
    REQUIRE(app.error("plugin.set_autostart", "{}") == ErrorCode::InvalidParams);
    REQUIRE(app.done == std::vector<std::string>{"autostart", "no autostart"});
}

TEST_CASE("API: the library, without a path in sight", "[plugin][api][library]") {
    FakeApp app;
    app.library.entries = {{"/videos/Show", "Show", "/videos", true, 0, 0, false}, {"/videos/a.mkv", "A", "/videos", false, 100, 12, false}, {"/videos/b.mkv", "B", "", false, 0, 0, true}};
    const std::string show = app.items.id_for({"/videos/Show", "", true}), root = app.items.id_for({"/videos", "", true});
    const std::string a = app.items.id_for({"/videos/a.mkv", ""}), b = app.items.id_for({"/videos/b.mkv", ""});
    const auto all = *app.ask("library.list");
    REQUIRE(all == std::format(R"({{"items":[{{"item":"{}","title":"Show","kind":"folder","folder":"{}"}},{{"item":"{}","title":"A","kind":"video","duration":100,"position":12,"watched":false,"folder":"{}"}},{{"item":"{}","title":"B","kind":"video","watched":true}}]}})",
                               show, root, a, root, b));
    REQUIRE(app.queries[0].kind == mpvx::LibraryQuery::Kind::List);
    REQUIRE(app.queries[0].folder.empty());
    REQUIRE(app.queries[0].limit == 50);  // E-31

    app.library.more = true;
    REQUIRE(app.ask("library.list", std::format(R"({{"folder":"{}","cursor":"6","limit":9999}})", show))->ends_with(R"(],"cursor":"9"})"));
    REQUIRE(app.queries[1].folder == "/videos/Show");
    REQUIRE(app.queries[1].offset == 6);
    REQUIRE(app.queries[1].limit == 500);
    REQUIRE(app.error("library.list", std::format(R"({{"folder":"{}"}})", a)) == ErrorCode::NotFound);  // a video
    REQUIRE(app.error("library.list", R"({"folder":"/videos"})") == ErrorCode::NotFound);
    for (const auto bad : {R"({"cursor":"x"})", R"({"cursor":"-1"})", R"({"cursor":""})", R"({"cursor":"3 "})", R"({"limit":0})", R"({"limit":-5})"}) {
        INFO(bad);
        REQUIRE(app.error("library.list", bad) == ErrorCode::InvalidParams);
    }
    REQUIRE(app.ask("library.search", R"({"query":"show","limit":3})"));
    REQUIRE(app.queries.back().text == "show");
    REQUIRE(app.queries.back().limit == 3);
    REQUIRE(app.error("library.search", "{}") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("library.search", R"({"query":"show","cursor":"3","limit":3})")->ends_with(R"("cursor":"6"})"));
    REQUIRE(app.queries.back().offset == 3);
    REQUIRE(app.error("library.search", R"({"query":"show","cursor":"x"})") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("library.continue_watching", R"({"cursor":"50"})"));
    REQUIRE(app.queries.back().offset == 50);
    REQUIRE(app.ask("library.continue_watching"));
    REQUIRE(app.queries.back().kind == mpvx::LibraryQuery::Kind::ContinueWatching);
    REQUIRE(app.error("library.continue_watching", R"({"limit":0})") == ErrorCode::InvalidParams);

    // What it found can be played, but a folder can't.
    REQUIRE(app.ask("player.open", std::format(R"({{"item":"{}"}})", a)));
    REQUIRE(app.error("player.open", std::format(R"({{"item":"{}"}})", show)) == ErrorCode::NotFound);
    REQUIRE(app.error("queue.add", std::format(R"({{"item":"{}"}})", show)) == ErrorCode::NotFound);
}

TEST_CASE("API: reading the playing video", "[plugin][api][media]") {
    FakeApp app;
    app.file->bytes = "Hello, world";
    REQUIRE(app.error("player.read", R"({"load":1,"offset":0,"length":5})") == ErrorCode::Stale);  // nothing is open
    app.open_file(7);  // a plugin counts the files itself: for it, this is 1
    REQUIRE(*app.ask("player.read", R"({"load":1,"offset":0,"length":5})") == R"({"data":"SGVsbG8=","size":12})");
    REQUIRE(*app.ask("player.read", R"({"load":1,"offset":7,"length":100})") == R"({"data":"d29ybGQ=","size":12})");
    for (const auto offset : {"12", "13", "18446744073709551615"}) {
        REQUIRE(*app.ask("player.read", std::format(R"({{"load":1,"offset":{},"length":5}})", offset)) == R"({"data":"","size":12})");
    }
    REQUIRE(app.opened == std::vector<std::string>{"/videos/a.mkv"});  // once
    REQUIRE(app.error("player.read", R"({"load":1,"offset":0,"length":0})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.read", R"({"load":1,"offset":-1,"length":5})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.read", R"({"load":9,"offset":0,"length":5})") == ErrorCode::Stale);

    // A longer read is cut to 1 MiB.
    app.open_file(8);
    app.file->bytes = std::string((1u << 20) + 5, 'x');
    const auto big = *app.ask("player.read", R"({"load":2,"offset":0,"length":99999999})");
    REQUIRE(big.size() == std::string_view(R"({"data":"","size":1048581})").size() + ((1u << 20) + 2) / 3 * 4);
    REQUIRE(app.opened.size() == 2);
    app.file->broken = true;
    REQUIRE(app.error("player.read", R"({"load":2,"offset":0,"length":5})") == ErrorCode::Unavailable);
    app.file->broken = false;

    // Four at a time, and answers that the plugin hasn't taken count too.
    std::vector<Result<Json>> replies;
    for (int i = 0; i < 5; ++i) app.send(replies, "player.read", R"({"load":2,"offset":0,"length":5})", app.all);
    REQUIRE(replies.size() == 1);
    REQUIRE(replies[0].error().code == ErrorCode::NotNow);
    app.run_posted();
    REQUIRE(replies.size() == 5);
    REQUIRE(std::ranges::count_if(replies, [](const auto& r) { return r.has_value(); }) == 4);
    app.unread = 4;
    REQUIRE(app.error("player.read", R"({"load":2,"offset":0,"length":5})") == ErrorCode::NotNow);
    app.unread = 3;
    REQUIRE(app.ask("player.read", R"({"load":2,"offset":0,"length":5})"));

    // An online video isn't a file. The next try asks again.
    app.open_file(9);
    app.can_open = fail(ErrorCode::Unavailable, "This video isn't a single file.");
    app.unread = 0;
    REQUIRE(app.error("player.read", R"({"load":3,"offset":0,"length":5})") == ErrorCode::Unavailable);
    app.can_open = {};
    REQUIRE(app.ask("player.read", R"({"load":3,"offset":0,"length":5})"));
}

TEST_CASE("API: adding subtitles", "[plugin][api][media]") {
    FakeApp app;
    constexpr std::string_view srt = R"("format":"srt","text":"1\n00:00:01,000 --> 00:00:02,000\nHello\n")";
    const auto params = [&](std::string_view more, int load = 1) { return std::format(R"({{"load":{},{},{}}})", load, more, srt); };
    REQUIRE(app.error("player.add_subtitles", params(R"("title":"T")")) == ErrorCode::Stale);
    app.open_file(1);
    REQUIRE(app.ask("player.add_subtitles", params(R"("title":"../../English/x","language":"eng","select":true)")) == Json("null"));
    REQUIRE(app.subtitles.size() == 1);
    const NewSubtitles first = app.subtitles[0];
    REQUIRE(first.title == "../../English/x · Foo");
    REQUIRE(first.language == "eng");
    REQUIRE(first.select);
    REQUIRE(std::filesystem::path(first.path).parent_path() == app.tmp.path);  // whatever the title says
    REQUIRE(first.path.ends_with(".srt"));
    REQUIRE(mpvx::test::read_text(first.path) == "1\n00:00:01,000 --> 00:00:02,000\nHello\n");
    REQUIRE(app.ask("player.add_subtitles", params(R"("title":"T")")));
    REQUIRE_FALSE(app.subtitles[1].select);
    REQUIRE(app.subtitles[1].path != first.path);

    for (const auto bad : {R"("title":"")", R"("title":"a\nb")", R"("title":"T","language":"e g")", R"("title":"T","language":"")"}) {
        INFO(bad);
        REQUIRE(app.error("player.add_subtitles", params(bad)) == ErrorCode::InvalidParams);
    }
    REQUIRE(app.error("player.add_subtitles", R"({"load":1,"title":"T","format":"exe","text":"1"})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("player.add_subtitles", R"({"load":1,"title":"T","format":"vtt","text":"1\n00:00:01,000 --> 00:00:02,000\nHello\n"})") == ErrorCode::InvalidParams);
    for (int i = 2; i < kMaxSubtitles; ++i) REQUIRE(app.ask("player.add_subtitles", params(R"("title":"T")")));
    REQUIRE(app.error("player.add_subtitles", params(R"("title":"T")")) == ErrorCode::NotNow);

    // The next video starts from zero, and the files of the last one are gone.
    app.open_file(2);
    app.access.closed();
    app.run_posted();
    for (const NewSubtitles& s : app.subtitles) REQUIRE_FALSE(std::filesystem::exists(s.path));
    REQUIRE(app.ask("player.add_subtitles", params(R"("title":"T")", 2)));

    // Another video was opened while the file was being written.
    std::vector<Result<Json>> replies;
    const std::size_t before = app.subtitles.size();
    app.send(replies, "player.add_subtitles", params(R"("title":"T")", 2), app.all);
    app.open_file(3);
    app.run_posted();
    REQUIRE(replies.at(0).error().code == ErrorCode::Stale);
    REQUIRE(app.subtitles.size() == before);
}

TEST_CASE("Subtitles must look like their format, so that mpv doesn't take them for a playlist", "[plugin][api][media]") {
    REQUIRE(looks_like_subtitles("srt", "\xEF\xBB\xBF\r\n1\r\n00:00:01,000 --> 00:00:02,000\r\nHello"));
    REQUIRE(looks_like_subtitles("srt", "00:00:01.000 --> 00:00:02.000 X1:0\nHello"));
    REQUIRE(looks_like_subtitles("vtt", "WEBVTT\n\n00:01.000 --> 00:02.000\nHello"));
    REQUIRE(looks_like_subtitles("vtt", "WEBVTT - Title\n"));
    REQUIRE(looks_like_subtitles("ass", "\n[Script Info]\nTitle: a"));
    for (const auto format : {"srt", "vtt", "ass"}) {
        for (const auto text : {"", "\n\n", "# mpv EDL v0\n/etc/passwd\n", "#EXTM3U\nhttps://example.com/\n", "ffconcat version 1.0\nfile '/etc/passwd'\n",
                                "[playlist]\nFile1=https://example.com/\n", "v=0\nc=IN IP4 1.2.3.4\n", "FILE \"/etc/passwd\" WAVE\n", "WEBVTTX", "1\n#EXTM3U\n",
                                "https://example.com/ --> 00:00:01\n", "1"}) {
            INFO(format << ": " << text);
            REQUIRE_FALSE(looks_like_subtitles(format, text));
        }
    }
    REQUIRE_FALSE(looks_like_subtitles("sub", "1\n00:00:01,000 --> 00:00:02,000\n"));
}

TEST_CASE("Base64", "[plugin][api][media]") {
    REQUIRE(base64("").empty());
    REQUIRE(base64("f") == "Zg==");
    REQUIRE(base64("fo") == "Zm8=");
    REQUIRE(base64("foo") == "Zm9v");
    REQUIRE(base64(std::string_view("\0\xFF", 2)) == "AP8=");
}

TEST_CASE("API: a short message in the window", "[plugin][api]") {
    FakeApp app;
    const std::vector<Permission> none;
    const auto toast = [](std::string_view text) { return std::format(R"({{"text":"{}"}})", text); };
    REQUIRE(app.error("ui.toast", toast(""), none) == ErrorCode::InvalidParams);
    std::string longest;
    for (std::size_t i = 0; i < kMaxToastLength; ++i) longest += "é";
    REQUIRE(app.error("ui.toast", toast(longest + "x"), none) == ErrorCode::InvalidParams);
    REQUIRE(app.ask("ui.toast", toast(longest), none));
    REQUIRE(app.done == std::vector<std::string>{"notice Foo: " + longest});
    REQUIRE(app.error("ui.toast", toast("again"), none) == ErrorCode::NotNow);
    *app.usage->toast -= kToastInterval;
    REQUIRE(app.ask("ui.toast", toast("again"), none));
}

TEST_CASE("API: dialogs only while the user waits for a command", "[plugin][api][ui]") {
    FakeApp app;
    const Json confirm = R"({"title":"Delete it?","text":"It is gone then.","confirm":"Delete","danger":true})";
    REQUIRE(app.error("ui.confirm", confirm) == ErrorCode::NotNow);  // E-60
    REQUIRE(app.dialogs.list().empty());
    app.commanding = true;

    std::vector<Result<Json>> replies;
    app.send(replies, "ui.confirm", confirm, {});
    REQUIRE(replies.empty());
    REQUIRE(app.dialogs.list().size() == 1);
    const Prompt p = app.dialogs.list()[0];
    REQUIRE(p.plugin_name == "Foo");
    REQUIRE(p.title == "Delete it?");
    REQUIRE(p.submit == "Delete");
    REQUIRE(p.danger);
    REQUIRE(app.error("ui.confirm", confirm) == ErrorCode::NotNow);  // one at a time
    REQUIRE(app.error("ui.pick_folder", R"({"title":"Where?","purpose":"save"})") == ErrorCode::NotNow);
    app.dialogs.answer(p.ticket, {.accepted = true});
    REQUIRE(replies.at(0) == R"({"confirmed":true})");

    app.send(replies, "ui.confirm", confirm, {});
    app.dialogs.answer(app.dialogs.list().at(0).ticket, {});
    REQUIRE(replies.at(1) == R"({"confirmed":false})");  // closing it is no error here

    app.send(replies, "ui.confirm", confirm, {});
    app.dialogs.cancel("bar", RequestId{app.requests});
    app.dialogs.cancel("foo", RequestId{app.requests + 1});
    REQUIRE(replies.size() == 2);
    app.dialogs.cancel("foo", RequestId{app.requests});  // the plugin gives up
    REQUIRE(replies.at(2).error().code == ErrorCode::Cancelled);
    REQUIRE(app.dialogs.list().empty());

    for (const char* bad : {R"({"title":"","text":"x","confirm":"OK"})", R"({"title":"x","text":"x","confirm":""})", R"({"title":"x","text":"x"})"}) {
        INFO(bad);
        REQUIRE(app.error("ui.confirm", bad) == ErrorCode::InvalidParams);
    }
    REQUIRE(app.error("ui.pick_folder", R"({"title":"Where?","purpose":"other"})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("ui.pick_file", R"({"title":"Which?","extensions":["../x"]})") == ErrorCode::InvalidParams);
}

TEST_CASE("API: a form", "[plugin][api][ui]") {
    FakeApp app;
    app.commanding = true;
    const Json form = R"({"title":"Save","submit":"Save","fields":[
        {"key":"name","kind":"text","label":"Name","default":"Movie","max_length":10},
        {"key":"quality","kind":"choice","label":"Quality","options":[{"value":"hd","label":"HD"},{"value":"sd","label":"SD"}],"default":"hd"},
        {"key":"speed","kind":"number","label":"Speed","min":1,"max":5,"step":1,"default":2},
        {"key":"subs","kind":"toggle","label":"Subtitles","default":true},
        {"key":"videos","kind":"checklist","label":"Videos","options":[{"value":"1","label":"One"},{"value":"2","label":"Two"},{"value":"3","label":"Three"}],"default":["1","2"]}]})";
    std::vector<Result<Json>> replies;
    app.send(replies, "ui.form", form, {});
    REQUIRE(app.dialogs.list().size() == 1);
    const std::uint64_t ticket = app.dialogs.list()[0].ticket;
    REQUIRE(app.dialogs.list()[0].fields.size() == 5);

    app.dialogs.answer(ticket, {.accepted = true, .values = {{"name", std::string("longer than ten")}}});
    REQUIRE(replies.empty());  // it stays open, and says why
    REQUIRE(app.dialogs.list().at(0).problem == "Name must be at most 10 bytes long.");
    app.dialogs.answer(ticket, {.accepted = true, .values = {{"name", std::string("A")}, {"subs", false}, {"other", true}}, .checked = {{"videos", {"3", "1", "9"}}}});
    REQUIRE(replies.at(0) == R"({"values":{"name":"A","quality":"hd","speed":2,"subs":false,"videos":["1","3"]}})");

    app.send(replies, "ui.form", form, {});
    app.dialogs.close("foo");
    REQUIRE(replies.at(1).error().code == ErrorCode::Cancelled);
    app.send(replies, "ui.form", form, {});
    app.dialogs.answer(app.dialogs.list().at(0).ticket, {});
    REQUIRE(replies.at(2).error().code == ErrorCode::Cancelled);

    const auto refused = [&](const std::string& field) {
        INFO(field);
        return app.error("ui.form", R"({"title":"x","submit":"OK","fields":[)" + field + "]}") == ErrorCode::InvalidParams;
    };
    REQUIRE(refused(""));
    REQUIRE(refused(R"({"key":"dir","kind":"folder","label":"Folder"})"));  // it would open a path to the plugin
    REQUIRE(refused(R"({"key":"go","kind":"button","label":"Go","command":"go"})"));
    REQUIRE(refused(R"({"key":"a","kind":"toggle","label":"A","default":true},{"key":"a","kind":"toggle","label":"B","default":true})"));
    REQUIRE(refused(R"({"key":"a","kind":"checklist","label":"A","options":[]})"));
    REQUIRE(refused(R"({"key":"a","kind":"checklist","label":"A","options":[{"value":"1","label":"One"}],"default":["2"]})"));
}

TEST_CASE("API: pages", "[plugin][api][ui]") {
    FakeApp app;
    REQUIRE(app.ask("ui.page", R"({"sections":[{"title":"Accounts","rows":[{"icon":"person","title":"me\nand you","detail":"d","state":"Ready","progress":1.5,
        "actions":[{"label":"Remove","command":"remove","args":{"id":1},"danger":true}]}]},{"title":"Set up","kind":"steps","rows":[{"title":"First"}]}]})") == "null");
    REQUIRE(app.page.size() == 2);
    const PageRow& row = app.page[0].rows.at(0);
    REQUIRE(row.title == "me and you");
    REQUIRE(row.progress == 1.0);
    REQUIRE(row.actions == std::vector<ErrorAction>{{"Remove", "remove", R"({"id":1})", true}});
    REQUIRE(app.page[1].steps);

    std::string many;
    for (int i = 0; i < 501; ++i) many += std::string(i ? "," : "") + R"({"title":"x"})";
    REQUIRE(app.error("ui.page", R"({"sections":[{"title":"A","rows":[)" + many + "]}]}") == ErrorCode::InvalidParams);
    REQUIRE(app.error("ui.page", R"({"sections":[{"title":"A","rows":[{"title":"x","actions":[{"label":"x","command":"No Name"}]}]}]})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("ui.page", R"({"sections":[{"title":"A","rows":[{"title":"x","actions":[{"label":"x","command":"a","args":[1]}]}]}]})") == ErrorCode::InvalidParams);
    REQUIRE(app.page.size() == 2);  // the last good one stays
    REQUIRE(app.ask("ui.page", R"({"sections":[]})") == "null");
    REQUIRE(app.page.empty());
}

TEST_CASE("API: jobs", "[plugin][api][ui]") {
    FakeApp app;
    REQUIRE(app.ask("jobs.update", R"({"id":"t1","title":"Movie.mkv","state":"running","phases":[{"label":"Upload","done":1300,"total":1200},{"label":"Check","done":5,"total":0}],
        "unit":"MB","eta_s":43,"actions":[{"label":"Pause","command":"pause","args":{"id":"t1"}}]})") == "null");
    REQUIRE(app.jobs.list().size() == 1);
    const JobView job = app.jobs.list()[0];
    REQUIRE(job.phases == std::vector<JobPhase>{{"Upload", 1200, 1200}, {"Check", 5, 0}});  // E-65
    REQUIRE(job.eta_s == 43.0);
    REQUIRE(app.ask("jobs.update", R"({"id":"t1","title":"Movie.mkv","state":"done"})") == "null");
    REQUIRE(app.jobs.list().size() == 1);
    REQUIRE(app.jobs.list()[0].state == JobView::State::Done);
    REQUIRE(app.jobs.list()[0].phases.empty());
    REQUIRE(app.error("jobs.update", R"({"id":"t2","title":"x","state":"lost"})") == ErrorCode::InvalidParams);
    REQUIRE(app.error("jobs.update", R"({"id":"","title":"x","state":"done"})") == ErrorCode::InvalidParams);
    for (int i = 2; i <= 200; ++i) REQUIRE(app.ask("jobs.update", std::format(R"({{"id":"t{}","title":"x","state":"queued"}})", i)));
    REQUIRE(app.error("jobs.update", R"({"id":"t201","title":"x","state":"queued"})") == ErrorCode::NotNow);
    REQUIRE(app.ask("jobs.update", R"({"id":"t5","title":"y","state":"queued"})"));
    REQUIRE(app.ask("jobs.remove", R"({"id":"t5"})") == "null");
    REQUIRE(app.ask("jobs.remove", R"({"id":"t5"})") == "null");
    REQUIRE(app.jobs.list().size() == 199);
}

TEST_CASE("API: notifications name the plugin and are rare", "[plugin][api][ui]") {
    FakeApp app;
    REQUIRE(app.ask("ui.notify", R"({"title":"Saved","body":"Movie.mkv\nis there"})") == "null");
    REQUIRE(app.done == std::vector<std::string>{"notify Foo: Saved | Movie.mkv is there"});
    REQUIRE(app.error("ui.notify", R"({"title":"Saved","body":""})") == ErrorCode::NotNow);
    app.usage->notified.reset();
    REQUIRE(app.error("ui.notify", R"({"title":"","body":""})") == ErrorCode::InvalidParams);
}

TEST_CASE("API: passwords", "[plugin][api][secrets]") {
    FakeApp app;
    REQUIRE(app.ask("secrets.set", R"({"key":"token","value":"a\"b"})") == "null");
    REQUIRE(app.ask("secrets.get", R"({"key":"token"})") == R"({"value":"a\"b"})");
    REQUIRE(app.ask("secrets.list") == R"({"keys":["token"]})");
    REQUIRE(app.error("secrets.get", R"({"key":"other"})") == ErrorCode::NotFound);
    for (const char* key : {"", "a/b", "ä"}) {
        REQUIRE(app.error("secrets.set", std::format(R"({{"key":"{}","value":"x"}})", key)) == ErrorCode::InvalidParams);  // E-64
        REQUIRE(app.error("secrets.get", std::format(R"({{"key":"{}"}})", key)) == ErrorCode::InvalidParams);
    }
    const std::string full(16384, 'x');
    REQUIRE(app.ask("secrets.set", R"({"key":"big","value":")" + full + "\"}") == "null");  // E-63
    REQUIRE(app.error("secrets.set", R"({"key":"big","value":")" + full + "x\"}") == ErrorCode::InvalidParams);
    REQUIRE(app.ask("secrets.delete", R"({"key":"token"})") == "null");
    REQUIRE(app.ask("secrets.delete", R"({"key":"token"})") == "null");
}

TEST_CASE("API: a sign-in needs a command, and shows that it waits", "[plugin][api][sign-in]") {
    FakeApp app;
    app.manifest.auth_hosts = {"accounts.example.com"};
    REQUIRE(app.error("auth.begin") == ErrorCode::NotNow);
    app.commanding = true;
    const auto begun = app.ask("auth.begin");
    REQUIRE(begun);
    const auto value = [&](std::string_view name) {
        const auto at = begun->find(std::format("\"{}\":\"", name)) + name.size() + 4;
        return begun->substr(at, begun->find('"', at) - at);
    };
    const auto params = [&](std::string_view host) {
        return std::format(R"({{"session":"{}","url":"https://{}/auth?state=0123456789abcdef012345&redirect_uri={}"}})", value("session"), host, value("redirect_uri"));
    };
    REQUIRE(app.error("auth.open", params("evil.example.org")) == ErrorCode::InvalidParams);
    REQUIRE(app.done.empty());
    REQUIRE(app.dialogs.list().empty());

    std::vector<Result<Json>> replies;
    app.send(replies, "auth.open", params("accounts.example.com"), app.all);
    REQUIRE(replies.empty());
    REQUIRE(app.done.size() == 1);
    REQUIRE(app.done[0].starts_with("browser https://accounts.example.com/auth?"));
    REQUIRE(app.dialogs.list().at(0).kind == Prompt::Kind::SignIn);
    REQUIRE("browser " + app.dialogs.list()[0].link == app.done[0]);  // to copy, if no browser opens
    const std::uint64_t ticket = app.dialogs.list()[0].ticket;
    app.on_loop([&] { app.dialogs.answer(ticket, {.accepted = true}); });  // only the browser can finish it
    REQUIRE(replies.empty());
    app.on_loop([&] { app.dialogs.answer(ticket, {}); });
    REQUIRE(replies.at(0).error().code == ErrorCode::Cancelled);
    REQUIRE(app.dialogs.list().empty());
    REQUIRE(app.ask("auth.begin"));  // the first one is over
}
