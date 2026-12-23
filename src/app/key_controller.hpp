#pragma once

// C++ side of the global key dispatcher (docs/configuration-ui-spec.md §8.7): replaces the
// former `key-scope` if-chain in app-window.slint. Compiled into the app and the test target.

#include "app-window.h"
#include "app/keybinds_controller.hpp"
#include "mpvx/keymap.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace mpvx::app {

class KeyController : public std::enable_shared_from_this<KeyController> {
public:
    struct Hooks {
        std::function<double()> default_speed;  // ResetSpeed target (saved playback.speed)
        std::function<void()> open_settings;    // OpenSettings
        std::function<bool()> back_in_settings; // Back while Settings is open
        std::function<void()> toggle_autoplay;  // ToggleAutoplay (playlists spec §3.4)
        std::function<bool()> dismiss_end_hud;  // Back layer: true if the End HUD was up (§4.3)
        std::function<void(bool quick)> add_to_playlist;  // P / Shift+P (playlists spec §5.5)
        std::function<void(bool mini)> toggle_queue;      // Q: the Up Next popover (§3.9)
        std::function<void(const CommandKey&)> run_command;  // of a plugin
    };

    // Creates the controller and installs MainWindow's key-input handler.
    static std::shared_ptr<KeyController> install(const slint::ComponentHandle<MainWindow>& ui, const Keymap& keymap,
                                                  Hooks hooks = {});

    void set_keymap(const Keymap& keymap) { dispatcher_.rebuild(keymap); }
    // Consulted after the keymap (docs/plugin-system-spec.md §10.4).
    void set_commands(std::vector<CommandKey> commands) { commands_ = std::move(commands); }

    // Normalize -> resolve in the active contexts -> execute. True if the key was used.
    bool handle(const KeyInput& input, const KeyContext& ctx);
    // Runs an action. False if it did not apply (e.g. Back with nothing to go back from).
    bool execute(Action action, const KeyContext& ctx);

private:
    KeyController(slint::ComponentWeakHandle<MainWindow> ui, Hooks hooks)
        : ui_(std::move(ui))
        , hooks_(std::move(hooks)) {}

    slint::ComponentWeakHandle<MainWindow> ui_;
    Hooks hooks_;
    KeyDispatcher dispatcher_;
    std::vector<CommandKey> commands_;
};

} // namespace mpvx::app
