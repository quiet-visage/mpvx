#pragma once

// C++ side of Settings › Keybinds (docs/configuration-ui-spec.md §3.5, §4.5, §6.8). GUI thread
// only. Owned by SettingsController, which wires the MainWindow callbacks and delegates here.
//
// Builds the flattened keybind list (group headers are rows too), runs the capture state
// machine (listen → commit / reject / conflict), and keeps every surface that shows a shortcut
// in step with the keymap: the Keybinds rows, the App Menu list and the tooltip hints.
//
// Commands of plugins (docs/plugin-system-spec.md §10.4) follow the built-in actions. A row's
// number is the Action, or kActionCount + the index of the command.

#include "app-window.h"
#include "mpvx/config.hpp"
#include "mpvx/keymap.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::app {

// A plugin's command that can have a shortcut.
struct CommandKey {
    std::string plugin_id, plugin, command, label;
    Ctx ctx{Ctx::Global};
    bool on_video{false};  // it is about the video that is playing
    Bindings defaults;     // from the plugin
    Bindings chords;       // in use; filled in by KeybindsController

    [[nodiscard]] std::string key() const { return "plugin-" + plugin_id + "_" + command; }  // in [keybinds]
    friend bool operator==(const CommandKey&, const CommandKey&) = default;
};

class KeybindsController {
public:
    KeybindsController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store);

    // Sets the models on the window and publishes the initial surfaces.
    void install(MainWindow& ui);

    // --- Rows & filtering (§3.5.5) ---
    // Text filter: matches the action label or a key name ("ctrl+b", "space", "f11").
    void set_text_filter(std::string_view query);
    // Key filter: only the action(s) bound to exactly this chord.
    void set_key_filter(KeyChord chord);
    // Index of the action's row in the current list, or -1 if filtered out.
    [[nodiscard]] int row_index(Action a) const;

    // Rows, App Menu list and tooltip hints follow the store's keymap (any cause).
    void on_keymap_changed();

    // The commands of the installed plugins, in the order of the plugins.
    void set_commands(std::vector<CommandKey> commands);
    std::function<void(const std::vector<CommandKey>&)> on_commands_changed;  // their chords too
    [[nodiscard]] int row_count() const { return static_cast<int>(kActionCount + commands_.size()); }
    // What the user has set for commands, and putting it back.
    [[nodiscard]] std::map<std::string, Bindings> custom_commands() const;
    void set_custom_commands(const std::map<std::string, Bindings>& custom);

    // --- Capture (§4.5) --- `row`: below row_count()
    void start_capture(int row, int slot);
    // True if the key was consumed (always, while capturing).
    bool capture_input(const KeyInput& in);
    void cancel_capture();
    void resolve_conflict(bool replace);

    void remove(int row, int slot);
    void reset(int row);

private:
    struct Capture {
        int row;
        int slot;
        CaptureState state{CaptureState::Listening};
        Mods held{Mods::None};             // modifiers shown in the preview
        std::optional<KeyChord> pending;   // Conflict: the chord waiting for Replace / Cancel
        std::optional<int> conflict_with;
        std::string message;
    };

    void rebuild_rows();
    void refresh_surfaces();
    void publish_capture();
    void reject(std::string message);
    void commit(KeyChord chord, std::optional<int> take_from);
    [[nodiscard]] KeybindRow make_row(int row) const;
    [[nodiscard]] const CommandKey* command(int row) const;  // nullptr: an Action
    [[nodiscard]] const Bindings& bindings(int row) const;
    [[nodiscard]] Bindings defaults(int row) const;
    [[nodiscard]] Ctx context(int row) const;
    [[nodiscard]] bool matches(int row) const;
    // Another row that has `chord` where `row` works too.
    [[nodiscard]] std::optional<int> conflict(KeyChord chord, int row) const;
    void store(const std::map<int, Bindings>& changes);
    void resolve_commands();

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<ConfigStore> store_;

    std::shared_ptr<slint::VectorModel<KeybindRow>> rows_;
    std::shared_ptr<slint::VectorModel<KeybindRow>> app_menu_;
    std::vector<int> row_actions_;  // action per row, -1 for headers
    Keymap shown_;                  // keymap the rows were built from
    std::vector<CommandKey> commands_;

    std::string text_filter_;       // lowercase
    std::optional<KeyChord> key_filter_;

    std::optional<Capture> capture_;
    slint::Timer reject_timer_;
};

} // namespace mpvx::app
