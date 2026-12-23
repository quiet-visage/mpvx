// Headless Slint UI tests for Settings (docs/configuration-ui-spec.md §11.3), same harness as
// test_picker_ui.cpp / test_mini_player_ui.cpp.

#include "support/slint_testing.hpp"
#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/key_controller.hpp"
#include "app/settings_controller.hpp"
#include "mpvx/config.hpp"
#include "mpvx/platform/caps.hpp"
#include "mpvx/keymap.hpp"

#include <private/slint_testing_internal.h>
// The prebuilt Slint enables the testing feature but not the experimental flag that gates the
// header-only ElementHandle wrapper (same as test_mini_player_ui.cpp).
#ifndef SLINT_FEATURE_EXPERIMENTAL
#    define SLINT_FEATURE_EXPERIMENTAL
#endif
#include <slint-testing.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

std::string_view sv(std::u8string_view k) { return {reinterpret_cast<const char*>(k.data()), k.size()}; }

mpvx::FieldId field(std::string_view section, std::string_view key) {
    auto id = mpvx::find_config_field(section, key);
    REQUIRE(id.has_value());
    return *id;
}

// A window wired like main.cpp, with fake side effects.
struct Harness {
    slint::ComponentHandle<MainWindow> ui = (ensure_slint_testing_backend(), MainWindow::create());
    std::shared_ptr<mpvx::ConfigStore> store;
    std::shared_ptr<mpvx::LibraryService> library = std::make_shared<mpvx::LibraryService>();
    std::shared_ptr<mpvx::app::ConfigPersistence> persistence;
    std::shared_ptr<mpvx::app::SettingsController> settings;
    std::shared_ptr<mpvx::app::KeyController> keys;

    std::vector<std::pair<std::string, std::string>> mpv_props;
    std::vector<bool> handoff;
    int history_cleared = 0;
    int play_pause = 0;
    std::vector<float> speeds;

    explicit Harness(mpvx::LoadResult loaded = mpvx::parse_config(""),
                     const std::function<void(mpvx::app::SettingsRuntime&)>& customize = {}) {
        store = std::make_shared<mpvx::ConfigStore>(std::move(loaded), "/nonexistent-mpvx-test/config.toml");
        persistence = std::make_shared<mpvx::app::ConfigPersistence>(store, library);
        store->on_dirty = [p = persistence]() { p->schedule(); };
        mpvx::app::SettingsRuntime rt;
        rt.set_mpv_property = [this](std::string_view n, std::string v) { mpv_props.emplace_back(n, v); };
        rt.set_video_handoff_paused = [this](bool p) { handoff.push_back(p); };
        rt.clear_watch_history = [this] { ++history_cleared; };
        rt.default_library_root = [] { return std::filesystem::path("/home/test/Videos"); };
        if (customize) customize(rt);
        settings = mpvx::app::SettingsController::install(ui, store, persistence, std::move(rt));
        std::weak_ptr<mpvx::app::SettingsController> weak = settings;
        keys = mpvx::app::KeyController::install(
            ui, store->config().keybinds,
            {.default_speed = {},
             .open_settings = [weak] { if (auto s = weak.lock()) s->open(mpvx::SettingsPage::Overview); },
             .back_in_settings = [weak] {
                 if (auto s = weak.lock()) s->close();
                 return true;
             },
             .toggle_autoplay = {},
             .dismiss_end_hud = {},
             .add_to_playlist = {},
             .toggle_queue = {},
             .run_command = {}});
        store->on_keymap_changed = [this] {
            keys->set_keymap(store->config().keybinds);
            settings->on_keymap_changed();
        };
        mpvx::app::apply_preferences(*ui, store->config());
        mpvx::app::apply_session_defaults(*ui, store->config());
        ui->on_play_pause_clicked([this] { ++play_pause; });
        ui->on_speed_changed([this](float s) { speeds.push_back(s); });
    }

    // store->on_dirty holds persistence, which holds store: break the cycle so the store,
    // persistence and library are freed (LeakSanitizer).
    ~Harness() {
        if (store) store->on_dirty = nullptr;
    }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    std::vector<std::string> crumbs() const {
        std::vector<std::string> out;
        auto m = ui->get_settings_breadcrumbs();
        for (std::size_t i = 0; i < m->row_count(); ++i) out.emplace_back(*m->row_data(i));
        return out;
    }

    std::optional<SettingRow> row(mpvx::FieldId id) const {
        auto m = ui->get_settings_rows();
        for (std::size_t i = 0; i < m->row_count(); ++i) {
            if (auto r = m->row_data(i); r && r->id == id) return r;
        }
        return std::nullopt;
    }

    void press(std::u8string_view k) {
        ui->window().dispatch_key_press_event(slint::SharedString(sv(k)));
        ui->window().dispatch_key_release_event(slint::SharedString(sv(k)));
    }
    void press(std::string_view k) {
        ui->window().dispatch_key_press_event(slint::SharedString(k));
        ui->window().dispatch_key_release_event(slint::SharedString(k));
    }
    void press_ctrl(std::string_view k) {
        const auto ctrl = slint::SharedString(sv(slint::platform::key_codes::Control));
        ui->window().dispatch_key_press_event(ctrl);
        press(k);
        ui->window().dispatch_key_release_event(ctrl);
    }

    slint::SharedVector<slint::testing::ElementHandle> find(std::string_view label) const {
        return slint::testing::ElementHandle::find_by_accessible_label(ui, label);
    }
    bool click(std::string_view label) const {
        auto found = find(label);
        if (found.empty()) return false;
        found[0].invoke_accessible_default_action();
        return true;
    }
    // Elements with this label and role (a Text inside a button also carries its text).
    std::vector<slint::testing::ElementHandle> find_role(std::string_view label,
                                                         slint::language::AccessibleRole role) const {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : find(label)) {
            if (e.accessible_role() == role) out.push_back(e);
        }
        return out;
    }
    std::size_t buttons(std::string_view label) const {
        return find_role(label, slint::language::AccessibleRole::Button).size();
    }
    bool click_button(std::string_view label) const {
        auto found = find_role(label, slint::language::AccessibleRole::Button);
        if (found.empty()) return false;
        found[0].invoke_accessible_default_action();
        return true;
    }

    // --- Keybinds ---
    std::optional<KeybindRow> keybind_row(mpvx::Action a) const {
        auto m = ui->get_keybind_rows();
        for (std::size_t i = 0; i < m->row_count(); ++i) {
            if (auto r = m->row_data(i); r && !r->is_header && r->action == static_cast<int>(a)) return r;
        }
        return std::nullopt;
    }
    static std::vector<std::string> chord_texts(const KeybindRow& r) {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < r.chords->row_count(); ++i) out.emplace_back(r.chords->row_data(i)->text);
        return out;
    }
    static std::vector<std::string> cap_labels(const ChordView& c) {
        std::vector<std::string> out;
        for (std::size_t i = 0; i < c.caps->row_count(); ++i) out.emplace_back(c.caps->row_data(i)->label);
        return out;
    }
    std::vector<std::string> keybind_labels() const {
        std::vector<std::string> out;
        auto m = ui->get_keybind_rows();
        for (std::size_t i = 0; i < m->row_count(); ++i) out.emplace_back(m->row_data(i)->label);
        return out;
    }
    std::vector<std::string> bound(mpvx::Action a) const {
        std::vector<std::string> out;
        for (mpvx::KeyChord c : store->config().keybinds[a]) out.push_back(mpvx::format_chord(c));
        return out;
    }
    CaptureView capture() const { return ui->get_keybind_capture(); }
    void search(std::string_view q) {
        ui->set_settings_search_query(slint::SharedString(q));
        ui->invoke_settings_search_changed(slint::SharedString(q));
    }
    // Presses `k` while holding the given modifier keys (in order).
    void press_with(std::initializer_list<std::u8string_view> mods, std::string_view k) {
        for (auto m : mods) ui->window().dispatch_key_press_event(slint::SharedString(sv(m)));
        press(k);
        for (auto m : mods) ui->window().dispatch_key_release_event(slint::SharedString(sv(m)));
    }
    // Element queries skip what is clipped away, so Keybinds tests use a window tall enough to
    // show the whole list.
    void tall() { ui->window().set_size(slint::LogicalSize({1280.f, 2800.f})); }
    void advance(uint64_t ms) { slint::cbindgen_private::slint_mock_elapsed_time(ms); }
    void click_at(float x, float y) {
        const slint::LogicalPosition p({x, y});
        ui->window().dispatch_pointer_move_event(p);
        ui->window().dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
        ui->window().dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
    }
};

int action_id(mpvx::Action a) { return static_cast<int>(std::to_underlying(a)); }

KeyInput key_input(std::string_view text, bool ctrl = false) {
    KeyInput in{};
    in.text = slint::SharedString(text);
    in.ctrl = ctrl;
    return in;
}

} // namespace

TEST_CASE("Settings opens and closes without touching view state", "[ui][settings]") {
    struct Case {
        AppViewMode view;
        MiniState mini;
    };
    for (const Case c : {Case{AppViewMode::Player, MiniState::Hidden}, Case{AppViewMode::Picker, MiniState::Hidden},
                         Case{AppViewMode::Picker, MiniState::Tile}, Case{AppViewMode::Picker, MiniState::Pill}}) {
        Harness h;
        h.ui->set_view_mode(c.view);
        h.ui->set_mini_state(c.mini);
        h.ui->set_active_popover(ActivePopover::AppMenu);
        h.ui->invoke_settings_opened(SettingsCategory::Overview);
        REQUIRE(h.ui->get_settings_open());
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Overview);  // the root page
        REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
        REQUIRE(h.ui->get_view_mode() == c.view);
        REQUIRE(h.ui->get_mini_state() == c.mini);
        h.ui->invoke_settings_closed();
        REQUIRE_FALSE(h.ui->get_settings_open());
        REQUIRE(h.ui->get_view_mode() == c.view);
        REQUIRE(h.ui->get_mini_state() == c.mini);
        REQUIRE(h.handoff == std::vector<bool>{true, false});  // video hand-off paused while covered
    }

    SECTION("reopening starts at the Overview, not the last visited category") {
        Harness h;
        h.settings->open(mpvx::SettingsPage::Video);
        h.settings->close();
        h.ui->invoke_settings_opened(SettingsCategory::Overview);
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Overview);
        REQUIRE(h.crumbs() == std::vector<std::string>{"Settings"});
        REQUIRE(h.ui->get_settings_cards()->row_count() == 10);  // one card per section
    }
    SECTION("Ctrl+, opens Settings from the player and the picker") {
        Harness h;
        h.ui->set_view_mode(AppViewMode::Player);
        h.press_ctrl(",");
        REQUIRE(h.ui->get_settings_open());
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Overview);
    }
    SECTION("App Menu and Quick Settings entry points") {
        Harness h;
        h.ui->set_view_mode(AppViewMode::Player);
        h.ui->set_active_popover(ActivePopover::Settings);
        REQUIRE(h.click("Defaults in Settings"));
        REQUIRE(h.ui->get_settings_open());
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Playback);
        h.settings->close();
        h.ui->set_active_popover(ActivePopover::AppMenu);
        REQUIRE(h.click("Settings…"));
        REQUIRE(h.ui->get_settings_open());
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Overview);
    }
}

TEST_CASE("Breadcrumbs reflect location", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::Playback);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Playback"});
    REQUIRE(std::string(h.ui->get_settings_location_label()) == "Settings, Playback");
    // The last crumb is not clickable; ancestors are buttons.
    REQUIRE(h.find("Go to Settings").size() == 1);
    REQUIRE(h.find("Go to Playback").empty());

    h.ui->invoke_settings_breadcrumb_clicked(0);
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::Overview);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings"});
    REQUIRE(h.ui->get_settings_cards()->row_count() == 10);

    h.ui->invoke_settings_category_selected(SettingsCategory::Audio);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Audio"});

    // Backspace goes up one level (no text field focused).
    h.press(slint::platform::key_codes::Backspace);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings"});
    h.press(slint::platform::key_codes::Backspace);  // at Overview it does nothing
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings"});
    REQUIRE(h.ui->get_settings_open());

    h.ui->set_settings_search_query("vol");
    h.ui->invoke_settings_search_changed("vol");
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Search \"vol\""});
}

TEST_CASE("Esc order in Settings", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::General);
    h.ui->set_settings_search_query("seek");
    h.ui->invoke_settings_search_changed("seek");
    h.press(slint::platform::key_codes::Escape);
    REQUIRE(h.ui->get_settings_open());
    REQUIRE(std::string(h.ui->get_settings_search_query()).empty());
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "General"});
    h.press(slint::platform::key_codes::Escape);
    REQUIRE_FALSE(h.ui->get_settings_open());
}

TEST_CASE("Global shortcuts suppressed in Settings", "[ui][settings]") {
    Harness h;
    h.ui->set_view_mode(AppViewMode::Player);
    h.press(" ");
    REQUIRE(h.play_pause == 1);
    h.settings->open(mpvx::SettingsPage::General);
    h.press(" ");
    h.press("k");
    REQUIRE(h.play_pause == 1);
    h.press_ctrl(",");  // Global action: still resolves (re-opens the last category)
    REQUIRE(h.ui->get_settings_open());
}

TEST_CASE("Setting rows are generated from the field table", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::Playback);
    // + 5 Resume fields (watch-history spec §3.4); + background audio on Android (cfg::android_only)
    REQUIRE(h.ui->get_settings_rows()->row_count() == (mpvx::platform::caps::android ? 15 : 14));
    const auto seek = field("playback", "seek_step_s");
    auto r = h.row(seek);
    REQUIRE(r.has_value());
    REQUIRE(std::string(r->label) == "Seek step");
    REQUIRE(r->kind == SettingKind::Slider);
    REQUIRE_FALSE(r->modified);
    REQUIRE(std::string(r->value_text) == "5 s");

    h.ui->invoke_setting_number_changed(seek, 10.0f);
    REQUIRE(h.store->config().playback.seek_step_s == 10);
    REQUIRE(h.ui->get_seek_step() == Catch::Approx(10.0));  // applied immediately, no Save button
    r = h.row(seek);
    REQUIRE(r->modified);
    REQUIRE(std::string(r->value_text) == "10 s");
    REQUIRE(std::string(r->default_text) == "5 s");
    REQUIRE(h.find("Reset to default (5 s)").size() == 1);

    h.ui->invoke_setting_reset(seek);
    REQUIRE(h.store->config().playback.seek_step_s == 5);
    REQUIRE_FALSE(h.row(seek)->modified);

    const auto hwdec = field("video", "hwdec");
    h.settings->navigate(mpvx::SettingsPage::Video);
    REQUIRE(h.row(hwdec)->kind == SettingKind::Segmented);
    REQUIRE(h.row(hwdec)->choices->row_count() == 4);
    h.ui->invoke_setting_choice_changed(hwdec, 2);
    REQUIRE(h.store->config().video.hwdec == mpvx::HwdecMode::Vaapi);
    REQUIRE(std::string(h.ui->get_hwdec_mode()) == "vaapi");  // session followed the new default

    const auto visible = field("subtitles", "visible");
    h.settings->navigate(mpvx::SettingsPage::Subtitles);
    h.ui->invoke_setting_bool_changed(visible, false);
    REQUIRE_FALSE(h.store->config().subtitles.visible);
    REQUIRE(h.mpv_props.back() == std::pair<std::string, std::string>{"sub-visibility", "no"});
}

TEST_CASE("Language lists are validated on commit", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::Audio);
    const auto langs = field("audio", "languages");
    h.ui->invoke_setting_text_committed(langs, "jpn, xx1");
    REQUIRE(h.store->config().audio.languages.empty());  // previous value kept
    REQUIRE_FALSE(std::string(h.row(langs)->error).empty());
    h.ui->invoke_setting_text_committed(langs, "JPN, en");
    REQUIRE(h.store->config().audio.languages == std::vector<std::string>{"jpn", "en"});
    REQUIRE(std::string(h.row(langs)->error).empty());
    REQUIRE(std::string(h.row(langs)->value_text) == "jpn, en");
    REQUIRE(h.mpv_props.back() == std::pair<std::string, std::string>{"alang", "jpn,en"});
}

TEST_CASE("Quick Settings popover is session-only", "[ui][settings]") {
    Harness h;
    h.ui->set_view_mode(AppViewMode::Player);
    h.ui->set_active_popover(ActivePopover::Settings);
    REQUIRE(h.click("1.5x"));
    REQUIRE(h.ui->get_playback_speed() == Catch::Approx(1.5));
    REQUIRE(h.speeds == std::vector<float>{1.5f});  // applied to mpv
    REQUIRE(h.store->config().playback.speed == Catch::Approx(1.0));
    REQUIRE_FALSE(h.store->dirty());
    h.persistence->flush();
    REQUIRE(h.persistence->writes_issued() == 0);
    h.settings->open(mpvx::SettingsPage::Playback);
    REQUIRE(std::string(h.row(field("playback", "speed"))->value_text) == "1.00×");

    // A new default does not overwrite a session value the user changed.
    h.ui->invoke_setting_number_changed(field("playback", "speed"), 1.25f);
    REQUIRE(h.store->config().playback.speed == Catch::Approx(1.25));
    REQUIRE(h.ui->get_playback_speed() == Catch::Approx(1.5));

    SECTION("an untouched session follows the new default") {
        Harness fresh;
        fresh.settings->open(mpvx::SettingsPage::Playback);
        fresh.ui->invoke_setting_number_changed(field("playback", "speed"), 1.25f);
        REQUIRE(fresh.ui->get_playback_speed() == Catch::Approx(1.25));
        REQUIRE(fresh.speeds == std::vector<float>{1.25f});
    }
}

TEST_CASE("Search finds settings across categories", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::General);
    h.ui->set_settings_search_query("volume");
    h.ui->invoke_settings_search_changed("volume");
    std::vector<std::string> labels;
    auto rows = h.ui->get_settings_rows();
    for (std::size_t i = 0; i < rows->row_count(); ++i) labels.emplace_back(rows->row_data(i)->label);
    REQUIRE(labels == std::vector<std::string>{"Volume step", "Maximum volume", "Remember volume"});

    const auto id = rows->row_data(1)->id;
    h.ui->invoke_setting_reveal(id);
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::Playback);
    REQUIRE(std::string(h.ui->get_settings_search_query()).empty());
    REQUIRE(h.ui->get_settings_flash_id() == id);
    REQUIRE(h.ui->get_settings_flash_serial() == 1);
}

TEST_CASE("Destructive actions need an inline confirmation", "[ui][settings]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Library);
    REQUIRE(h.click("Clear history…"));
    REQUIRE(h.history_cleared == 0);
    REQUIRE(h.find("Cancel").size() == 1);
    REQUIRE(h.click("Clear"));
    REQUIRE(h.history_cleared == 1);
}

TEST_CASE("Reset all settings can be undone", "[ui][settings]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::About);
    (void)h.store->set(field("playback", "seek_step_s"), 20.0);
    h.ui->invoke_settings_command("reset-all-settings");
    REQUIRE(h.store->config().playback.seek_step_s == 5);
    REQUIRE(std::string(h.ui->get_toast_text()) == "Settings reset.");
    REQUIRE(std::string(h.ui->get_toast_action()) == "Undo");
    h.ui->invoke_toast_action_clicked();
    REQUIRE(h.store->config().playback.seek_step_s == 20);
    REQUIRE(h.ui->get_seek_step() == Catch::Approx(20.0));

    SECTION("another change discards the undo snapshot") {
        h.ui->invoke_settings_command("reset-all-settings");
        (void)h.store->set(field("playback", "volume_step"), 7.0);
        REQUIRE(std::string(h.ui->get_toast_text()).empty());
        h.ui->invoke_toast_action_clicked();
        REQUIRE(h.store->config().playback.seek_step_s == 5);
    }
}

TEST_CASE("Config problems: toast, banner and read-only mode", "[ui][settings]") {
    Harness h(mpvx::parse_config("schema = 99\n[playback]\nseek_step_s = 999\nbroken =\n"));
    REQUIRE(h.ui->get_config_problem_count() == 3);
    REQUIRE(std::string(h.ui->get_config_readonly_reason()).find("newer mpvx") != std::string::npos);
    h.settings->show_startup_problems();
    REQUIRE(std::string(h.ui->get_toast_text()) == "config.toml: 3 problems, defaults used.");
    REQUIRE(std::string(h.ui->get_toast_action()) == "Show");
    h.ui->invoke_toast_action_clicked();
    REQUIRE(h.ui->get_settings_open());
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::About);
    REQUIRE(h.ui->get_config_problems_expanded());
    REQUIRE(h.ui->get_config_problems()->row_count() == 3);
    REQUIRE(h.find("Changes apply to this session only: written by a newer mpvx (schema 99).").size() == 1);
}

// --- Pointer isolation (review fix) ---------------------------------------------------------------

TEST_CASE("Clicks on Settings do not reach the video", "[ui][settings]") {
    Harness h;
    h.ui->window().set_size(slint::LogicalSize({1280.f, 800.f}));
    h.ui->set_view_mode(AppViewMode::Player);
    h.ui->set_has_video(true);
    // Sanity: without Settings, the middle of the window is the video (click = play / pause).
    h.click_at(640.f, 400.f);
    REQUIRE(h.play_pause == 1);
    h.advance(1000);  // past the double-click interval
    h.settings->open(mpvx::SettingsPage::Playback);
    h.click_at(640.f, 400.f);   // over a row
    h.advance(1000);
    h.click_at(1200.f, 760.f);  // empty area of the Settings pane (where the controls bar was)
    REQUIRE(h.play_pause == 1);
    REQUIRE(h.ui->get_settings_open());
}

// --- Keybinds (spec §3.5, §4, §6.8, §11.3) --------------------------------------------------------

TEST_CASE("Unbound action shows SET chip", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds"});
    const auto stop = h.keybind_row(mpvx::Action::Stop);
    REQUIRE(stop.has_value());
    REQUIRE(stop->chords->row_count() == 0);
    REQUIRE(h.buttons("Set shortcut for Stop") == 1);
    REQUIRE(h.buttons("Set shortcut for Play / Pause") == 0);  // bound: keycaps, not SET
    for (std::string_view bad : {"null", "None", "—", "Unbound"}) REQUIRE(h.find(bad).empty());

    // Bound rows: one keycap per key, canonical modifier order, no "+" glyphs.
    const auto sidebar = h.keybind_row(mpvx::Action::ToggleSidebar);
    REQUIRE(Harness::cap_labels(*sidebar->chords->row_data(0)) == std::vector<std::string>{"Ctrl", "B"});
    REQUIRE(h.find("Control plus B").size() >= 1);
    // Group headers are rows too (flattened list for the scroll-spy).
    REQUIRE(h.keybind_labels().front() == "PLAYBACK");
}

TEST_CASE("Capture flow", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    REQUIRE(h.click_button("Set shortcut for Stop"));
    REQUIRE(h.capture().state == CaptureState::Listening);
    REQUIRE(h.capture().action == action_id(mpvx::Action::Stop));

    h.press_ctrl("j");
    REQUIRE(h.capture().state == CaptureState::Idle);
    REQUIRE(h.bound(mpvx::Action::Stop) == std::vector<std::string>{"Ctrl+J"});
    const auto stop = h.keybind_row(mpvx::Action::Stop);
    REQUIRE(Harness::chord_texts(*stop) == std::vector<std::string>{"Ctrl+J"});
    REQUIRE(Harness::cap_labels(*stop->chords->row_data(0)) == std::vector<std::string>{"Ctrl", "J"});
    REQUIRE(stop->modified);
    REQUIRE(h.persistence->writes_issued() == 0);  // debounced; the store is dirty
    REQUIRE(h.store->dirty());

    SECTION("Esc mid-capture restores SET and does not close Settings") {
        REQUIRE(h.click_button("Set shortcut for Clear A/B loop"));
        h.press(slint::platform::key_codes::Escape);
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::ClearAbLoop).empty());
        REQUIRE(h.buttons("Set shortcut for Clear A/B loop") == 1);
        REQUIRE(h.ui->get_settings_open());
    }
    SECTION("Tab is rejected with a hint; capture keeps listening") {
        REQUIRE(h.click_button("Set shortcut for Clear A/B loop"));
        h.press(slint::platform::key_codes::Tab);
        REQUIRE(h.capture().state == CaptureState::Rejected);
        REQUIRE(std::string(h.capture().message) == "Tab is reserved for keyboard navigation");
        h.press("o");
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::ClearAbLoop) == std::vector<std::string>{"O"});
    }
    SECTION("Ctrl+, mid-capture is captured, not executed") {
        REQUIRE(h.click_button("Set shortcut for Clear A/B loop"));
        h.press_ctrl(",");
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Keybinds);
        REQUIRE(h.capture().state == CaptureState::Conflict);  // Open settings owns it (Global)
        REQUIRE(std::string(h.capture().message).find("Open settings") != std::string::npos);
    }
    SECTION("modifiers alone only update the preview") {
        REQUIRE(h.click_button("Set shortcut for Clear A/B loop"));
        h.ui->window().dispatch_key_press_event(slint::SharedString(sv(slint::platform::key_codes::Control)));
        REQUIRE(h.capture().state == CaptureState::Listening);
        REQUIRE(Harness::cap_labels(h.capture().preview) == std::vector<std::string>{"Ctrl"});
        h.ui->window().dispatch_key_release_event(slint::SharedString(sv(slint::platform::key_codes::Control)));
    }
    SECTION("a second binding goes into slot 1") {
        h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::Stop), 1);
        h.press("x");
        REQUIRE(h.bound(mpvx::Action::Stop) == std::vector<std::string>{"Ctrl+J", "X"});
    }
}

TEST_CASE("Conflict strip", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    REQUIRE(h.click_button("Set shortcut for Stop"));
    h.press("m");
    REQUIRE(h.capture().state == CaptureState::Conflict);
    REQUIRE(std::string(h.capture().message) == "M is used by \"Toggle mute\" (Player).");
    h.advance(300);  // the conflict strip slides up
    REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});  // nothing changed yet

    SECTION("Replace moves the chord; the other row becomes SET everywhere") {
        REQUIRE(h.click_button("Replace"));
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::Stop) == std::vector<std::string>{"M"});
        REQUIRE(h.bound(mpvx::Action::ToggleMute).empty());
        REQUIRE(h.keybind_row(mpvx::Action::ToggleMute)->chords->row_count() == 0);
        REQUIRE(h.buttons("Set shortcut for Toggle mute") == 1);
        // App Menu list follows in the same frame.
        auto menu = h.ui->get_app_menu_shortcuts();
        bool found = false;
        for (std::size_t i = 0; i < menu->row_count(); ++i) {
            auto r = menu->row_data(i);
            if (r->action == action_id(mpvx::Action::ToggleMute)) {
                found = true;
                REQUIRE(r->chords->row_count() == 0);
            }
        }
        REQUIRE(found);
        REQUIRE(mpvx::keymap_valid(h.store->config().keybinds));
    }
    SECTION("Cancel restores both rows") {
        REQUIRE(h.click_button("Cancel"));
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::Stop).empty());
        REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});
    }
    SECTION("Esc cancels the conflict") {
        h.press(slint::platform::key_codes::Escape);
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});
    }
    SECTION("Replacing Ctrl+B clears the sidebar tooltip hint") {
        h.ui->invoke_keybind_capture_cancelled();
        h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::RefreshLibrary), 0);
        h.press_ctrl("b");
        REQUIRE(h.capture().state == CaptureState::Conflict);
        REQUIRE(std::string(h.capture().message) == "Ctrl B is used by \"Toggle sidebar\" (Library).");
        h.advance(300);
        REQUIRE(h.click_button("Replace"));
        REQUIRE(std::string(h.ui->get_shortcut_hints().toggle_sidebar).empty());
    }
    SECTION("the same chord in a non-overlapping context is allowed silently") {
        h.ui->invoke_keybind_capture_cancelled();
        h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::PauseAndMinimize), 1);
        h.press("m");  // Mini vs Player: never active together
        REQUIRE(h.capture().state == CaptureState::Idle);
        REQUIRE(h.bound(mpvx::Action::PauseAndMinimize) == std::vector<std::string>{"Ctrl+W", "M"});
    }
}

TEST_CASE("Shortcut hints follow rebinding", "[ui][settings][keybinds]") {
    Harness h;
    const auto hints = h.ui->get_shortcut_hints();
    REQUIRE(std::string(hints.toggle_sidebar) == "Ctrl+B");
    REQUIRE(std::string(hints.open_settings) == "Ctrl+,");
    REQUIRE(std::string(hints.back) == "Esc");
    REQUIRE(std::string(hints.fullscreen) == "F");
    h.ui->set_view_mode(AppViewMode::Picker);
    REQUIRE(h.find("Toggle Sidebar (Ctrl+B)").size() == 1);

    h.settings->open(mpvx::SettingsPage::Keybinds);
    h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::ToggleSidebar), 0);
    h.press_with({slint::platform::key_codes::Control, slint::platform::key_codes::Shift}, "S");
    REQUIRE(h.bound(mpvx::Action::ToggleSidebar) == std::vector<std::string>{"Ctrl+Shift+S"});
    REQUIRE(std::string(h.ui->get_shortcut_hints().toggle_sidebar) == "Ctrl+Shift+S");
    h.settings->close();
    REQUIRE(h.find("Toggle Sidebar (Ctrl+Shift+S)").size() == 1);
}

TEST_CASE("Keybind rows: remove, reset, reset all and undo", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    REQUIRE(h.click_button("Remove shortcut P"));
    REQUIRE(h.bound(mpvx::Action::PlayPause) == std::vector<std::string>{"Space"});
    const auto pp = h.keybind_row(mpvx::Action::PlayPause);
    REQUIRE(pp->modified);
    REQUIRE(std::string(pp->default_text) == "Space or P");
    REQUIRE(h.buttons("Reset Play / Pause to default (Space or P)") == 1);

    h.ui->invoke_keybind_reset(action_id(mpvx::Action::PlayPause));
    REQUIRE(h.bound(mpvx::Action::PlayPause) == std::vector<std::string>{"Space", "P"});
    REQUIRE_FALSE(h.keybind_row(mpvx::Action::PlayPause)->modified);

    // Removing the last chord turns the row into SET.
    h.ui->invoke_keybind_removed(action_id(mpvx::Action::ToggleMute), 0);
    REQUIRE(h.buttons("Set shortcut for Toggle mute") == 1);

    SECTION("Reset all can be undone") {
        h.ui->invoke_keybinds_reset_all();
        REQUIRE(h.store->config().keybinds == mpvx::Keymap::defaults());
        REQUIRE(std::string(h.ui->get_toast_text()) == "Keybinds reset.");
        REQUIRE(std::string(h.ui->get_toast_action()) == "Undo");
        h.ui->invoke_toast_action_clicked();
        REQUIRE(h.bound(mpvx::Action::ToggleMute).empty());
    }
    SECTION("another change discards the undo snapshot") {
        h.ui->invoke_keybinds_reset_all();
        h.ui->invoke_keybind_removed(action_id(mpvx::Action::CycleSubtitles), 0);
        REQUIRE(std::string(h.ui->get_toast_text()).empty());
        h.ui->invoke_toast_action_clicked();
        REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});
    }
    SECTION("resetting a row takes its default chord back from another action") {
        h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::Stop), 0);
        h.press("m");  // M is free now
        REQUIRE(h.bound(mpvx::Action::Stop) == std::vector<std::string>{"M"});
        h.ui->invoke_keybind_reset(action_id(mpvx::Action::ToggleMute));
        REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});
        REQUIRE(h.bound(mpvx::Action::Stop).empty());
        REQUIRE(mpvx::keymap_valid(h.store->config().keybinds));
    }
}

TEST_CASE("Keybind filtering by label, key name and pressed key", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    h.search("ctrl+b");
    REQUIRE(h.keybind_labels() == std::vector<std::string>{"LIBRARY", "Toggle sidebar"});
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds", "Search \"ctrl+b\""});
    h.search("space");
    // Key names match as substrings: "space" also finds Backspace.
    REQUIRE(h.keybind_labels() == std::vector<std::string>{"PLAYBACK", "Play / Pause", "Reset speed", "LIBRARY",
                                                           "Navigate up", "MINI PLAYER", "Play / Pause (mini)"});
    h.search("f11");
    REQUIRE(h.keybind_labels() == std::vector<std::string>{"WINDOW", "Toggle fullscreen"});
    h.search("mute");
    REQUIRE(h.keybind_labels() == std::vector<std::string>{"VOLUME", "Toggle mute"});
    h.search("zzz");
    REQUIRE(h.keybind_labels().empty());
    REQUIRE(h.ui->get_settings_rows()->row_count() == 0);  // no settings search on Keybinds

    // "Search by pressing a key": answers "what is Ctrl+W?".
    h.ui->set_settings_key_search_active(true);
    REQUIRE(h.ui->invoke_keybind_key_search_input(key_input(sv(slint::platform::key_codes::Control), true)));
    REQUIRE(h.ui->get_settings_key_search_active());  // modifiers alone: keep waiting
    REQUIRE(h.ui->invoke_keybind_key_search_input(key_input("w", true)));
    REQUIRE_FALSE(h.ui->get_settings_key_search_active());
    REQUIRE(std::string(h.ui->get_settings_search_query()) == "Ctrl+W");
    REQUIRE(h.keybind_labels() == std::vector<std::string>{"MINI PLAYER", "Pause and minimize"});

    // The Keybinds crumb clears the filter.
    h.ui->invoke_settings_breadcrumb_clicked(1);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds"});
    REQUIRE(std::string(h.ui->get_settings_search_query()).empty());
    REQUIRE(h.keybind_labels().size() == mpvx::kActionCount + 10);  // every action + 10 group headers (+ Playlists)
}

TEST_CASE("Scroll-spy breadcrumb", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    const int serial = h.ui->get_settings_scroll_serial();
    h.ui->invoke_settings_group_scrolled("Volume");
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds", "Volume"});
    h.ui->invoke_settings_group_scrolled("Tracks");
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds", "Tracks"});
    // Backspace goes up one level: Keybinds, scrolled to the top.
    h.press(slint::platform::key_codes::Backspace);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds"});
    REQUIRE(h.ui->get_settings_scroll_serial() > serial);
    h.press(slint::platform::key_codes::Backspace);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings"});
}

TEST_CASE("Esc order in Settings with capture", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    h.search("seek");
    h.ui->invoke_keybind_capture_started(action_id(mpvx::Action::SeekBackward), 0);
    REQUIRE(h.capture().state == CaptureState::Listening);
    h.press(slint::platform::key_codes::Escape);  // 1. cancel capture
    REQUIRE(h.capture().state == CaptureState::Idle);
    REQUIRE(std::string(h.ui->get_settings_search_query()) == "seek");
    REQUIRE(h.bound(mpvx::Action::SeekBackward) == std::vector<std::string>{"Left"});
    h.press(slint::platform::key_codes::Escape);  // 2. clear search
    REQUIRE(std::string(h.ui->get_settings_search_query()).empty());
    REQUIRE(h.ui->get_settings_open());
    h.press(slint::platform::key_codes::Escape);  // 3. close Settings
    REQUIRE_FALSE(h.ui->get_settings_open());
}

TEST_CASE("Toggle sidebar binding collapses the Settings rail", "[ui][settings][keybinds]") {
    Harness h;
    h.settings->open(mpvx::SettingsPage::General);
    REQUIRE_FALSE(h.ui->get_settings_rail_override());
    h.press_ctrl("b");
    REQUIRE(h.ui->get_settings_rail_override());
    REQUIRE(h.ui->get_settings_open());

    // After rebinding, Ctrl+B no longer toggles the rail; the new chord does.
    mpvx::Keymap km = h.store->config().keybinds;
    km[mpvx::Action::ToggleSidebar] = {*mpvx::parse_chord("Ctrl+Shift+S")};
    h.store->set_keymap(km);
    h.press_ctrl("b");
    REQUIRE(h.ui->get_settings_rail_override());
    h.press_with({slint::platform::key_codes::Control, slint::platform::key_codes::Shift}, "S");
    REQUIRE_FALSE(h.ui->get_settings_rail_override());
}

TEST_CASE("App Menu shortcut list is generated from the keymap", "[ui][settings][keybinds]") {
    Harness h;
    auto menu = h.ui->get_app_menu_shortcuts();
    REQUIRE(menu->row_count() == 9);
    REQUIRE(std::string(menu->row_data(0)->label) == "Play / Pause");
    REQUIRE(Harness::chord_texts(*menu->row_data(0)) == std::vector<std::string>{"Space", "P"});

    // An unbound featured action shows SET; clicking it opens Keybinds and starts capture.
    h.ui->invoke_keybind_removed(action_id(mpvx::Action::ToggleMute), 0);
    h.ui->set_view_mode(AppViewMode::Player);
    h.ui->set_active_popover(ActivePopover::AppMenu);
    REQUIRE(h.click_button("Set shortcut for Toggle mute"));
    h.advance(50);  // deferred changed active-popover must not steal focus or cancel capture
    REQUIRE(h.ui->get_active_popover() == ActivePopover::None);
    REQUIRE(h.ui->get_settings_open());
    REQUIRE(h.ui->get_settings_category() == SettingsCategory::Keybinds);
    REQUIRE(h.capture().state == CaptureState::Listening);
    REQUIRE(h.capture().action == action_id(mpvx::Action::ToggleMute));
    REQUIRE(h.ui->get_keybind_scroll_row() == h.settings->keybinds().row_index(mpvx::Action::ToggleMute));
    h.press("m");
    REQUIRE(h.bound(mpvx::Action::ToggleMute) == std::vector<std::string>{"M"});

    SECTION("Re-opening Settings during its close transition restores Settings key focus") {
        h.settings->close();
        h.advance(32);  // still mounted mid-close
        h.settings->open(mpvx::SettingsPage::General);
        h.advance(50);
        h.press(slint::platform::key_codes::Escape);
        REQUIRE_FALSE(h.ui->get_settings_open());
    }

    SECTION("All keybinds… opens the Keybinds page") {
        h.settings->close();
        h.ui->set_active_popover(ActivePopover::AppMenu);
        REQUIRE(h.click_button("All keybinds"));
        REQUIRE(h.ui->get_settings_category() == SettingsCategory::Keybinds);
    }
}

TEST_CASE("Capture takes focus from the settings search field", "[ui][settings][keybinds]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::Keybinds);
    h.advance(50);  // the Settings view is instantiated lazily; its init focuses the page
    h.press("/");   // fixed key: focus the settings search
    REQUIRE(h.ui->get_settings_search_focused());
    // The field has focus: Backspace edits it instead of going up a breadcrumb level.
    h.press(slint::platform::key_codes::Backspace);
    REQUIRE(h.crumbs() == std::vector<std::string>{"Settings", "Keybinds"});
    REQUIRE(h.click_button("Set shortcut for Stop"));
    h.advance(50);
    REQUIRE_FALSE(h.ui->get_settings_search_focused());  // capture took the focus
    h.press("o");  // now captured, not typed (Q is Show Up Next by default)
    REQUIRE(h.bound(mpvx::Action::Stop) == std::vector<std::string>{"O"});
    REQUIRE(std::string(h.ui->get_settings_search_query()).empty());
}

TEST_CASE("Closing Settings keeps the layer mounted for its inverse transition", "[ui][settings]") {
    // glass spec §19.4: the layer must survive the close (content clears, then the layer fades
    // after motion-fast) and be destroyed only afterwards. The same instance must survive: a
    // re-created layer would start at opacity 0 and show no transition at all.
    Harness h;
    auto layer = [&h]() { return h.find_role("Settings", slint::language::AccessibleRole::Groupbox); };
    h.ui->invoke_settings_opened(SettingsCategory::General);
    h.advance(500);  // open sequence done
    const auto open_layer = layer();
    REQUIRE(open_layer.size() == 1);
    const slint::testing::ElementHandle handle = open_layer[0];

    // Close the way the user does (Esc inside Settings), then walk the element tree at once,
    // as the next rendered frame would, before any timer or `changed` handler has run.
    h.press(slint::platform::key_codes::Escape);
    REQUIRE_FALSE(h.ui->get_settings_open());
    REQUIRE(layer().size() == 1);
    REQUIRE(handle.is_valid());
    for (int ms = 16; ms <= 320; ms += 16) {
        h.advance(16);
        INFO("ms after close: " << ms);
        REQUIRE(handle.is_valid());  // same instance, still mid-transition
    }
    h.advance(200);  // past motion-fast + motion-view + 40ms
    REQUIRE_FALSE(handle.is_valid());
    REQUIRE(layer().empty());

    SECTION("reopening mid-close keeps the same layer") {
        Harness r;
        r.ui->invoke_settings_opened(SettingsCategory::General);
        r.advance(500);
        const slint::testing::ElementHandle first =
            r.find_role("Settings", slint::language::AccessibleRole::Groupbox).at(0);
        r.settings->close();
        r.advance(100);
        r.ui->invoke_settings_opened(SettingsCategory::General);
        r.advance(600);  // longer than the unmount timer: it must have been stopped
        REQUIRE(first.is_valid());
        REQUIRE(r.ui->get_settings_open());
    }
}

// --- Popover motion (glass spec §19.5) -------------------------------------------------------

TEST_CASE("Popovers stay mounted for their pop-out", "[ui][popover]") {
    Harness h;
    h.ui->set_view_mode(AppViewMode::Player);
    auto header = [&h](std::string_view text) { return h.find(text); };
    // One frame: `changed` handlers run (mock time jumps at once, so a timer started inside a
    // long advance() would only start counting at its end).
    auto frame = [&h]() { h.advance(16); };

    h.ui->set_active_popover(ActivePopover::Subtitles);
    h.advance(300);
    const auto open = header("SUBTITLES");
    REQUIRE(open.size() == 1);
    const slint::testing::ElementHandle subs = open[0];

    SECTION("closing plays the exit, then unmounts") {
        h.ui->set_active_popover(ActivePopover::None);
        // Walk the tree at once, as the next frame would, before `changed` handlers run.
        REQUIRE(header("SUBTITLES").size() == 1);
        REQUIRE(subs.is_valid());
        frame();
        h.advance(80);
        REQUIRE(header("SUBTITLES").size() == 1);  // mid-exit (motion-fast = 120ms)
        REQUIRE(subs.is_valid());
        h.advance(200);
        REQUIRE(header("SUBTITLES").empty());
        REQUIRE_FALSE(subs.is_valid());
    }
    SECTION("switching exits the old popover while the new one enters") {
        h.ui->set_active_popover(ActivePopover::Audio);
        REQUIRE(header("AUDIO").size() == 1);
        REQUIRE(subs.is_valid());
        frame();
        h.advance(300);
        REQUIRE(header("SUBTITLES").empty());  // the frame after the exit drops it
        REQUIRE_FALSE(subs.is_valid());
        const auto audio = header("AUDIO");
        REQUIRE(audio.size() == 1);
        // The new popover is now the held one: it gets its own exit.
        h.ui->set_active_popover(ActivePopover::None);
        REQUIRE(audio[0].is_valid());
        frame();
        h.advance(300);
        REQUIRE(header("AUDIO").empty());
        REQUIRE_FALSE(audio[0].is_valid());
    }
    SECTION("reopening mid-exit reverses the same surface") {
        h.ui->set_active_popover(ActivePopover::None);
        frame();
        h.advance(60);
        h.ui->set_active_popover(ActivePopover::Subtitles);
        frame();
        h.advance(400);  // past the exit timer: it must have been stopped
        REQUIRE(header("SUBTITLES").size() == 1);
        REQUIRE(subs.is_valid());
    }
}

TEST_CASE("Menu popups pop out before the PopupWindow closes", "[ui][popover][settings]") {
    // The breadcrumb overflow menu is a MenuSheet popup, like the Settings dropdown: it must
    // play its exit and only then close the PopupWindow.
    Harness h;
    h.settings->open(mpvx::SettingsPage::Video);
    h.advance(500);
    // A trail far wider than the bar collapses its middle crumbs into "…".
    const std::vector<slint::SharedString> trail = {
        "Settings", "A very long intermediate section name", "Another long intermediate section",
        "Yet another long intermediate level", "Current page"};
    h.ui->set_settings_breadcrumbs(std::make_shared<slint::VectorModel<slint::SharedString>>(trail));
    h.advance(16);
    REQUIRE(h.click_button("Go to …"));  // popup.show()
    h.advance(300);
    const auto shown = h.find("Another long intermediate section");
    REQUIRE(shown.size() == 1);
    const slint::testing::ElementHandle item = shown[0];

    SECTION("Esc dismisses the menu with its exit, and leaves Settings open") {
        h.press(slint::platform::key_codes::Escape);
        h.advance(16);
        REQUIRE(h.ui->get_settings_open());
        h.advance(80);
        REQUIRE(h.find("Another long intermediate section").size() == 1);  // mid-exit
        REQUIRE(item.is_valid());
        h.advance(200);
        REQUIRE(h.find("Another long intermediate section").empty());      // popup closed
        REQUIRE_FALSE(item.is_valid());
    }
    SECTION("a click outside the card dismisses it the same way") {
        // Bottom-right of the UI, far from the card (which hangs under the top-left crumbs).
        const auto& theme = h.ui->global<Theme>();
        h.click_at(theme.get_window_width() - 20.f, theme.get_window_height() - 20.f);
        h.advance(16);
        h.advance(80);
        REQUIRE(h.find("Another long intermediate section").size() == 1);
        h.advance(200);
        REQUIRE(h.find("Another long intermediate section").empty());
    }
}

TEST_CASE("Library folders row: add, remove and nesting", "[ui][settings][roots]") {
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto base = std::filesystem::temp_directory_path() / std::format("mpvx_roots_ui_{}", unique);
    std::filesystem::create_directories(base / "Films" / "Noir");
    std::filesystem::create_directories(base / "Shows");
    std::string next_pick;
    std::vector<std::vector<std::string>> applied;
    Harness h(mpvx::parse_config(""), [&](mpvx::app::SettingsRuntime& rt) {
        rt.pick_folder = [&](std::function<void(mpvx::DialogResult)> done) {
            done({mpvx::DialogStatus::Selected, next_pick});
        };
        rt.set_library_roots = [&](const std::vector<std::string>& r) { applied.push_back(r); };
    });
    h.tall();
    h.settings->open(mpvx::SettingsPage::Library);
    const mpvx::FieldId id = field("library", "roots");
    auto items = [&] {
        std::vector<std::string> out;
        auto r = h.row(id);
        REQUIRE(r);
        for (std::size_t i = 0; i < r->items->row_count(); ++i) out.emplace_back(r->items->row_data(i)->name);
        return out;
    };
    REQUIRE(h.row(id)->kind == SettingKind::RootList);
    // Empty: the implicit default is listed, marked as such.
    REQUIRE(items() == std::vector<std::string>{"Videos"});
    REQUIRE(std::string(h.row(id)->items->row_data(0)->detail).ends_with("(default)"));
    REQUIRE(std::string(h.row(id)->secondary_text).empty());  // no Drive picker in this build

    next_pick = (base / "Films").string();
    REQUIRE(h.click_button("Add folder…"));
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{(base / "Films").string()});
    REQUIRE(applied.size() == 1);
    next_pick = (base / "Shows").string();
    h.ui->invoke_setting_action(id);
    REQUIRE(items() == std::vector<std::string>{"Films", "Shows"});

    // A folder inside an existing root is refused with the parent's name.
    next_pick = (base / "Films" / "Noir").string();
    h.ui->invoke_setting_action(id);
    REQUIRE(std::string(h.row(id)->error) == "Already included in Films");
    REQUIRE(h.store->config().library.roots.size() == 2);

    REQUIRE(h.click("Remove Films"));
    REQUIRE(h.store->config().library.roots == std::vector<std::string>{(base / "Shows").string()});
    REQUIRE(std::string(h.row(id)->error).empty());
    h.ui->invoke_setting_item_action(id, "remove", 0);
    REQUIRE(h.store->config().library.roots.empty());
    REQUIRE(items() == std::vector<std::string>{"Videos"});
    h.ui->invoke_setting_item_action(id, "remove", 0);  // the default row cannot be removed
    REQUIRE(h.store->config().library.roots.empty());

    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}

TEST_CASE("General ThemePicker previews switch dark and light themes live", "[ui][settings][themes]") {
    Harness h;
    h.tall();
    h.settings->open(mpvx::SettingsPage::General);
    h.advance(300);

    // Clicking a dark theme preview card updates config and Theme live.
    REQUIRE(h.click_button("Nord dark theme"));
    REQUIRE(h.store->config().interface.dark_theme == mpvx::DarkTheme::Nord);
    REQUIRE(h.ui->global<Theme>().get_dark_theme() == static_cast<int>(mpvx::DarkTheme::Nord));

    // Clicking a light theme preview card updates config and Theme live.
    REQUIRE(h.click_button("Solarized Light light theme"));
    REQUIRE(h.store->config().interface.light_theme == mpvx::LightTheme::SolarizedLight);
    REQUIRE(h.ui->global<Theme>().get_light_theme() == static_cast<int>(mpvx::LightTheme::SolarizedLight));

    // Reset button restores the default dark theme.
    REQUIRE(h.click_button("Reset Dark theme to Obsidian"));
    REQUIRE(h.store->config().interface.dark_theme == mpvx::DarkTheme::Obsidian);
    REQUIRE(h.ui->global<Theme>().get_dark_theme() == 0);

    // Search still finds both theme settings by name.
    h.settings->set_search("theme");
    REQUIRE(h.row(field("interface", "dark_theme")).has_value());
    REQUIRE(h.row(field("interface", "light_theme")).has_value());
}

TEST_CASE("Settings Playback Resume and Library Watch history controls propagate live and prune missing",
          "[ui][settings][watch_history][G5][H5]") {
    std::vector<mpvx::WatchHistoryConfig> pushed;
    int prune_calls = 0;
    Harness h(mpvx::parse_config(""), [&](mpvx::app::SettingsRuntime& rt) {
        rt.set_watch_history_config = [&](const mpvx::WatchHistoryConfig& c) { pushed.push_back(c); };
        rt.prune_missing_watch_history = [&](std::function<void(std::size_t)> done) {
            ++prune_calls;
            if (done) done(3);
        };
    });
    h.tall();

    // Playback -> Resume group fields exist and propagate live
    h.settings->open(mpvx::SettingsPage::Playback);
    h.advance(300);
    const auto rewind_id = field("playback", "resume_rewind_s");
    const auto start_cap_id = field("playback", "resume_start_cap_s");
    REQUIRE(h.row(rewind_id).has_value());
    REQUIRE(h.row(start_cap_id).has_value());

    h.ui->invoke_setting_number_changed(rewind_id, 5.0f);
    REQUIRE(h.store->config().playback.resume_rewind_s == 5);
    REQUIRE_FALSE(pushed.empty());

    h.ui->invoke_setting_number_changed(start_cap_id, 90.0f);
    REQUIRE(h.store->config().playback.resume_start_cap_s == 90);
    REQUIRE(pushed.back().policy.start_max_sec == Catch::Approx(90.0));

    // Library -> Watch history controls + Prune missing history action & toast
    h.settings->open(mpvx::SettingsPage::Library);
    h.advance(300);
    const auto track_id = field("library", "record_watch_history");
    const auto prune_id = field("library", "prune_missing_watch_history");
    REQUIRE(h.row(track_id).has_value());
    REQUIRE(h.row(prune_id).has_value());

    h.ui->invoke_setting_bool_changed(track_id, false);
    REQUIRE_FALSE(h.store->config().library.record_watch_history);
    REQUIRE_FALSE(pushed.back().record_watch_history);

    h.ui->invoke_setting_action(prune_id);
    REQUIRE(prune_calls == 1);
    REQUIRE(std::string(h.ui->get_toast_text()) == "Removed 3 missing entries from watch history.");
}
