#pragma once

// Library folders and videos of plugins in the app (docs/plugin-system-spec.md §8, §9, §12.3): the
// user's list of folders, the banner over the library, and what happens when a video can't be opened.

#include "app-window.h"
#include "app/settings_controller.hpp"
#include "mpvx/config.hpp"
#include "mpvx/player.hpp"
#include "mpvx/plugin.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::app {

// What the banner says about a folder, and its button; "" = there is nothing to say.
struct FolderBanner {
    std::string text, button;
    friend bool operator==(const FolderBanner&, const FolderBanner&) = default;
};
[[nodiscard]] FolderBanner folder_banner(const plugin::LibraryFolderView& folder);

class PluginSources : public std::enable_shared_from_this<PluginSources> {
public:
    struct Hooks {
        std::function<std::string()> default_root;  // what an empty list of folders means
        std::function<void()> rescan;               // the library
        std::function<void()> described;            // names or states of folders have changed
        std::function<void(const std::string& text)> notice;
        std::function<void(const std::string& text, const std::string& button, std::function<void()>)> toast;
        std::function<void(const std::string& id)> show_plugin;  // its page in Settings
        std::function<void(const std::string& id)> install, turn_on;
        std::function<void(const std::string& uri)> play;
        std::function<void(std::function<void()>)> post;  // runs it on the GUI thread
    };
    // Before the host, which needs bridge(). On the GUI thread, like everything else but the bridge.
    [[nodiscard]] static std::shared_ptr<PluginSources> create(std::shared_ptr<ConfigStore> store, Hooks hooks);
    void bridge(plugin::AppBridge& bridge);
    void attach(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<plugin::PluginHost> host);
    void detach();

    void roots_changed();  // in the config
    [[nodiscard]] std::optional<RootDescription> describe(std::string_view uri) const;  // for Settings; nullopt: not of a plugin

    // Whether a plugin knows why this video couldn't be opened; then the user has been told.
    bool explain_error(const std::string& uri);
    void load_subtitles(const std::string& uri, std::weak_ptr<Player> player, std::function<std::string()> current);
    // A link that a plugin may be able to play. `otherwise` is called if none can.
    void open_link(const std::string& url, std::function<void()> otherwise);

private:
    PluginSources(std::shared_ptr<ConfigStore> store, Hooks hooks) : store_(std::move(store)), hooks_(std::move(hooks)) {}
    void change_roots(const std::vector<std::string>& add, const std::vector<std::string>& remove);
    void sources_changed();
    void rescan_soon();
    void show_banner();
    void banner_clicked();
    void fix(const plugin::LibraryFolderView& folder);
    void run(const std::string& id, const plugin::ErrorAction& action, plugin::CommandContext context, std::function<void()> then = {});

    const std::shared_ptr<ConfigStore> store_;
    const Hooks hooks_;
    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<plugin::PluginHost> host_;
    std::mutex mutex_;
    std::vector<std::string> roots_;  // under mutex_: the list, for the host's thread
    std::atomic<bool> posted_{false};
    slint::Timer rescan_;
    bool rescan_again_{false};
    std::string banner_uri_;
    std::optional<plugin::LibraryFolderView> banner_;
    std::vector<FolderBanner> dismissed_;  // for this session, whichever folder says it
};

} // namespace mpvx::app
