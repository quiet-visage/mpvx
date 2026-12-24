// Installing plugins, their settings, their commands and their shortcuts in the app
// (docs/plugin-system-spec.md §10.3, §10.4, §11.4, §12).
#include "app/key_controller.hpp"
#include "support/plugin_ui.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>
#include <vector>

using namespace mpvx;
using plugin::BlockReason;
using plugin::PluginOrigin;
using plugin::PluginState;
using plugin::PluginView;
using test::PluginsHarness;
using test::view;
using Role = slint::language::AccessibleRole;
using Calls = std::vector<std::string>;

namespace {

plugin::Consent consent(std::uint64_t ticket, std::string id) {
    plugin::Consent c;
    c.ticket = ticket;
    c.name = "Plugin " + id;
    c.id = std::move(id);
    c.version = "1.2.0";
    c.source = "owner/repo";
    c.permissions = {{"See what is playing", false, false}, {"Use the internet", true, false}};
    return c;
}

plugin::PluginSetting setting(plugin::PluginSettingKind kind, std::string key, plugin::PluginSettingValue fallback) {
    plugin::PluginSetting s;
    s.kind = kind;
    s.label = "The " + key;
    s.key = std::move(key);
    s.fallback = std::move(fallback);
    return s;
}

plugin::PluginCommand command(std::string id, std::vector<std::string> contexts, std::string shortcut = {}) {
    plugin::PluginCommand c;
    c.label = "Do " + id;
    c.id = std::move(id);
    c.contexts = std::move(contexts);
    c.shortcut = std::move(shortcut);
    return c;
}

plugin::Error failure(plugin::ErrorCode code, std::string text) {
    plugin::Error e;
    e.code = code;
    e.user_message = std::move(text);
    return e;
}

KeyChord chord(std::string_view text) {
    const auto c = parse_chord(text);
    REQUIRE(c);
    return *c;
}

KeyInput key(std::string_view text, bool ctrl = false) {
    KeyInput in{};
    in.text = slint::SharedString(text);
    in.ctrl = ctrl;
    return in;
}

} // namespace

TEST_CASE("Plugins page: the list, and asking before something is installed", "[ui][plugin]") {
    PluginsHarness h({});
    h.host->store.available = {{"a", "Plugin a", "Does things.", "owner/repo", "1.2.0", true}};
    h.ctrl->refresh();
    REQUIRE(h.shows("Available"));
    REQUIRE(h.shows("a · 1.2.0 · github.com/owner/repo"));
    h.press("Install");
    REQUIRE(h.host->calls == Calls{"install a"});
    REQUIRE(h.shows("Installing…"));
    REQUIRE_FALSE(h.ui->global<PluginUi>().get_consent().open);

    h.host->questions.at(0)(consent(7, "a"));
    REQUIRE_FALSE(h.ui->global<PluginUi>().get_consent().open);  // the answer comes on another thread
    h.pump();
    REQUIRE(h.shows("Install Plugin a?"));
    REQUIRE(h.find("a · 1.2.0 · github.com/owner/repo").size() == 2);  // also in the question
    REQUIRE(h.shows("See what is playing"));
    REQUIRE(h.shows("Use the internet"));
    REQUIRE_FALSE(h.shows("mpvx's developers haven't reviewed this plugin. Only continue if you trust its author."));
    h.press("Cancel");
    REQUIRE(h.host->calls.back() == "discard 7");
    REQUIRE_FALSE(h.shows("Install Plugin a?"));

    h.press("Install");
    h.host->questions.at(1)(consent(8, "a"));
    h.pump();
    h.press_last("Install");
    REQUIRE(h.host->calls.back() == "approve 8");
    REQUIRE_FALSE(h.shows("Install Plugin a?"));
}

TEST_CASE("Plugins page: a plugin from GitHub that nobody reviewed", "[ui][plugin]") {
    PluginsHarness h({});
    h.ui->global<PluginUi>().invoke_install_from("https://github.com/owner/repo/");
    REQUIRE(h.host->calls == Calls{"install from owner/repo"});
    REQUIRE(h.ui->global<PluginUi>().get_repo_busy());
    plugin::Consent c = consent(1, "a");
    c.origin = PluginOrigin::Unlisted;
    c.old_list = true;
    h.host->questions.at(0)(c);
    h.pump();
    REQUIRE_FALSE(h.ui->global<PluginUi>().get_repo_busy());
    REQUIRE(h.shows("mpvx's developers haven't reviewed this plugin. Only continue if you trust its author."));

    // Another question waits: a click that is meant for the first plugin mustn't install the second.
    h.ui->global<PluginUi>().invoke_install_from("owner/other");
    h.host->questions.at(1)(consent(2, "b"));
    h.pump();
    REQUIRE(h.shows("Install Plugin a?"));
    REQUIRE_FALSE(h.shows("Install Plugin b?"));
    h.press_last("Install");
    REQUIRE(h.host->calls.back() == "approve 1");
    h.pump();
    REQUIRE(h.shows("Install Plugin b?"));
    REQUIRE_FALSE(h.shows("mpvx's developers haven't reviewed this plugin. Only continue if you trust its author."));
    h.press("Cancel");
    REQUIRE(h.host->calls.back() == "discard 2");
    h.pump();

    h.ui->global<PluginUi>().invoke_install_from("owner/none");
    h.host->questions.at(2)(std::unexpected(failure(plugin::ErrorCode::NotFound, "There is no such repository.")));
    h.pump();
    REQUIRE(h.shows("There is no such repository."));
    REQUIRE_FALSE(h.ui->global<PluginUi>().get_consent().open);
    REQUIRE(h.notices.empty());

    // The user has gone on to something else meanwhile.
    h.ui->global<PluginUi>().invoke_install_from("owner/none");
    h.ui->set_settings_open(false);
    h.host->questions.at(3)(std::unexpected(failure(plugin::ErrorCode::NotFound, "There is no such repository.")));
    h.pump();
    REQUIRE(h.notices == Calls{"There is no such repository."});
}

TEST_CASE("Plugins page: the list is only loaded when the user wants it", "[ui][plugin]") {
    PluginsHarness h({});
    h.ctrl->page_opened();
    REQUIRE(h.host->calls == Calls{"refresh"});
    REQUIRE_FALSE(h.shows("Load the list"));
    Config quiet = h.store->config();
    quiet.plugins.check_updates = false;
    h.store->replace(quiet);
    h.ctrl->page_opened();
    REQUIRE(h.host->calls.size() == 1);
    h.press("Load the list");
    REQUIRE(h.host->calls == Calls{"refresh", "refresh"});
}

TEST_CASE("Plugins page: updates, and approval that is needed again", "[ui][plugin]") {
    PluginView old = view("a", PluginState::Ready);
    old.update = "2.0.0";
    PluginView changed = view("b", PluginState::Blocked);
    changed.reason = BlockReason::NotApproved;
    PluginsHarness h({old, changed});
    REQUIRE(h.ctrl->summary() == "2 plugins · 1 problem · 1 update");
    h.press("Update to 2.0.0");
    REQUIRE(h.host->calls == Calls{"install a"});
    plugin::Consent c = consent(3, "a");
    c.replaces = "1.0.0";
    c.permissions.back().added = true;
    h.host->questions.at(0)(c);
    h.pump();
    REQUIRE(h.shows("Update Plugin a?"));
    REQUIRE(h.shows("Use the internet  (new)"));
    h.press("Cancel");

    h.press("Review permissions…");
    REQUIRE(h.host->calls.back() == "review b");
    REQUIRE_FALSE(h.shows("Try again"));  // that wouldn't help
    h.host->questions.at(1)(consent(4, "b"));
    h.pump();
    REQUIRE(h.shows("Allow Plugin b?"));

    // Without new permissions there is nothing to ask.
    h.press("Cancel");
    h.press("Update to 2.0.0");
    h.host->questions.at(2)(std::optional<plugin::Consent>());
    h.pump();
    REQUIRE_FALSE(h.ui->global<PluginUi>().get_consent().open);
    REQUIRE_FALSE(h.shows("Updating…"));
}

TEST_CASE("Plugins page: installing turns on what an earlier installation left turned off", "[ui][plugin]") {
    PluginsHarness h({});
    h.store->set_plugin_enabled("a", false);
    h.store->set_plugin_value("a", "n", 3.0);
    h.ui->global<PluginUi>().invoke_install("a");
    h.host->questions.at(0)(consent(5, "a"));
    h.pump();
    h.press_last("Install");
    REQUIRE(h.store->plugin_switches().at("a"));
    // The host hears what the config says now, before it installs.
    REQUIRE(h.host->calls == Calls{"install a", "on a", "approve 5"});
    REQUIRE(h.host->settings.at("a") == ConfigStore::PluginValues{{"n", 3.0}});

    // What was chosen for another plugin with this ID isn't for this one.
    h.ui->global<PluginUi>().invoke_install("a");
    plugin::Consent other = consent(6, "a");
    other.other_owner = true;
    h.host->questions.at(1)(other);
    h.pump();
    h.press_last("Install");
    REQUIRE_FALSE(h.store->plugin_values().contains("a"));
    REQUIRE(h.host->settings.at("a").empty());
}

TEST_CASE("A plugin's page: its settings are the same controls as mpvx's own", "[ui][plugin]") {
    using enum plugin::PluginSettingKind;
    PluginView v = view("a", PluginState::Ready);
    v.settings.push_back({setting(Toggle, "on", false), false, ""});
    plugin::PluginSetting number = setting(Number, "count", 2.0);
    number.min = 1;
    number.max = 9;
    number.step = 1;
    v.settings.push_back({number, 2.0, ""});
    plugin::PluginSetting choice = setting(Choice, "size", std::string("s"));
    choice.options = {{"s", "Small"}, {"l", "Large"}};
    v.settings.push_back({choice, std::string("s"), ""});
    v.settings.push_back({setting(Text, "name", std::string()), std::string("x"), "Is too long."});
    v.settings.push_back({setting(Folder, "place", std::string()), std::string(), ""});
    plugin::PluginSetting button = setting(Button, "go", false);
    button.command = "check";
    v.settings.push_back({button, false, ""});
    v.settings.push_back({setting(Executable, "tool", std::string()), std::string(), ""});
    PluginsHarness h({v});
    h.press("Settings…");
    REQUIRE(h.host->calls == Calls{"page a"});

    const PluginDetails d = h.ui->global<PluginUi>().get_details();
    REQUIRE(d.settings->row_count() == 7);
    REQUIRE(d.settings->row_data(2)->choice_index == 0);
    REQUIRE(std::string_view(d.settings->row_data(3)->error) == "Is too long.");
    REQUIRE(d.settings->row_data(3)->modified);
    REQUIRE(h.shows("The on"));

    const auto& g = h.ui->global<PluginUi>();
    g.invoke_setting_bool(0, true);
    g.invoke_setting_number(1, 5);
    g.invoke_setting_choice(2, 1);
    g.invoke_setting_choice(2, 9);  // no such choice
    g.invoke_setting_text(3, "some \"text\"");
    using Values = ConfigStore::PluginValues;
    const Values all{{"on", true}, {"count", 5.0}, {"size", std::string("l")}, {"name", std::string("some \"text\"")}};
    REQUIRE(h.store->plugin_values().at("a") == all);
    REQUIRE(h.host->settings.at("a") == all);
    g.invoke_setting_bool(0, false);  // the default isn't written
    g.invoke_setting_reset(1);
    g.invoke_setting_reset(3);
    REQUIRE(h.store->plugin_values().at("a") == Values{{"size", std::string("l")}});

    h.picked = {DialogStatus::Selected, "/videos/here"};
    g.invoke_setting_action(4);
    REQUIRE(h.asked_for_folder);
    REQUIRE(h.store->plugin_values().at("a").at("place") == ConfigStore::PluginValue(std::string("/videos/here")));
    h.picked = {DialogStatus::Selected, "/usr/bin/true"};
    g.invoke_setting_action(6);
    REQUIRE_FALSE(h.asked_for_folder);
    REQUIRE(h.store->plugin_values().at("a").at("tool") == ConfigStore::PluginValue(std::string("/usr/bin/true")));
    for (const DialogStatus nothing : {DialogStatus::Cancelled, DialogStatus::Busy, DialogStatus::Unavailable}) {
        h.picked = {nothing, "/other"};
        g.invoke_setting_action(4);
        REQUIRE(h.store->plugin_values().at("a").at("place") == ConfigStore::PluginValue(std::string("/videos/here")));
        REQUIRE(h.shows("Close the other file dialog first.") == (nothing == DialogStatus::Busy));
    }
    g.invoke_setting_action(5);
    REQUIRE(h.host->calls.back() == "run a check settings ");
}

TEST_CASE("A plugin's page: numbers with a fraction, and an update with other choices", "[ui][plugin]") {
    using enum plugin::PluginSettingKind;
    PluginView v = view("a", PluginState::Ready);
    plugin::PluginSetting number = setting(Number, "part", 0.1);
    number.max = 0.3;
    number.step = 0.1;
    v.settings.push_back({number, 0.1, ""});
    plugin::PluginSetting choice = setting(Choice, "size", std::string("s"));
    choice.options = {{"s", "Small"}, {"l", "Large"}};
    v.settings.push_back({choice, std::string("s"), ""});
    PluginsHarness h({v});
    const auto& g = h.ui->global<PluginUi>();
    g.invoke_open_page("a");
    // The slider has floats: 0.3f is more than 0.3, which the plugin would never get.
    g.invoke_setting_number(0, 0.3f);
    REQUIRE(h.store->plugin_values().at("a").at("part") == ConfigStore::PluginValue(0.3));
    g.invoke_setting_number(0, 0.2f);
    REQUIRE(h.store->plugin_values().at("a").at("part") == ConfigStore::PluginValue(0.2));

    const auto labels = [&] {
        const auto rows = g.get_details().settings->row_data(1)->choices;
        Calls out;
        for (std::size_t i = 0; i < rows->row_count(); ++i) out.emplace_back(*rows->row_data(i));
        return out;
    };
    const auto before = g.get_details().settings->row_data(1)->choices;
    h.ctrl->refresh();
    REQUIRE(g.get_details().settings->row_data(1)->choices == before);  // an open list stays
    h.host->views[0].settings[1].setting.options = {{"xl", "Huge"}, {"s", "Small"}};
    h.ctrl->refresh();
    REQUIRE(labels() == Calls{"Huge", "Small"});
    g.invoke_setting_choice(1, 0);
    REQUIRE(h.store->plugin_values().at("a").at("size") == ConfigStore::PluginValue(std::string("xl")));
}

TEST_CASE("A plugin's page: homepage, permissions, isolation and removing", "[ui][plugin]") {
    PluginView v = view("a", PluginState::Ready);
    v.author = "Someone";
    v.source = "owner/repo";
    v.homepage = "https://example.org/a";
    v.permissions = {{"See what is playing", false, false}};
    v.removable = true;
    v.can_allow = true;
    PluginsHarness h({v, view("b", PluginState::Ready)});
    h.ui->global<PluginUi>().invoke_open_page("a");
    REQUIRE(h.shows("a · 1.0.0 · by Someone · github.com/owner/repo"));
    REQUIRE(h.shows("See what is playing"));
    REQUIRE_FALSE(h.shows("Plugin b"));
    REQUIRE_FALSE(h.shows("Check for updates"));  // mpvx's own setting is on the list's page
    h.press("Homepage");
    REQUIRE(h.opened == Calls{"https://example.org/a"});

    h.press("Run without isolation…");
    REQUIRE(h.host->calls.back() == "page a");  // asks first
    h.press("Run without isolation");
    REQUIRE(h.host->calls.back() == "allow a");

    h.press("Remove…");
    REQUIRE(h.host->calls.back() == "allow a");
    h.store->set_plugin_value("a", "place", std::string("/videos/here"));
    h.press("Remove, keep its data");
    REQUIRE(h.host->calls.back() == "remove a");
    REQUIRE(h.store->plugin_values().contains("a"));
    REQUIRE(h.shows("Plugin b"));  // back on the list

    h.ui->global<PluginUi>().invoke_open_page("a");
    h.press("Remove with its data…");
    h.press("Remove and delete its data");
    REQUIRE(h.host->calls.back() == "remove a with data");
    REQUIRE_FALSE(h.store->plugin_values().contains("a"));  // another plugin can get this ID, and with it the folder

    // A page whose plugin disappears closes.
    h.ui->global<PluginUi>().invoke_open_page("b");
    h.host->views.clear();
    h.ctrl->refresh();
    REQUIRE(h.ui->global<PluginUi>().get_details().id.empty());
    REQUIRE(h.shows("Check for updates"));
}

TEST_CASE("Commands of plugins: menus, links and errors", "[ui][plugin]") {
    PluginView v = view("a", PluginState::Ready);
    v.actions = {command("one", {"player"}), command("two", {"item", "player"}), command("three", {"link"})};
    v.links = {"https://example.org/v/*", "https://example.org/exact"};
    PluginView off = view("b", PluginState::Stopped, false);
    off.actions = {command("four", {"player", "item"})};
    PluginsHarness h({v, off});
    const auto& g = h.ui->global<PluginUi>();
    REQUIRE(g.get_player_commands()->row_count() == 2);
    REQUIRE(g.get_item_commands()->row_count() == 1);
    h.current = "/v/now.mkv";
    g.invoke_run_in_player("a", "one");
    g.invoke_run_on_item("a", "two", "/v/card.mkv");
    REQUIRE(h.host->calls == Calls{"run a one player /v/now.mkv", "run a two item /v/card.mkv"});

    REQUIRE(h.ctrl->open_link("https://example.org/v/42"));
    REQUIRE(h.host->calls.back() == "run a three link https://example.org/v/42");
    REQUIRE(h.ctrl->open_link("https://example.org/exact"));
    REQUIRE_FALSE(h.ctrl->open_link("https://example.org/exact/more"));
    REQUIRE_FALSE(h.ctrl->open_link("https://example.com/v/42"));

    h.host->answers.at(0)({});
    h.host->answers.at(1)(std::unexpected(failure(plugin::ErrorCode::Unavailable, "Plugin a: It is turned off.")));
    h.pump();
    REQUIRE(h.notices == Calls{"Plugin a: It is turned off."});

    // The user has closed one of its dialogs: that isn't an error.
    h.host->answers.at(2)(std::unexpected(failure(plugin::ErrorCode::Cancelled, "")));
    h.pump();
    REQUIRE(h.notices.size() == 1);
}

TEST_CASE("Shortcuts of plugins: after the built-in ones, and only where they are free", "[ui][plugin][keybinds]") {
    PluginView v = view("a", PluginState::Ready);
    v.actions = {command("free", {"player"}, "ctrl+alt+j"), command("taken", {"global"}, "space"), command("none", {"item"}), command("link", {"link"})};
    PluginView w = view("b", PluginState::Ready);
    w.actions = {command("same", {"global"}, "ctrl+alt+j")};
    PluginsHarness h({v, w});
    h.settings->keybinds().set_commands({});  // the harness makes the settings after the first refresh
    std::vector<app::CommandKey> keys;
    h.settings->keybinds().on_commands_changed = [&](const std::vector<app::CommandKey>& k) { keys = k; };
    h.ctrl->refresh();
    REQUIRE(keys.size() == 4);  // not the one that needs a link
    REQUIRE(keys[0].key() == "plugin-a_free");
    REQUIRE(keys[0].chords == Bindings{chord("ctrl+alt+j")});
    REQUIRE(keys[0].ctx == Ctx::Player);
    REQUIRE(keys[1].chords.empty());  // Space plays and pauses
    REQUIRE(keys[2].on_video);
    REQUIRE(keys[3].chords.empty());  // the first plugin has it

    // The user's choice comes before another plugin's default.
    h.store->set_plugin_keybind("plugin-b_same", Bindings{chord("ctrl+alt+j")});
    REQUIRE(keys[0].chords.empty());
    REQUIRE(keys[3].chords == Bindings{chord("ctrl+alt+j")});

    // The dispatcher runs them after the built-in ones.
    std::vector<std::string> ran;
    int toggled = 0;
    h.ui->on_play_pause_clicked([&] { ++toggled; });
    const auto controller = app::KeyController::install(h.ui, h.store->config().keybinds, {.default_speed = {}, .open_settings = {}, .back_in_settings = {},
        .toggle_autoplay = {}, .dismiss_end_hud = {}, .add_to_playlist = {}, .toggle_queue = {},
        .run_command = [&](const app::CommandKey& c) { ran.push_back(c.key()); }});
    controller->set_commands(keys);
    KeyContext player{};
    player.view = AppViewMode::Player;
    KeyInput j = key("j", true);
    j.alt = true;
    REQUIRE(controller->handle(j, player));
    REQUIRE(ran == Calls{"plugin-b_same"});
    j.repeat = true;
    REQUIRE(controller->handle(j, player));  // held down: used, but not run again
    REQUIRE(ran.size() == 1);
    REQUIRE(controller->handle(key(" "), player));
    REQUIRE(toggled == 1);
}

TEST_CASE("Keybinds page: a plugin's commands can be bound, replaced and reset", "[ui][plugin][keybinds]") {
    PluginView v = view("a", PluginState::Ready);
    v.actions = {command("one", {"player"}, "ctrl+alt+j"), command("two", {"player"})};
    PluginsHarness h({});
    h.host->views = {v};
    std::vector<app::CommandKey> keys;
    app::KeybindsController& k = h.settings->keybinds();
    k.on_commands_changed = [&](const std::vector<app::CommandKey>& c) { keys = c; };
    h.ctrl->refresh();
    h.settings->open(SettingsPage::Keybinds);

    const auto rows = h.ui->get_keybind_rows();
    const std::size_t n = rows->row_count();
    REQUIRE(std::string_view(rows->row_data(n - 3)->label) == "PLUGIN A");
    REQUIRE(rows->row_data(n - 3)->is_header);
    REQUIRE(std::string_view(rows->row_data(n - 2)->label) == "Do one");
    const int one = static_cast<int>(kActionCount);

    // Space belongs to a built-in action: ask, then take it.
    h.ui->invoke_keybind_capture_started(one + 1, 0);
    h.ui->invoke_keybind_capture_input(key(" "));
    REQUIRE(h.ui->get_keybind_capture().state == CaptureState::Conflict);
    h.ui->invoke_keybind_conflict_resolved(true);
    REQUIRE(keys[1].chords == Bindings{chord("space")});
    REQUIRE(std::ranges::find(h.store->config().keybinds[Action::PlayPause], chord("space")) == h.store->config().keybinds[Action::PlayPause].end());

    // The other way round: a built-in action takes a plugin's key.
    h.ui->invoke_keybind_capture_started(static_cast<int>(std::to_underlying(Action::PlayPause)), 0);
    KeyInput j = key("j", true);
    j.alt = true;
    h.ui->invoke_keybind_capture_input(j);
    REQUIRE(std::string_view(h.ui->get_keybind_capture().message).contains("\"Do one\" (Plugin a)"));
    h.ui->invoke_keybind_conflict_resolved(true);
    REQUIRE(keys[0].chords.empty());
    REQUIRE(h.store->plugin_keybind("plugin-a_one") == Bindings{});  // and stays so after a restart

    h.ui->invoke_keybind_reset(one);
    REQUIRE(keys[0].chords == Bindings{chord("ctrl+alt+j")});
    REQUIRE_FALSE(h.store->plugin_keybind("plugin-a_one"));  // the default isn't written

    // Space is the default of a built-in action. A plugin that wants it too doesn't get it by a reset (§10.4).
    v.actions[1].shortcut = "space";
    h.host->views = {v};
    h.ctrl->refresh();
    h.ui->invoke_keybind_reset(static_cast<int>(std::to_underlying(Action::PlayPause)));
    h.ui->invoke_keybind_reset(one + 1);
    REQUIRE(keys[1].chords.empty());
    REQUIRE(h.store->config().keybinds == Keymap::defaults());
    REQUIRE_FALSE(h.store->plugin_keybind("plugin-a_two"));
    REQUIRE_FALSE(h.ui->get_keybind_rows()->row_data(n - 1)->modified);  // there is nothing to reset

    // A plugin that is gone can't take part in a conflict any more.
    h.ui->invoke_keybind_capture_started(static_cast<int>(std::to_underlying(Action::PlayPause)), 1);
    h.ui->invoke_keybind_capture_input(j);
    REQUIRE(h.ui->get_keybind_capture().state == CaptureState::Conflict);
    h.settings->keybinds().set_commands({});
    REQUIRE(h.ui->get_keybind_capture().state == CaptureState::Idle);
    h.ctrl->refresh();
    h.ui->invoke_keybind_capture_started(one + 1, 0);
    h.ui->invoke_keybind_capture_input(key(" "));
    h.ui->invoke_keybind_conflict_resolved(true);
    REQUIRE(keys[1].chords == Bindings{chord("space")});

    // "Reset all" and its Undo include plugins.
    h.ui->invoke_keybinds_reset_all();
    REQUIRE(keys[1].chords.empty());
    REQUIRE(h.store->config().keybinds == Keymap::defaults());
    h.ui->invoke_toast_action_clicked();
    REQUIRE(keys[1].chords == Bindings{chord("space")});

    h.settings->set_search("plugin a");
    REQUIRE(h.ui->get_keybind_rows()->row_count() == 3);
}
