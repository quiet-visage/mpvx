#pragma once

// Glue between the saved configuration and the running app (docs/configuration-ui-spec.md
// §3.7, §9.2, §9.3). Compiled into both the app and the test target, because it uses the
// Slint-generated MainWindow, which each target generates for itself.

#include "app-window.h"
#include "mpvx/config.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace mpvx::app {

[[nodiscard]] PlayerOptions player_options(const Config& cfg, const State& state);
[[nodiscard]] WatchHistoryConfig watch_history_config(const Config& cfg) noexcept;

// Preferences the UI reads directly (HUD delay, seek/volume steps, volume limit).
void apply_preferences(MainWindow& ui, const Config& cfg);

// Session values of the Quick Settings popover start from the saved defaults (§3.7).
void apply_session_defaults(MainWindow& ui, const Config& cfg);

// Remembered UI state: sidebar, mini corner, window size.
void apply_state(MainWindow& ui, const Config& cfg, const State& state);

// Snapshot of the remembered UI state at exit.
[[nodiscard]] State capture_state(MainWindow& ui, const Player& player, State previous);

[[nodiscard]] std::string join_languages(const std::vector<std::string>& codes);

// Debounced persistence: every change restarts a 400 ms timer; when it fires the config is
// serialized on the GUI thread and written on T3 (§9.3). A file that had problems on load is
// kept once as config.toml.bak before it is first overwritten.
class ConfigPersistence {
public:
    static constexpr std::chrono::milliseconds kDebounce{400};

    ConfigPersistence(std::shared_ptr<ConfigStore> store, std::shared_ptr<LibraryService> library);

    void schedule();
    void flush();
    void cancel();
    [[nodiscard]] uint64_t writes_issued() const noexcept { return writes_; }

private:
    std::shared_ptr<ConfigStore> store_;
    std::shared_ptr<LibraryService> library_;
    slint::Timer timer_;
    uint64_t writes_{0};
};

} // namespace mpvx::app
