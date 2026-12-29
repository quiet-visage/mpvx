#pragma once

// Connects plugins to the player, the queue and the library (docs/plugin-system-spec.md §5.6).
// Nothing of the window: also used by tests.

#include "mpvx/config.hpp"
#include "mpvx/library.hpp"
#include "mpvx/platform/paths.hpp"
#include "mpvx/player.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/plugin.hpp"
#include "mpvx/queue.hpp"

#include <functional>
#include <memory>
#include <string>

namespace mpvx::app {

// Fills in everything that only needs the player, whose control functions work on any thread.
void bridge_player(plugin::AppBridge& bridge, const std::shared_ptr<Player>& player);

// The library, the watch history, and reading the open file.
// `marking`: a plugin is about to mark this video as watched or not. Any thread.
void bridge_library(plugin::AppBridge& bridge, const std::shared_ptr<LibraryService>& library, std::function<void(const std::string& path)> marking = {});

// `deleted`: a plugin deleted a playlist. Shows the text, with a button that calls `undo`. Any thread.
using PlaylistDeleted = std::function<void(std::string text, std::function<void()> undo)>;
void bridge_playlists(plugin::AppBridge& bridge, const std::shared_ptr<PlaylistStore>& store, PlaylistDeleted deleted = {});

// Where the user's plugins are, and what config.toml says about them.
void use_profile(plugin::HostOptions& options, const platform::AppDirs& dirs, const ConfigStore& config);

// The browser whose sign-ins plugins may ask for (docs/plugin-system-spec.md §10.9).
[[nodiscard]] plugin::BrowserSignIn browser_sign_in(const ConfigStore& config);

// What a plugin's request does, on the GUI thread: the same as the user's own click.
struct PluginActions {
    std::function<void()> stop;
    std::function<bool(int by)> step;  // false: there is no such entry
    std::function<void(const std::string& path, const std::string& title)> open;  // with a new queue
    std::function<void(const std::string& path)> play_entry;  // the queue has moved to it; like Next
    std::function<void(const std::string& path)> show;        // the same, and the player comes to the front; goes on if it is open
    std::function<void()> queue_edited;
    std::function<bool(bool on)> fullscreen;  // on: shows the player first; false: nothing is open
};

// `post` runs a function on the GUI thread.
void bridge_queue(plugin::AppBridge& bridge, std::shared_ptr<PlaybackQueue> queue, PluginActions actions,
                  std::function<void(std::function<void()>)> post);

} // namespace mpvx::app
