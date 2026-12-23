#pragma once

// Connects plugins to the player and the queue (docs/plugin-system-spec.md §5.6). No Slint: also
// used by tests.

#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"
#include "mpvx/queue.hpp"

#include <functional>
#include <memory>
#include <string>

namespace mpvx::app {

// Fills in everything that only needs the player, whose control functions work on any thread.
void bridge_player(plugin::AppBridge& bridge, const std::shared_ptr<Player>& player);

// What a plugin's request does, on the GUI thread: the same as the user's own click.
struct PluginActions {
    std::function<void()> stop;
    std::function<void(int by)> step;
    std::function<void(const std::string& path, const std::string& title)> open;  // with a new queue
    std::function<void()> queue_edited;
};

// `post` runs a function on the GUI thread.
void bridge_queue(plugin::AppBridge& bridge, std::shared_ptr<PlaybackQueue> queue, PluginActions actions,
                  std::function<void(std::function<void()>)> post);

} // namespace mpvx::app
