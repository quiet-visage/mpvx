#pragma once

// C++ side of the Settings view (docs/configuration-ui-spec.md §3, §5, §9.3). GUI thread only.
// Builds the Settings models from the reflected field table, routes every edit through
// ConfigStore, and applies changes to the running app. Compiled into the app and the tests.

#include "app-window.h"
#include "app/config_bridge.hpp"
#include "app/keybinds_controller.hpp"
#include "mpvx/config.hpp"
#include "mpvx/file_dialog.hpp"

#include <cstdint>
#include <filesystem>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace mpvx::app {

// A library folder that isn't a local one.
struct RootDescription {
    std::string name, detail;
    bool usable{false};
};

// Side effects that need the player, library or renderer. main.cpp provides them; tests
// substitute fakes. Every member is optional.
struct SettingsRuntime {
    std::function<void(std::string_view name, std::string value)> set_mpv_property;
    std::function<void(LoopModeSetting)> set_loop_mode;
    std::function<void(const std::vector<std::string>&)> set_library_roots;
    std::function<std::filesystem::path()> default_library_root;  // XDG Videos
    // RootList "Add Google Drive folder…" (docs/google-drive-spec.md §6.7). Unset hides the button.
    // Calls back on the GUI thread with the chosen gdrive:// root URI ("" when cancelled).
    std::function<void(std::function<void(std::string)>)> pick_drive_folder;
    std::function<bool()> drive_folder_available;  // an account can read Drive (button shown)
    // Display name and detail line for a gdrive:// root ("My Drive", "me@example.com").
    std::function<std::pair<std::string, std::string>(std::string_view uri)> describe_drive_root;
    // Settings › Cloud changed (docs/google-drive-spec.md §8.1).
    std::function<void(const CloudConfig&)> set_cloud_config;
    // Overview card line for Cloud ("2 accounts · 1 transfer"); unset = generic summary.
    std::function<std::string()> cloud_summary;
    // The name and state of a plugin's folder; nullopt = no plugin is known for it.
    std::function<std::optional<RootDescription>(std::string_view uri)> describe_plugin_root;
    // Overview card line for Plugins ("2 plugins"); unset = built without plugins, no card.
    std::function<std::string()> plugins_summary;
    std::function<void()> plugins_opened;  // the page is shown
    std::function<void()> browser_changed;  // what browser_sign_in() gives
    // The whole config was replaced (Undo, Reload), so what isn't a field may have changed too.
    std::function<void()> config_replaced;
    std::function<void(bool)> set_thumbnails_enabled;
    std::function<void(const WatchHistoryConfig&)> set_watch_history_config;
    std::function<void(std::function<void(std::size_t)>)> prune_missing_watch_history;
    std::function<void()> clear_watch_history;
    std::function<void()> clear_thumbnail_cache;
    // Calls back on the GUI thread.
    std::function<void(std::function<void(uint64_t)>)> query_thumbnail_cache_size;
    // Calls back on the GUI thread with the picker's outcome (Selected, Cancelled, Unavailable).
    std::function<void(std::function<void(DialogResult)>)> pick_folder;
    // Opens the config file in the desktop's editor, creating it from `content` if missing.
    // Must not block the GUI thread.
    std::function<void(const std::filesystem::path&, std::string content)> open_config_file;
    std::function<void(bool)> set_video_handoff_paused;  // Settings covers the video (§9.4)
    // About → "Retry GPU renderer" (docs/glass-visual-language-ui-spec.md §3.2).
    std::function<void()> retry_gpu_renderer;
    // playback.autoplay changed from anywhere (Settings page, player switches, key): the End HUD
    // reacts mid-countdown (docs/playlists-queue-spec.md §3.4).
    std::function<void(bool)> autoplay_changed;
    // playback.background_audio changed (Android, docs/android-port-spec.md §5.4).
    std::function<void(bool)> background_audio_changed;
    // Why no folder picker could be shown (AppPorts::no_picker_hint); empty: a generic notice.
    std::string no_picker_hint;
};

class SettingsController : public std::enable_shared_from_this<SettingsController> {
public:
    static std::shared_ptr<SettingsController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                       std::shared_ptr<ConfigStore> store,
                                                       std::shared_ptr<ConfigPersistence> persistence,
                                                       SettingsRuntime runtime);

    // Opens Settings at `page`. The generic entry points (App Menu, Ctrl+,) open the Overview,
    // the root page whose category cards lead to each section.
    void open(SettingsPage page);
    void close();
    [[nodiscard]] SettingsPage page() const noexcept { return page_; }

    void navigate(SettingsPage page);
    void set_search(std::string query);

    // Startup toast when config.toml had problems (§3.6).
    void show_startup_problems();
    // Plain informational toast on the shared app toast (no action button).
    void show_notice(std::string text);
    // Toast with an action button that runs `on_action` (playlists' Undo, docs/playlists-queue-spec.md
    // §5.3). A newer toast replaces it and drops the action. `duration` 0 keeps the default 6 s.
    void show_action_toast(std::string text, std::string action, std::function<void()> on_action,
                           std::chrono::milliseconds duration = std::chrono::milliseconds(0));

    // Called by the store after any field changed (also for undo and reload).
    void on_field_changed(FieldId id);
    // Called (via ConfigStore::on_keymap_changed) after the keymap changed, for any reason.
    void on_keymap_changed();
    void refresh_all();
    void library_roots_described();  // a folder's name or state has changed

    // App Menu SET chip (§3.1): open Settings › Keybinds at the action and start capture.
    void open_for_capture(Action action);
    [[nodiscard]] KeybindsController& keybinds() noexcept { return *keybinds_; }

private:
    enum class ToastKind : uint8_t { None, Problems, UndoSettings, UndoKeybinds, Custom };

    SettingsController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store,
                       std::shared_ptr<ConfigPersistence> persistence, SettingsRuntime runtime);
    void wire(MainWindow& ui);

    void apply(FieldId id, const Config& prev, const Config& cur, MainWindow& ui);
    [[nodiscard]] SettingRow make_row(FieldId id) const;
    void rebuild_rows();
    void rebuild_breadcrumbs();
    void rebuild_cards();
    void rebuild_problems();
    void update_row(FieldId id);
    void flash(FieldId id);
    void show_toast(std::string text, std::string action, ToastKind kind);
    void dismiss_toast(ToastKind kind);

    void on_text_committed(FieldId id, std::string_view text);
    void on_action(FieldId id);
    void on_item_action(FieldId id, std::string_view verb, int index);
    void add_root(FieldId id, std::string uri);
    void on_command(std::string_view command);
    void on_toast_action();
    void reset_all_settings();
    void reset_all_keybinds();
    void discard_undo();
    void clear_search_ui();

    [[nodiscard]] std::string folder_display(const std::filesystem::path& p, bool mark_default = true) const;
    [[nodiscard]] RootItem root_item(const std::string& uri) const;

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<ConfigStore> store_;
    std::shared_ptr<ConfigPersistence> persistence_;
    SettingsRuntime rt_;

    std::shared_ptr<slint::VectorModel<SettingRow>> rows_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> crumbs_;
    std::shared_ptr<slint::VectorModel<CategoryCard>> cards_;
    std::shared_ptr<slint::VectorModel<::ConfigProblem>> problems_;
    std::unique_ptr<KeybindsController> keybinds_;

    SettingsPage page_{SettingsPage::Overview};
    std::string search_;
    std::string group_;  // Keybinds scroll-spy group ("" at the top)
    int scroll_serial_{0};
    int scroll_row_serial_{0};
    Config applied_;                                    // config as last applied to the app
    std::unordered_map<FieldId, std::string> errors_;  // inline validation messages
    std::map<std::string, Bindings> undo_commands_;  // shortcuts of plugins
    std::optional<Config> undo_;
    bool applying_undo_{false};
    ToastKind toast_{ToastKind::None};
    std::function<void()> toast_custom_action_;  // ToastKind::Custom
    int toast_serial_{0};
    int flash_serial_{0};
    std::string cache_size_text_;
};

} // namespace mpvx::app
