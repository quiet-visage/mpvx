// Plugins in the app: the queue, Settings › Plugins and the command line
// (docs/plugin-system-spec.md §5.6, §12.1, §16, E-34, E-35).
#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/plugin_bridge.hpp"
#include "app/plugin_controller.hpp"
#include "app/settings_controller.hpp"
#include "platform/linux/plugin_args.hpp"
#include "support/test_util.hpp"

#include <private/slint_testing_internal.h>
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL
#endif
#include <slint-testing.h>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace mpvx;
using plugin::BlockReason;
using plugin::ErrorCode;
using plugin::PluginOrigin;
using plugin::PluginState;
using plugin::PluginView;

namespace {

struct FakeHost : plugin::PluginHost {
    std::vector<PluginView> views;
    std::vector<std::string> system_notes, calls;
    std::function<void()> on_changed;

    void app_ready() override {}
    void media_changed() override {}
    void begin_shutdown() override {}
    void shutdown() override {}
    std::vector<PluginView> plugins() const override { return views; }
    std::vector<std::string> notes() const override { return system_notes; }
    std::vector<std::string> log(std::string_view id) const override { return {std::string(id) + ": started", "hello"}; }
    void set_on_changed(std::function<void()> fn) override { on_changed = std::move(fn); }
    void set_enabled(std::string_view id, bool on) override { calls.push_back(std::string(on ? "on " : "off ") + std::string(id)); }
    void restart(std::string_view id) override { calls.push_back("restart " + std::string(id)); }
};

PluginView view(std::string id, PluginState state, bool enabled = true) {
    PluginView v;
    v.id = id;
    v.name = "Plugin " + id;
    v.version = "1.0.0";
    v.state = state;
    v.enabled = enabled;
    return v;
}

struct PluginsHarness {
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<ConfigStore> store = std::make_shared<ConfigStore>(parse_config(""), "/nonexistent-mpvx-test/config.toml");
    std::shared_ptr<LibraryService> library = std::make_shared<LibraryService>();
    std::shared_ptr<app::ConfigPersistence> persistence = std::make_shared<app::ConfigPersistence>(store, library);
    std::shared_ptr<FakeHost> host = std::make_shared<FakeHost>();
    std::shared_ptr<app::PluginController> ctrl;
    std::shared_ptr<app::SettingsController> settings;

    explicit PluginsHarness(std::vector<PluginView> views) {
        ui->window().set_size(slint::LogicalSize({1280.f, 2800.f}));
        host->views = std::move(views);
        ctrl = app::PluginController::install(ui, host, store);
        app::SettingsRuntime rt;
        rt.plugins_summary = [this] { return ctrl->summary(); };
        rt.config_replaced = [this] { ctrl->apply_config(); };
        settings = app::SettingsController::install(ui, store, persistence, std::move(rt));
        settings->open(SettingsPage::Plugins);
    }
    // Runs what was posted to the event loop.
    void pump() {
        slint::invoke_from_event_loop([] { slint::quit_event_loop(); });
        slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    }
    auto find(std::string_view label) { return slint::testing::ElementHandle::find_by_accessible_label(ui, label); }
    bool shows(std::string_view label) { return !find(label).empty(); }
    void press(std::string_view label, slint::language::AccessibleRole role = slint::language::AccessibleRole::Button) {
        for (const auto& e : find(label)) {
            if (e.accessible_role() == role) return e.invoke_accessible_default_action();
        }
        FAIL("no such control: " << label);
    }
};

} // namespace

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
    REQUIRE(h.ui->get_settings_cards()->row_count() == 11);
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
                           .step = [this](int by) { done.push_back("step " + std::to_string(by)); },
                           .open = [this](const std::string& p, const std::string& t) { done.push_back("open " + p + " " + t); },
                           .queue_edited = [this] { done.push_back("edited"); }},
                          [](const std::function<void()>& fn) { fn(); });
    }
    std::string paths() const {
        std::string out;
        for (const QueueItem& i : queue->items()) out += i.path;
        return out;
    }
};

} // namespace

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
    q.bridge.step(-1);
    q.bridge.open("/v/b.mkv");
    REQUIRE(q.done == std::vector<std::string>{"stop", "step -1", "open /v/b.mkv "});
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

    for (const auto& wrong : std::initializer_list<std::initializer_list<const char*>>{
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
    REQUIRE(platform::plugin_host_options(tmp.path / "build/mpvx").launcher == tmp.path / "build/mpvx-plugin-launch");
}
