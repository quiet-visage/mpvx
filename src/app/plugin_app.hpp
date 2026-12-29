#pragma once

// The plugin system in the app (docs/plugin-system-spec.md §5.6): the host, and what connects it to
// the player, the library, the queue and the window. GUI thread only, unless it says otherwise.

#include "app-window.h"
#include "app/plugin_bridge.hpp"
#include "app/plugin_controller.hpp"
#include "app/plugin_sources.hpp"
#include "mpvx/config.hpp"
#include "mpvx/file_dialog.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/plugin.hpp"
#include "mpvx/queue.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::app {

class PluginApp : public std::enable_shared_from_this<PluginApp> {
public:
    struct Parts {
        std::shared_ptr<Player> player;
        std::shared_ptr<LibraryService> library;
        std::shared_ptr<PlaybackQueue> queue;
        std::shared_ptr<PlaylistStore> playlists;
        std::shared_ptr<ConfigStore> config;
        plugin::HostOptions options;
        std::function<std::string()> default_root;
    };
    // Before the player is initialized: mpv must know the address types of plugins from the start.
    // No plugin runs before app_ready().
    [[nodiscard]] static std::shared_ptr<PluginApp> create(Parts parts);

    // What only exists later.
    struct Window {
        PluginActions actions;
        std::function<void(const std::string& text)> notice;
        std::function<void(const std::string& text, const std::string& button, std::function<void()>)> toast;
        std::function<void()> open_settings;    // the Plugins page
        std::function<void()> folders_changed;  // the names and states of library folders in Settings
        std::function<std::string()> current_path;
        std::function<void(const std::string& uri)> play;
        std::function<bool()> unfocused;
        std::function<void(const std::string& path)> marking;  // this video becomes watched or not
        std::function<void(std::vector<CommandKey>)> commands_changed;
    };
    void connect(const slint::ComponentHandle<MainWindow>& ui, Window window);

    // Any thread, also mpv's. They do nothing once the host is gone.
    void register_schemes(mpv_handle* handle, bool is_player) const;
    [[nodiscard]] std::shared_ptr<LibrarySource> make_source(std::string_view uri) const;
    // Whether the player couldn't read this address (any further).
    [[nodiscard]] bool stream_broke(std::string_view uri) const { return host_->last_stream_error(uri).has_value(); }

    void app_ready() { host_->app_ready(); }
    void library_changed();
    void browser_changed();  // in the config
    void sync(bool asked);
    void open_link(const std::string& url, std::function<void()> otherwise);  // with the plugin that takes it

    [[nodiscard]] PluginSources& sources() { return *sources_; }
    [[nodiscard]] PluginController* controller() { return controller_.get(); }  // nullptr before connect()

    void begin_shutdown();  // the first step of quitting
    void shutdown();        // after every mpv handle is gone

private:
    explicit PluginApp(Parts parts) : parts_(std::move(parts)), window_(std::make_shared<Window>()) {}
    void start();

    Parts parts_;
    const std::shared_ptr<Window> window_;
    std::shared_ptr<PluginSources> sources_;
    std::shared_ptr<plugin::PluginHost> host_;
    std::shared_ptr<PluginController> controller_;
};

} // namespace mpvx::app
