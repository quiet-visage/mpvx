// Google Drive as a plugin, with the real host, player and library (docs/plugin-system-spec.md
// §13, §19.3). It runs twice: as a program in the sandbox, and inside mpvx as on Android. Its own
// tests are in plugins/gdrive/tests.
#include "cloud/json.hpp"
#include "gdrive/plugin.hpp"
#include "mpvx/cloud.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"
#include "plugin/manifest.hpp"
#include "sdk/http.hpp"
#include "sdk/transport.hpp"
#include "support/cloud_test_util.hpp"
#include "support/fake_google.hpp"
#include "support/media_util.hpp"
#include "support/test_util.hpp"

#include <mpv/client.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace mpvx::test;
using namespace std::chrono_literals;
using mpvx::plugin::LibraryFolderView;
using mpvx::plugin::PluginState;
namespace cloud = mpvx::cloud;
namespace fs = std::filesystem;
namespace plugin = mpvx::plugin;

namespace {

const fs::path kManifest = fs::path(MPVX_SOURCE_DIR) / "plugins/gdrive/mpvx-plugin.json";
constexpr std::string_view kClient = R"({"installed":{"client_id":"1234-abc.apps.googleusercontent.com","project_id":"my-mpvx","client_secret":"GOCSPX-one"}})";

struct World {
    TempDir tmp{"plugin-gdrive"};
    FakeGoogle google;
    std::string content = read_text(write_wav(tmp.path / "a.wav", 600));  // 4.6 MiB, so more than one request
    plugin::HostOptions options;
    std::mutex mu;
    std::vector<std::string> user, notices, desktop;  // under mu
    std::vector<std::string> opened;                  // in the browser, under mu
    std::shared_ptr<mpvx::Player> player;
    std::shared_ptr<mpvx::LibraryService> library;
    std::shared_ptr<plugin::PluginHost> host;
    std::vector<std::thread> browsers;
    std::atomic<bool> large{false};    // the test calls set_roots(), once a second as the app does
    std::atomic<bool> changed{false};

    World() {
        google.set_user("me1", "me@example.com", "Me");
        google.set_root_id("ROOT");
        google.set_granted_scope("https://www.googleapis.com/auth/drive.readonly https://www.googleapis.com/auth/drive.file");
        google.issue_code("code-1");
        FakeFile films;
        films.id = "films";
        films.name = "Films";
        films.mime = "application/vnd.google-apps.folder";
        films.parents = {"ROOT"};
        google.add_file(films);
        FakeFile movie;
        movie.id = "movie";
        movie.name = "Movie.mkv";
        movie.mime = "video/x-matroska";
        movie.parents = {"films"};
        movie.content = content;
        google.add_file(movie);
        options.state_dir = tmp.path / "state";
        options.cache_dir = tmp.path / "cache";
        options.data_dir = tmp.path / "data";
        options.runtime_dir = tmp.path / "run";
        options.launcher = MPVX_PLUGIN_LAUNCH;
        options.allow_loopback_http = true;
        options.secrets_in_file = true;
    }
    cloud::Endpoints endpoints() const {
        cloud::Endpoints e = google.endpoints();
        e.auth = "https://accounts.google.com/o/oauth2/v2/auth";
        return e;
    }
    // `inside`: without a process of its own.
    void use(bool inside) {
        if (inside) {
            mpvx::gdrive::Options o;
            o.endpoints = endpoints();
            o.backoff_scale = 0.0;
            o.recheck = 200ms;
            options.linked = {{read_text(kManifest), [o](int fd) { return mpvx::gdrive::run(*mpvx::sdk::in_process_transport(fd), o); }}};
            return;
        }
        options.bundled_dir = tmp.path / "bundled";
        const fs::path folder = options.bundled_dir / "gdrive";
        fs::create_directories(folder / "bin");
        fs::copy_file(kManifest, folder / "mpvx-plugin.json");
        fs::copy_file(MPVX_GDRIVE_TEST_PROGRAM, folder / "bin/mpvx-gdrive");
        std::ofstream(folder / "endpoints.json") << cloud::json::write(endpoints());
    }
    void start() {
        plugin::AppBridge bridge;
        bridge.library_roots = [this] {
            std::lock_guard lock(mu);
            return user;
        };
        bridge.change_library_roots = [this](const std::vector<std::string>& add, const std::vector<std::string>& remove) {
            std::lock_guard lock(mu);
            for (const std::string& uri : remove) std::erase(user, uri);
            user.append_range(add);
        };
        library = std::make_shared<mpvx::LibraryService>();
        bridge.sources_changed = [lib = std::weak_ptr(library), this] {
            changed = true;
            if (const auto l = large ? nullptr : lib.lock()) l->set_roots(roots());
        };
        bridge.ytdl = [] { return plugin::YtdlData{}; };
        bridge.media = [] { return mpvx::MediaState{}; };
        bridge.open_url = [this](const std::string& url) { browse(url); };
        bridge.notice = [this](const plugin::PluginNotice& n) {
            std::lock_guard lock(mu);
            notices.push_back(n.text);
        };
        bridge.notify = [this](const std::string& title, const std::string& body) {
            std::lock_guard lock(mu);
            desktop.push_back(title + ": " + body);
        };
        host = plugin::PluginHost::create(options, std::move(bridge));
        library->set_source_factory([h = host](std::string_view uri) { return h->make_source(uri); });
        library->set_mpv_handle_hook([h = host](mpv_handle* m) { (void)h->register_schemes(m, false); });
        library->initialize({}, roots(), tmp.path / "library-state", tmp.path / "library-cache", false);
        player = std::make_shared<mpvx::Player>();
        mpvx::PlayerOptions o = silent_options();
        o.on_handle_created = [h = host](mpv_handle* m) { REQUIRE(h->register_schemes(m, true)); };
        REQUIRE(player->initialize(o));
        host->app_ready();
    }
    void stop() {
        if (!host) return;
        host->begin_shutdown();
        player->shutdown();
        host->shutdown();
        library->shutdown();
        host.reset();
        library.reset();
        player.reset();
    }
    ~World() {
        stop();
        for (std::thread& t : browsers) t.join();
        mpvx::install_scheme_table(mpvx::SchemeTable::builtin());
    }
    // The user's browser: signs in, and follows the redirect to mpvx.
    void browse(const std::string& url) {
        std::lock_guard lock(mu);
        opened.push_back(url);
        if (!url.starts_with("https://accounts.google.com/")) return;
        const auto value = [&](std::string_view key) {
            const auto at = url.find(std::format("{}=", key)) + key.size() + 1;
            return url.substr(at, url.find('&', at) - at);
        };
        std::string redirect = value("redirect_uri");
        for (const auto& [from, to] : {std::pair("%3A", ":"), std::pair("%2F", "/")}) {
            for (auto at = redirect.find(from); at != std::string::npos; at = redirect.find(from)) redirect.replace(at, 3, to);
        }
        browsers.emplace_back([target = std::format("{}/?state={}&code=code-1&scope=x", redirect, value("state"))] {
            mpvx::sdk::HttpRequest q;
            q.url = target;
            (void)mpvx::sdk::http_perform(q);
        });
    }
    std::vector<std::string> roots() {
        std::lock_guard lock(mu);
        return user;
    }
    plugin::PluginView view() const {
        const auto all = host->plugins();
        return all.empty() ? plugin::PluginView{} : all.front();
    }
    // Runs a command; `answers` for the dialogs that it shows, in this order.
    plugin::Result<void> run(const std::string& command, const std::string& args, std::deque<plugin::PromptAnswer> answers = {}, const std::string& path = "") {
        const auto done = std::make_shared<std::promise<plugin::Result<void>>>();
        auto result = done->get_future();
        plugin::CommandContext context;
        context.source = "page";
        context.args = args;
        context.path = path;
        host->run_command("gdrive", command, context, [done](plugin::Result<void> r) { done->set_value(std::move(r)); });
        const auto until = std::chrono::steady_clock::now() + 20s;
        while (result.wait_for(10ms) != std::future_status::ready) {
            REQUIRE(std::chrono::steady_clock::now() < until);
            for (const plugin::Prompt& p : host->prompts()) {
                if (p.kind == plugin::Prompt::Kind::SignIn) continue;
                REQUIRE_FALSE(answers.empty());
                host->answer_prompt(p.ticket, answers.front());
                answers.pop_front();
                REQUIRE(wait_until([&] { return std::ranges::none_of(host->prompts(), [&](const plugin::Prompt& x) { return x.ticket == p.ticket; }); }));
            }
        }
        return result.get();
    }
    void connect() {
        plugin::PromptAnswer file;
        file.accepted = true;
        file.file = tmp.path / "client_secret.json";
        std::ofstream(file.file) << kClient;
        auto r = run("import-client", "", {file});
        INFO((r ? "" : r.error().user_message));
        REQUIRE(r);
        r = run("sign-in", "");
        INFO((r ? "" : r.error().user_message));
        REQUIRE(r);
        REQUIRE(wait_until([&] { return roots().size() == 1; }));
    }
    void add_my_drive() {
        {
            std::lock_guard lock(mu);
            user = {"gdrive://me1/root"};
        }
        library->set_roots(roots());
        host->sync_library(false);
    }
    std::vector<std::string> found(std::string_view text) const {
        std::vector<std::string> out;
        mpvx::LibraryQuery q;
        q.kind = mpvx::LibraryQuery::Kind::Search;
        q.text = text;
        for (const auto& e : library->query(q).entries) out.push_back(e.path);
        return out;
    }
    double position() const { return player->media_state().position; }
};

} // namespace

TEST_CASE("Drive plugin in mpvx: sign in, browse, play, save, and start again", "[plugin][gdrive][host]") {
    const bool inside = GENERATE(false, true);
    INFO((inside ? "inside mpvx" : "as a program"));
    World w;
    w.use(inside);
    w.start();
    REQUIRE(wait_until([&] { return w.view().id == "gdrive"; }));
    REQUIRE(w.view().state == PluginState::Stopped);  // Drive isn't used yet
    w.connect();
    REQUIRE(w.view().state == PluginState::Ready);
    REQUIRE(read_text(w.options.state_dir / "plugins/gdrive/cloud-accounts.json").contains("me@example.com"));

    // A library folder that the user adds.
    w.add_my_drive();
    REQUIRE(wait_until([&] { return w.found("Movie") == std::vector<std::string>{"gdrive://me1/file/movie"}; }));
    const LibraryFolderView folder = w.host->library_folder("gdrive://me1/root");
    REQUIRE(folder.state == LibraryFolderView::State::Ready);
    REQUIRE(folder.name == "My Drive");
    REQUIRE(folder.detail == "me@example.com");

    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1; }));
    REQUIRE(wait_until([&] { return w.player->media_state().title == "Movie.mkv"; }));
    REQUIRE(w.player->seek(500));
    REQUIRE(wait_until([&] { return w.position() > 500.1; }));

    // It also plays by its link.
    std::promise<plugin::Result<plugin::OpenedLink>> link;
    w.host->open_link("https://drive.google.com/file/d/movie/view", [&](plugin::Result<plugin::OpenedLink> r) { link.set_value(std::move(r)); });
    REQUIRE(link.get_future().get()->uri == "gdrive://me1/file/movie");
    REQUIRE(w.run("open-in-drive", "", {}, "gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] {
        std::lock_guard lock(w.mu);
        return w.opened.back() == "https://drive.google.com/file/d/movie/view";
    }));

    // Google copies a video that is on Drive already.
    plugin::PromptAnswer save;
    save.accepted = true;
    save.values["target"] = std::string("0");
    save.values["url"] = std::string("https://drive.google.com/file/d/movie/view");
    const auto saved = w.run("save-link", "", {save});
    INFO((saved ? "" : saved.error().user_message));
    REQUIRE(saved);
    REQUIRE(wait_until([&] {
        const auto jobs = w.host->jobs();
        return jobs.size() == 1 && jobs[0].state == plugin::JobView::State::Done;
    }));
    REQUIRE(wait_until([&] { return w.found("Movie").size() == 2; }));  // the copy, in the mpvx folder of My Drive

    w.stop();
    w.start();
    REQUIRE(w.found("Movie").size() == 2);  // before the plugin runs
    REQUIRE(wait_until([&] { return w.host->library_folder("gdrive://me1/root").state == LibraryFolderView::State::Ready; }));
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1; }));
}

TEST_CASE("Drive plugin in mpvx: it is killed while a video plays", "[plugin][gdrive][host]") {
    World w;
    w.google.set_trickle_ms(2);
    w.use(false);
    w.start();
    w.connect();
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1; }));

    const auto log = w.host->log("gdrive");
    const auto line = std::ranges::find_if(log, [](const std::string& l) { return l.contains("started, process "); });
    REQUIRE(line != log.end());
    const int pid = std::stoi(line->substr(line->find("process ") + 8));
    REQUIRE(::kill(pid, SIGKILL) == 0);
    REQUIRE(wait_until([&] { return w.view().state != PluginState::Ready; }));
    // Playback goes on, also at a place that wasn't loaded yet.
    const double before = w.position();
    REQUIRE(wait_until([&] { return w.position() > before + 0.5; }));
    REQUIRE(w.player->seek(550));
    REQUIRE(wait_until([&] { return w.position() > 550.2; }));
    REQUIRE_FALSE(w.host->last_stream_error("gdrive://me1/file/movie"));
    // It starts again by itself, and plays the next one.
    REQUIRE(wait_until([&] { return w.view().state == PluginState::Ready; }));
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1 && w.position() < 500; }));
}

TEST_CASE("Drive plugin in mpvx: a key that ends while a video plays", "[plugin][gdrive][host]") {
    const bool inside = GENERATE(false, true);
    World w;
    w.google.set_trickle_ms(10);  // so that the end isn't loaded yet
    w.use(inside);
    w.start();
    w.connect();
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1; }));
    w.google.fail({.path_prefix = "/drive/v3/files/movie", .status = 401, .reason = "authError", .only_media = true});
    const int before = w.google.refreshes();
    REQUIRE(w.player->seek(500));
    REQUIRE(wait_until([&] { return w.position() > 500.2; }));
    REQUIRE(w.google.refreshes() == before + 1);

    w.google.fail({.path_prefix = "/drive/v3/files/movie", .status = 403, .reason = "downloadQuotaExceeded", .count = 100, .only_media = true});
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.host->last_stream_error("gdrive://me1/file/movie").has_value(); }));
    REQUIRE_FALSE(w.host->last_stream_error("gdrive://me1/file/movie")->user_message.empty());
}

// The files are what mpvx's own Google Drive wrote (§13.3).
TEST_CASE("Drive plugin in mpvx: it takes over the accounts of mpvx's own Google Drive", "[plugin][gdrive][host][legacy]") {
    const bool inside = GENERATE(false, true);
    INFO((inside ? "inside mpvx" : "as a program"));
    World w;
    const fs::path state = w.options.state_dir;
    fs::create_directories(state);
    const std::string accounts =
        R"({"version":1,"clients":[{"id":"c1","client_id":"1234-abc.apps.googleusercontent.com","label":"my-mpvx"}],"accounts":[{"id":"me1","client":"c1","email":"me@example.com","display_name":"Me","scopes":"read","can_read":true,"can_write":true,"mpvx_folder_id":"films","app_folders":["films"],"library_setup_done":true,"added_at":1798468936,"last_used_at":1798468936}],"default_target":{"account":"me1","folder_id":"","folder_name":"mpvx"}})";
    std::ofstream(state / "cloud-accounts.json") << accounts;
    std::ofstream(state / "cloud-secrets.json")
        << R"({"version":1,"items":[{"kind":"gdrive-client-secret","key":"1234-abc.apps.googleusercontent.com","secret":"GOCSPX-one"},{"kind":"gdrive-refresh","key":"me1","secret":"rt-1"}]})";
    std::ofstream(state / "transfers.json")
        << R"({"version":1,"transfers":[{"id":"88257a5bca88b093c9048f02428b4928","account":"me1","folder_id":"films","folder_name":"mpvx","playlist_folder":"","page_url":"https://example.com/watch?v=1","format_ids":[],"format":"bv*+ba/b","kind":"direct","title":"A video","ext":"","source_key":"","thumbnail":"","state":"failed","session_uri":"","total_bytes":0,"confirmed_bytes":0,"accept_ranges":false,"error_code":"15","error_message":"yt-dlp failed.","drive_file_id":"","web_view_link":"","attempts":0,"not_before":0,"created_at":1798468936,"updated_at":4000000000,"staging_dir":""}]})";
    w.use(inside);

    // While a window of the older mpvx is open, nothing is copied.
    const int old_window = ::open((state / "transfers.json.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(::flock(old_window, LOCK_EX | LOCK_NB) == 0);
    w.start();
    REQUIRE(wait_until([&] { return w.view().state == PluginState::Blocked; }));
    REQUIRE(w.view().reason == plugin::BlockReason::NotReady);
    REQUIRE(w.view().message.contains("Close the other mpvx window"));
    REQUIRE_FALSE(fs::exists(state / "plugins/gdrive/cloud-accounts.json"));
    ::close(old_window);
    w.stop();

    // Without a new sign-in, the videos are there and play.
    w.start();
    REQUIRE(wait_until([&] { return w.view().state == PluginState::Ready; }));
    REQUIRE(wait_until([&] { return w.host->jobs().size() == 1; }));
    REQUIRE(w.host->jobs()[0].title == "A video");
    w.add_my_drive();
    REQUIRE(wait_until([&] { return w.found("Movie") == std::vector<std::string>{"gdrive://me1/file/movie"}; }));
    REQUIRE(w.player->load_file("gdrive://me1/file/movie"));
    REQUIRE(wait_until([&] { return w.position() > 0.1; }));
    REQUIRE(w.opened.empty());
    REQUIRE(read_text(state / "cloud-accounts.json") == accounts);
    REQUIRE(read_text(state / "cloud-secrets.json").contains("rt-1"));
    w.stop();

    // Only once: accounts that the user removes from the plugin don't come back.
    fs::remove_all(state / "plugins/gdrive");
    w.start();
    REQUIRE(wait_until([&] { return w.view().id == "gdrive"; }));
    REQUIRE_FALSE(wait_until([&] { return fs::exists(state / "plugins/gdrive/cloud-accounts.json"); }, 1s));
}

TEST_CASE("Drive plugin in mpvx: its manifest", "[plugin][gdrive]") {
    const auto m = plugin::parse_manifest(read_text(kManifest));
    INFO((m ? "" : m.error().field + ": " + m.error().message));
    REQUIRE(m);
    REQUIRE(m->id == "gdrive");
    // The addresses are the ones that mpvx has always used, so libraries and histories stay valid.
    REQUIRE(m->schemes.size() == 1);
    mpvx::SchemeRule built_in = mpvx::SchemeTable::builtin().rules().front();
    built_in.owner = "gdrive";
    REQUIRE(m->schemes.front() == built_in);
    // No drive.google.com links in a menu: mpvx opens those itself, through `links`.
    for (const auto& c : m->commands) REQUIRE_FALSE(std::ranges::contains(c.contexts, std::string("link")));

    // Every command is known to the plugin.
    World w;
    w.use(true);
    w.start();
    for (const auto& c : m->commands) {
        INFO(c.id);
        std::promise<plugin::Result<void>> done;
        auto result = done.get_future();
        plugin::CommandContext context;
        context.source = "page";
        w.host->run_command("gdrive", c.id, context, [&](plugin::Result<void> r) { done.set_value(std::move(r)); });
        while (result.wait_for(5ms) != std::future_status::ready) {
            for (const plugin::Prompt& p : w.host->prompts()) w.host->answer_prompt(p.ticket, {});
        }
        const auto r = result.get();
        REQUIRE((r || r.error().code != plugin::ErrorCode::InvalidParams));
    }
}

// Compares the plugin with the built-in Drive (§19.5). It takes a minute, so it only runs when it
// is asked for: mpvx_tests "[.speed]"
namespace {

using Clock = std::chrono::steady_clock;
double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
double middle(std::vector<double> v) {
    std::ranges::sort(v);
    return v.empty() ? 0.0 : v[v.size() / 2];
}
// Until the first picture after `action`, in milliseconds.
double until_shown(mpvx::Player& player, const std::function<void()>& action) {
    const auto before = player.media_state().seeks;
    const auto t0 = Clock::now();
    action();
    while (player.media_state().seeks == before) {
        REQUIRE(Clock::now() - t0 < 20s);
        std::this_thread::sleep_for(100us);
    }
    return ms(Clock::now() - t0);
}
// One start, and one seek to a part that wasn't loaded yet.
void open_and_seek(mpvx::Player& player, std::vector<double>& starts, std::vector<double>& seeks) {
    starts.push_back(until_shown(player, [&] { REQUIRE(player.load_file("gdrive://me1/file/long")); }));
    seeks.push_back(until_shown(player, [&] { REQUIRE(player.seek(3500, true)); }));
    REQUIRE(player.stop());
    REQUIRE(wait_until([&] { return player.media_state().load == 0; }));
}

} // namespace

TEST_CASE("Drive plugin in mpvx: speed", "[.speed]") {
    World w;
    FakeFile film;
    film.id = "long";
    film.name = "Long.wav";
    film.mime = "video/x-matroska";
    film.parents = {"films"};
    film.content = read_text(write_wav(w.tmp.path / "long.wav", 3600));  // 27 MiB
    w.google.add_file(film);

    cloud::CloudOptions o;
    o.state_dir = w.tmp.path / "built-in/state";
    o.cache_dir = w.tmp.path / "built-in/cache";
    o.endpoints = w.google.endpoints();
    o.force_file_secrets = true;
    o.open_browser = fake_browser(w.google);
    const auto built_in = cloud::CloudService::create(o);
    std::promise<void> ready;
    built_in->import_client(read_fixture("client_secret_installed.json"), [&](const cloud::Result<std::string>& client) {
        REQUIRE(client);
        built_in->sign_in(*client, std::nullopt, cloud::ScopeSet::ReadAndAppFiles, [&](const cloud::Result<cloud::Account>& a) {
            REQUIRE(a);
            ready.set_value();
        });
    });
    ready.get_future().get();
    mpvx::PlayerOptions options = silent_options();
    options.extra_options.emplace_back("cache", "no");  // or a seek would find everything in memory
    options.on_handle_created = [&](mpv_handle* m) { built_in->register_gdrive(m, true); };
    mpvx::Player other;
    REQUIRE(other.initialize(options));

    w.use(std::getenv("MPVX_TEST_INSIDE") != nullptr);  // for a debugger
    w.start();
    w.connect();
    REQUIRE(mpv_set_property_string(w.player->handle(), "cache", "no") >= 0);

    std::vector<double> old_starts, old_seeks, starts, seeks, cold, unused;
    for (int i = 0; i < 40; ++i) {  // in turns, so that both get the same conditions
        open_and_seek(other, old_starts, old_seeks);
        open_and_seek(*w.player, starts, seeks);
    }
    {
        std::lock_guard lock(w.mu);
        w.user.clear();  // or it would start for its folder
    }
    for (int i = 0; i < 15; ++i) {
        w.stop();
        w.start();
        REQUIRE(mpv_set_property_string(w.player->handle(), "cache", "no") >= 0);
        std::this_thread::sleep_for(100ms);
        const bool runs = w.view().state != PluginState::Stopped;
        const double t = until_shown(*w.player, [&] { REQUIRE(w.player->load_file("gdrive://me1/file/long")); });
        if (!runs) cold.push_back(t);
        REQUIRE(w.player->stop());
        REQUIRE(wait_until([&] { return w.player->media_state().load == 0; }));
    }
    WARN(std::format("first picture: built in {:.1f} ms, plugin {:.1f} ms, plugin that must start {:.1f} ms ({} runs)", middle(old_starts), middle(starts), middle(cold), cold.size()));
    WARN(std::format("seek: built in {:.1f} ms, plugin {:.1f} ms", middle(old_seeks), middle(seeks)));

    // A library of 100 000 videos: how long the window's thread waits in the calls it makes.
    const auto window = [&] {
        const auto t0 = Clock::now();
        (void)w.host->library_folder("gdrive://me1/root");
        (void)w.host->jobs();
        (void)w.host->prompts();
        (void)w.host->plugins();
        return ms(Clock::now() - t0);
    };
    std::vector<double> idle, busy;
    for (int i = 0; i < 2000; ++i) {
        idle.push_back(window());
        std::this_thread::sleep_for(1ms);
    }
    // Nothing is known about it, as after signing in.
    w.stop();
    std::filesystem::remove_all(w.options.cache_dir);
    for (int i = 0; i < 100'000; ++i) {
        FakeFile f;
        f.id = std::format("v{}", i);
        f.name = std::format("Video {}.mkv", i);
        f.mime = "video/x-matroska";
        f.parents = {"films"};
        w.google.add_file(f);
    }
    w.user = {"gdrive://me1/root"};
    w.large = true;
    const std::filesystem::path saved = w.options.cache_dir / "plugins/gdrive/mirror/me1.json";
    REQUIRE_FALSE(std::filesystem::exists(saved));
    const auto t0 = Clock::now();
    auto last = t0;
    w.start();
    for (bool all = false; !all;) {
        for (int i = 0; i < 50; ++i) {
            busy.push_back(window());
            std::this_thread::sleep_for(1ms);
        }
        all = std::filesystem::exists(saved);  // written once it is complete
        if (Clock::now() - last > 1s) {
            if (w.changed.exchange(false)) w.library->set_roots(w.roots());
            last = Clock::now();
        }
        if (Clock::now() - t0 > 100s) {
            const LibraryFolderView f = w.host->library_folder("gdrive://me1/root");
            std::string log;
            for (const std::string& l : w.host->log("gdrive")) log += l.substr(0, 200) + "\n";
            const auto asked = w.google.requests();
            for (std::size_t i = asked.size() - std::min<std::size_t>(asked.size(), 6); i < asked.size(); ++i) log += asked[i].method + " " + asked[i].path + "?" + asked[i].query.substr(0, 150) + "\n";
            INFO(static_cast<int>(f.state) << " " << f.message << " found " << w.found("Video").size() << ", requests " << w.google.requests().size() << "\n" << log);
            FAIL("no list");
        }
    }
    const double listed = ms(Clock::now() - t0) / 1000;
    mpvx::LibraryQuery q;  // not a search, which looks at 20 000 entries at most
    q.kind = mpvx::LibraryQuery::Kind::List;
    q.folder = "gdrive://me1/folder/films";
    q.limit = 200'000;
    const auto videos = w.library->query(q).entries;
    REQUIRE(std::ranges::count_if(videos, [](const auto& e) { return e.path.starts_with("gdrive://me1/file/v"); }) == 100'000);
    std::ranges::sort(idle);
    std::ranges::sort(busy);
    const auto worst = [](const std::vector<double>& v) { return v[v.size() * 99 / 100]; };
    WARN(std::format("100 000 videos listed in {:.1f} s; the window's calls take {:.3f} ms (99 %: {:.3f}, most: {:.3f}), without a sync {:.3f} ms (99 %: {:.3f}, most: {:.3f})",
                     listed, middle(busy), worst(busy), busy.back(), middle(idle), worst(idle), idle.back()));

    // What an unused plugin adds to the start of mpvx, on the thread of the window.
    std::vector<double> with, without;
    for (int i = 0; i < 20; ++i) {
        for (const bool bundled : {true, false}) {
            plugin::HostOptions h = w.options;
            h.state_dir = w.tmp.path / std::format("start-{}-{}", i, bundled);
            if (!bundled) h.bundled_dir.clear();
            plugin::AppBridge nothing;
            nothing.library_roots = [] { return std::vector<std::string>{}; };
            nothing.media = [] { return mpvx::MediaState{}; };
            nothing.sources_changed = [] {};
            const auto from = Clock::now();
            const auto host = plugin::PluginHost::create(h, std::move(nothing));
            host->app_ready();
            (bundled ? with : without).push_back(ms(Clock::now() - from));
            host->begin_shutdown();
            host->shutdown();
        }
    }
    WARN(std::format("start of the host: {:.2f} ms with the unused plugin, {:.2f} ms without", middle(with), middle(without)));

    REQUIRE(middle(starts) - middle(old_starts) <= 10);
    REQUIRE_FALSE(cold.empty());
    REQUIRE(middle(cold) - middle(old_starts) <= 50);
    REQUIRE(middle(seeks) - middle(old_seeks) <= 2);
    REQUIRE(worst(busy) <= 1);
    other.shutdown();
    built_in->shutdown();
}
