// Plugins in the app: the queue, Settings › Plugins and the command line
// (docs/plugin-system-spec.md §5.6, §12.1, §16, E-34, E-35).
#include "app/plugin_bridge.hpp"
#include "platform/linux/plugin_args.hpp"
#include "support/plugin_ui.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace mpvx;
using test::PluginsHarness;
using test::view;
using plugin::BlockReason;
using plugin::ErrorCode;
using plugin::PluginOrigin;
using plugin::PluginState;
using plugin::PluginView;

// --- Settings › Plugins -------------------------------------------------------------------------

TEST_CASE("Settings › Plugins: the words for every state", "[ui][plugin]") {
    using enum PluginState;
    const auto status = [](PluginState s, bool enabled = true) { return app::plugin_status(view("a", s, enabled)); };
    REQUIRE(status(Stopped, false) == "Off");
    REQUIRE(status(Stopping, false) == "Stopping…");
    REQUIRE(status(Stopping) == "Stopping…");
    REQUIRE(status(Stopped) == "Starts when needed");
    REQUIRE(status(Starting) == "Running");
    REQUIRE(status(Ready) == "Running");
    REQUIRE(status(Backoff) == "Restarting…");
    REQUIRE(status(Failed) == "Stopped after repeated errors");
    PluginView open = view("a", Ready);
    open.isolated = false;
    REQUIRE(app::plugin_status(open) == "Running · Not isolated");
}

TEST_CASE("Settings › Plugins: switch, restart and log", "[ui][plugin]") {
    PluginsHarness h({view("a", PluginState::Ready), view("b", PluginState::Stopped, false)});
    REQUIRE(h.shows("Running"));
    REQUIRE(h.shows("Off"));
    h.press("Plugin a", slint::language::AccessibleRole::Checkbox);
    h.press("Plugin b", slint::language::AccessibleRole::Checkbox);
    REQUIRE(h.host->calls == std::vector<std::string>{"off a", "on b"});
    REQUIRE(h.store->plugin_switches() == std::map<std::string, bool>{{"a", false}, {"b", true}});

    h.press("Restart");  // only the running one has it
    REQUIRE(h.host->calls.back() == "restart a");
    REQUIRE_FALSE(h.shows("Log of Plugin a"));
    h.press("Show log");
    REQUIRE(h.shows("Log of Plugin a"));
    REQUIRE(std::string(h.ui->global<PluginUi>().get_log()) == "a: started\nhello\n");
    h.press("Hide log");
    REQUIRE_FALSE(h.shows("Log of Plugin a"));
}

TEST_CASE("Settings › Plugins: why a plugin can't run, and the fix", "[ui][plugin]") {
    PluginView blocked = view("a", PluginState::Blocked);
    blocked.reason = BlockReason::NoSandbox;
    blocked.message = "This system needs a one-time permission.";
    blocked.commands = "sudo true";
    PluginsHarness h({blocked});
    h.host->system_notes = {"A note about this system."};
    REQUIRE(h.shows("This system needs a one-time permission."));
    REQUIRE(h.shows("Commands that fix this"));
    REQUIRE(h.shows("Copy commands"));
    REQUIRE(h.ctrl->summary() == "1 plugin · 1 problem");
    h.press("Try again");
    REQUIRE(h.host->calls == std::vector<std::string>{"restart a"});

    // The host reports a change from its own thread; the page follows once.
    h.host->views = {view("a", PluginState::Ready)};
    h.host->on_changed();
    h.host->on_changed();
    REQUIRE(h.shows("Copy commands"));
    h.pump();
    REQUIRE_FALSE(h.shows("Copy commands"));
    REQUIRE(h.shows("Running"));
    REQUIRE(h.shows("A note about this system."));

    h.host->views.clear();
    h.ctrl->refresh();
    REQUIRE(h.shows("No plugins are installed."));
    REQUIRE(h.ctrl->summary() == "No plugins installed");
}

TEST_CASE("Settings › Plugins: --plugin-dev doesn't change the config", "[ui][plugin]") {
    PluginView dev = view("a", PluginState::Ready);
    dev.origin = PluginOrigin::Development;
    PluginsHarness h({dev, view("b", PluginState::Stopped)});
    h.press("Plugin a", slint::language::AccessibleRole::Checkbox);
    REQUIRE(h.host->calls == std::vector<std::string>{"off a"});
    REQUIRE(h.store->plugin_switches().empty());

    // Reload: the file has the last word, except for a plugin in development.
    h.host->calls.clear();
    h.store->reload(parse_config("[plugin-a]\nenabled = false\n[plugin-b]\nenabled = false\n"));
    REQUIRE(h.host->calls == std::vector<std::string>{"off b"});
}

TEST_CASE("Settings: Plugins is in the rail and on the overview only with plugin support", "[ui][plugin]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::Plugins);
    h.press("Plugins", slint::language::AccessibleRole::Tab);
    h.settings->open(SettingsPage::Overview);
    REQUIRE(h.ui->get_settings_cards()->row_count() == 10);
    h.settings->open(SettingsPage::Library);

    const auto without = MainWindow::create();
    without->set_settings_open(true);
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(without, "Plugins")) {
        REQUIRE(e.accessible_role() != slint::language::AccessibleRole::Tab);
    }
}

TEST_CASE("Settings › Library: a folder whose plugin is unknown is kept and shown as missing", "[ui][plugin]") {
    PluginsHarness h({});
    h.store->reload(parse_config("[library]\nroots = [\"jellyfin://home/folder/42\"]\n"));
    h.settings->open(SettingsPage::Library);
    bool found = false;
    const auto rows = h.ui->get_settings_rows();
    for (std::size_t i = 0; i < rows->row_count(); ++i) {
        const auto items = rows->row_data(i)->items;
        for (std::size_t k = 0; items && k < items->row_count(); ++k) {
            const RootItem item = *items->row_data(k);
            if (std::string_view(item.uri) != "jellyfin://home/folder/42") continue;
            found = true;
            REQUIRE(item.missing);
            REQUIRE(std::string_view(item.detail) == "Needs a plugin that opens jellyfin:// folders");
        }
    }
    REQUIRE(found);
}

// --- The queue ----------------------------------------------------------------------------------

namespace {

struct Queued {
    std::shared_ptr<PlaybackQueue> queue = std::make_shared<PlaybackQueue>();
    std::vector<std::string> done;
    plugin::AppBridge bridge;
    std::optional<plugin::Result<void>> answer;
    plugin::AppBridge::Answer keep = [this](plugin::Result<void> r) { answer = std::move(r); };

    explicit Queued(std::initializer_list<const char*> paths) {
        std::vector<QueueItem> items;
        for (const char* p : paths) items.push_back({p, p});
        if (!items.empty()) queue->replace({}, std::move(items), 1);
        app::bridge_queue(bridge, queue,
                          {.stop = [this] { done.push_back("stop"); },
                           .step = [this](int by) { done.push_back("step " + std::to_string(by)); return by < 0; },
                           .open = [this](const std::string& p, const std::string& t) { done.push_back("open " + p + " " + t); },
                           .play_entry = [this](const std::string& p) { done.push_back("entry " + p); },
                           .show = [this](const std::string& p) { done.push_back("show " + p); },
                           .queue_edited = [this] { done.push_back("edited"); },
                           .fullscreen = [this](bool on) { done.push_back(on ? "fullscreen" : "window"); return !on || !queue->empty(); }},
                          [](const std::function<void()>& fn) { fn(); });
    }
    std::string paths() const {
        std::string out;
        for (const QueueItem& i : queue->items()) out += i.path;
        return out;
    }
};

} // namespace

TEST_CASE("Fullscreen: a plugin hears if nothing is open", "[plugin][queue]") {
    Queued q({"a"}), nothing({});
    q.bridge.set_fullscreen(true, q.keep);
    REQUIRE(q.answer->has_value());
    nothing.bridge.set_fullscreen(true, nothing.keep);
    REQUIRE(nothing.answer->error().code == ErrorCode::NotNow);
    nothing.bridge.set_fullscreen(false, nothing.keep);
    REQUIRE(nothing.answer->has_value());
}

TEST_CASE("Queue: a plugin adds, removes and clears like the user", "[plugin][queue]") {
    Queued q({"a", "b", "c"});  // b is current
    q.bridge.queue_add("d", "D", false, q.keep);
    REQUIRE(q.answer->has_value());
    q.bridge.queue_add("e", "E", true, q.keep);
    REQUIRE(q.paths() == "abecd");
    REQUIRE(q.done == std::vector<std::string>{"edited", "edited"});

    plugin::QueueView seen;
    q.bridge.queue([&](plugin::QueueView v) { seen = std::move(v); });
    REQUIRE(seen.entries.size() == 5);
    REQUIRE(seen.entries[2].title == "E");
    REQUIRE(seen.current == 1);

    // E-34
    q.bridge.queue_remove(2, "c", q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::Stale);
    q.bridge.queue_remove(9, "c", q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::Stale);
    q.bridge.queue_remove(1, "b", q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::NotNow);
    q.bridge.queue_remove(2, "e", q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE(q.paths() == "abcd");

    q.bridge.queue_clear(q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE(q.paths() == "b");  // what is playing stays
}

TEST_CASE("Queue: full, or nothing in it yet", "[plugin][queue]") {
    Queued q({});
    q.bridge.queue_add("a", "A", false, q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE(q.done == std::vector<std::string>{"open a A"});

    // E-35
    std::vector<QueueItem> many(kMaxQueueItems, QueueItem{"x", "x"});
    q.queue->replace({}, std::move(many), 0);
    for (const bool next : {false, true}) {
        q.bridge.queue_add("a", "A", next, q.keep);
        REQUIRE(q.answer->error().code == ErrorCode::NotNow);
    }
    REQUIRE(q.queue->size() == kMaxQueueItems);

    q.done.clear();
    q.bridge.stop();
    q.bridge.step(-1, q.keep);
    REQUIRE(q.answer->has_value());
    q.bridge.open("/v/b.mkv", "B");
    REQUIRE(q.done == std::vector<std::string>{"stop", "step -1", "open /v/b.mkv B"});
    q.bridge.step(1, q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::NotNow);  // the end of the queue
}

TEST_CASE("Queue: a cleared queue stays cleared when the list of the folder arrives", "[plugin][queue]") {
    Queued q({});
    const auto generation = q.queue->replace({}, {{"b", "B"}}, 0, /*provisional=*/true);  // as after player.open
    q.bridge.queue_clear(q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE_FALSE(q.queue->resolve(generation, {{"a", "A"}, {"b", "B"}, {"c", "C"}}));
    REQUIRE(q.paths() == "b");
}

TEST_CASE("Queue: a plugin plays an entry and keeps the queue", "[plugin][queue]") {
    Queued q({"a", "b", "c"});  // b is current
    q.bridge.queue_play(2, "c", q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE(q.queue->position() == 2);
    REQUIRE(q.paths() == "abc");
    REQUIRE(q.done == std::vector<std::string>{"entry c", "edited"});
    q.bridge.queue_play(0, "b", q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::Stale);
    q.bridge.queue_play(3, "c", q.keep);
    REQUIRE(q.answer->error().code == ErrorCode::Stale);
    REQUIRE(q.queue->position() == 2);

    // The current one: goes on, or starts again after a stop.
    q.done.clear();
    q.bridge.queue_play({}, {}, q.keep);
    q.bridge.queue_play(2, "c", q.keep);
    REQUIRE(q.done == std::vector<std::string>{"show c", "edited", "show c", "edited"});

    Queued none({});
    none.bridge.queue_play({}, {}, none.keep);
    REQUIRE(none.answer->error().code == ErrorCode::NotNow);
    REQUIRE(none.done.empty());
}

TEST_CASE("Queue: a playlist becomes the queue", "[plugin][queue]") {
    Queued q({"a", "b", "c"});
    q.bridge.play_playlist({"id", "Rewatch", 2}, {{"x", "X"}, {"y", "Y"}}, 1, q.keep);
    REQUIRE(q.answer->has_value());
    REQUIRE(q.paths() == "xy");
    REQUIRE(q.queue->current()->title == "Y");
    REQUIRE(q.queue->source() == QueueSource{QueueSourceKind::Playlist, "id", "Rewatch"});
    REQUIRE(q.done == std::vector<std::string>{"show y", "edited"});
}

TEST_CASE("Playlists: plugins see the store's, the last changed first", "[plugin][playlists]") {
    test::TempDir tmp("plugin_playlists");
    const auto store = std::make_shared<PlaylistStore>(PlaylistStore::Options{.dir = tmp.path / "playlists", .post = {}, .now_ms = {}});
    const auto old = store->create("Old");
    const auto recent = store->create("New");
    PlaylistEntry e;
    e.key = e.path = "/v/a.mkv";
    e.title = "A";
    REQUIRE(store->add(*recent, e));
    plugin::AppBridge bridge;
    app::bridge_playlists(bridge, store);
    const auto seen = bridge.playlists();
    REQUIRE(seen.size() == 2);
    REQUIRE(seen[0].id == *recent);
    REQUIRE(seen[0].name == "New");
    REQUIRE(seen[0].count == 1);
    REQUIRE(seen[1].id == *old);
}

TEST_CASE("Playlists: a plugin changes them like the user, and a deleted one comes back", "[plugin][playlists]") {
    test::TempDir tmp("plugin_playlist_edits");
    const auto store = std::make_shared<PlaylistStore>(PlaylistStore::Options{.dir = tmp.path / "playlists", .post = {}, .now_ms = {}});
    plugin::AppBridge bridge;
    bridge.watch_info = [](const std::string&) { return plugin::WatchInfo{90, 0, false}; };
    std::string text;
    std::function<void()> undo;
    app::bridge_playlists(bridge, store, [&](std::string t, std::function<void()> u) { text = std::move(t); undo = std::move(u); });
    const auto paths = [&](const std::string& id) {
        std::string out;
        for (const PlaylistEntry& e : store->get(id)->entries) out += e.path + " ";
        return out;
    };

    for (const char* bad : {"", "  ", "two\nlines"}) REQUIRE(bridge.playlist_create(bad).error().code == ErrorCode::InvalidParams);
    const std::string id = *bridge.playlist_create(" Rewatch ");
    REQUIRE(store->get(id)->name == "Rewatch");
    const std::string file = (tmp.path / "a.mkv").string();
    std::ofstream(file) << "12345";
    REQUIRE(*bridge.playlist_add(id, {{file, "A"}, {"/v/b.mkv", "B"}, {file, "A"}}) == 3);
    REQUIRE(store->get(id)->entries[0].size == 5);
    REQUIRE(store->get(id)->entries[0].duration_sec > 89);
    REQUIRE(store->get(id)->entries[1].key == "/v/b.mkv");

    // The second copy of a video is another entry.
    REQUIRE(bridge.playlist_move({id, 2, file}, 1));
    REQUIRE(paths(id) == file + " " + file + " /v/b.mkv ");
    REQUIRE(bridge.playlist_move({id, 0, file}, 99));
    REQUIRE(paths(id) == file + " /v/b.mkv " + file + " ");
    REQUIRE(bridge.playlist_remove({id, 2, file}));
    REQUIRE(paths(id) == file + " /v/b.mkv ");
    REQUIRE(bridge.playlist_remove({id, 1, file}).error().code == ErrorCode::Stale);
    REQUIRE(bridge.playlist_move({id, 9, file}, 0).error().code == ErrorCode::Stale);

    REQUIRE(bridge.playlist_rename(id, "Again"));
    REQUIRE(bridge.playlist_rename(id, "").error().code == ErrorCode::InvalidParams);
    REQUIRE(bridge.playlist_delete(id, "MCP"));
    REQUIRE_FALSE(store->get(id));
    REQUIRE(text == "MCP deleted the playlist Again");
    REQUIRE(bridge.playlist_delete(id, "MCP").error().code == ErrorCode::NotFound);
    undo();
    REQUIRE(paths(id) == file + " /v/b.mkv ");
    REQUIRE(bridge.playlist_restore(id));  // it is back already
    REQUIRE(bridge.playlist_delete(id, "MCP"));
    REQUIRE(bridge.playlist_restore(id));
    REQUIRE(store->get(id)->name == "Again");
    for (const char* none : {"nope", "../../x", "00000000000000000000000000000000"}) {
        REQUIRE(bridge.playlist_restore(none).error().code == ErrorCode::NotFound);
        REQUIRE(bridge.playlist_add(none, {{file, "A"}}).error().code == ErrorCode::NotFound);
        REQUIRE(bridge.playlist_rename(none, "x").error().code == ErrorCode::NotFound);
    }

    // All or nothing at the limit.
    REQUIRE(bridge.playlist_add(id, std::vector<plugin::QueueEntry>(kMaxPlaylistEntries, {"/v/c.mkv", "C"})).error().code == ErrorCode::NotNow);
    REQUIRE(store->get(id)->entries.size() == 2);
}

TEST_CASE("Playlists: plugins can't change one of a newer mpvx", "[plugin][playlists]") {
    test::TempDir tmp("plugin_playlist_newer");
    Playlist newer;
    newer.id = "0123456789abcdef0123456789abcdef";
    newer.name = "Newer";
    newer.version = kPlaylistFormatVersion + 1;
    std::filesystem::create_directories(tmp.path / "playlists");
    std::ofstream(tmp.path / "playlists" / (newer.id + ".tsv")) << serialize_playlist(newer);
    const auto store = std::make_shared<PlaylistStore>(PlaylistStore::Options{.dir = tmp.path / "playlists", .post = {}, .now_ms = {}});
    plugin::AppBridge bridge;
    app::bridge_playlists(bridge, store);
    REQUIRE(bridge.playlists().at(0).read_only);
    REQUIRE(bridge.playlist_add(newer.id, {{"/v/a.mkv", "A"}}).error().code == ErrorCode::NotNow);
    REQUIRE(bridge.playlist_rename(newer.id, "x").error().code == ErrorCode::NotNow);
    REQUIRE(bridge.playlist_delete(newer.id, "MCP").error().code == ErrorCode::NotNow);
    REQUIRE(store->get(newer.id));
}

// --- Command line -------------------------------------------------------------------------------

TEST_CASE("Command line: files and plugin options", "[plugin][cli]") {
    const auto parse = [](std::initializer_list<const char*> args) { return platform::parse_command_line(std::span(args.begin(), args.size())); };
    REQUIRE(parse({})->open_target.empty());
    REQUIRE(parse({"a.mkv", "b.mkv"})->open_target == "a.mkv");
    REQUIRE(parse({"--other"})->open_target == "--other");  // as before

    const auto dev = parse({"--plugin-dev", "/p/foo/", "--plugin-no-sandbox", "a.mkv"});
    REQUIRE(dev);
    REQUIRE(dev->open_target == "a.mkv");
    REQUIRE(dev->dev->folder == "/p/foo/");
    REQUIRE_FALSE(dev->dev->isolated);
    REQUIRE(parse({"--plugin-dev", "foo"})->dev->folder == std::filesystem::current_path() / "foo");
    REQUIRE(parse({"--plugin-dev", "foo"})->dev->isolated);
    REQUIRE(parse({"--plugin-check", "/p/foo"})->check == "/p/foo");

    const auto exec = parse({"--plugin-exec", "mcp", "--stdio", "--plugin-dev", ""});
    REQUIRE(exec);
    REQUIRE(exec->exec == "mcp");
    REQUIRE(exec->exec_args == std::vector<std::string>{"--stdio", "--plugin-dev", ""});  // all of it is the plugin's
    REQUIRE(parse({"--plugin-exec", "mcp"})->exec_args.empty());

    for (const auto& wrong : std::initializer_list<std::initializer_list<const char*>>{
             {"--plugin-exec"}, {"--plugin-exec", ""}, {"--plugin-exec", "--stdio"}, {"a.mkv", "--plugin-exec", "mcp"},
             {"--plugin-dev"}, {"--plugin-dev", ""}, {"--plugin-dev", "--plugin-no-sandbox"}, {"--plugin-check"},
             {"--plugin-no-sandbox"}, {"--plugin-no-sandbox", "a.mkv"}, {"--plugin-check", "/p", "--plugin-no-sandbox"},
             {"--plugin-check", "/p", "--plugin-dev", "/p"}, {"--plugin-nonsense"}, {"a.mkv", "--plugin-x"}}) {
        REQUIRE_FALSE(parse(wrong));
    }
}

TEST_CASE("Command line: where the parts of an installed mpvx are", "[plugin][cli]") {
    test::TempDir tmp("prefix");
    const auto installed = platform::plugin_host_options(tmp.path / "bin/mpvx");
    REQUIRE(installed.launcher == tmp.path / "lib/mpvx/mpvx-plugin-launch");
    REQUIRE(installed.bundled_dir == tmp.path / "lib/mpvx/plugins");
    REQUIRE(installed.runtime_dir.is_absolute());
    std::filesystem::create_directories(tmp.path / "build");
    std::ofstream(tmp.path / "build/mpvx-plugin-launch") << "x";
    const auto built = platform::plugin_host_options(tmp.path / "build/mpvx");
    REQUIRE(built.launcher == tmp.path / "build/mpvx-plugin-launch");
    REQUIRE(built.bundled_dir == tmp.path / "build/plugins");
}
