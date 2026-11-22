#pragma once

// C++ side of Settings › Keybinds (docs/configuration-ui-spec.md §3.5, §4.5, §6.8). GUI thread
// only. Owned by SettingsController, which wires the MainWindow callbacks and delegates here.
//
// Builds the flattened keybind list (group headers are rows too), runs the capture state
// machine (listen → commit / reject / conflict), and keeps every surface that shows a shortcut
// in step with the keymap: the Keybinds rows, the App Menu list and the tooltip hints.

#include "app-window.h"
#include "mpvx/config.hpp"
#include "mpvx/keymap.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::app {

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

    // --- Capture (§4.5) ---
    void start_capture(Action a, int slot);
    // True if the key was consumed (always, while capturing).
    bool capture_input(const KeyInput& in);
    void cancel_capture();
    void resolve_conflict(bool replace);
    [[nodiscard]] bool capturing() const noexcept { return capture_.has_value(); }

    void remove(Action a, int slot);
    void reset(Action a);

private:
    struct Capture {
        Action action;
        int slot;
        CaptureState state{CaptureState::Listening};
        Mods held{Mods::None};             // modifiers shown in the preview
        std::optional<KeyChord> pending;   // Conflict: the chord waiting for Replace / Cancel
        std::optional<Action> conflict_with;
        std::string message;
    };

    void rebuild_rows();
    void refresh_surfaces();
    void publish_capture();
    void reject(std::string message);
    void commit(KeyChord chord, std::optional<Action> take_from);
    [[nodiscard]] bool matches(const ActionMeta& m, const Keymap& km) const;
    [[nodiscard]] KeybindRow make_row(const ActionMeta& m, const Keymap& km) const;

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<ConfigStore> store_;

    std::shared_ptr<slint::VectorModel<KeybindRow>> rows_;
    std::shared_ptr<slint::VectorModel<KeybindRow>> app_menu_;
    std::vector<int> row_actions_;  // action per row, -1 for headers
    Keymap shown_;                  // keymap the rows were built from

    std::string text_filter_;       // lowercase
    std::optional<KeyChord> key_filter_;

    std::optional<Capture> capture_;
    slint::Timer reject_timer_;
};

} // namespace mpvx::app
