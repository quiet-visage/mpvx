#pragma once

// Finds the plugin behind an address, for the library and for mpv (docs/plugin-system-spec.md §3.4,
// §8.1). Any thread.

#include "mpvx/plugin.hpp"
#include "plugin/remote_provider.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

struct mpv_handle;
struct mpv_stream_cb_info;

namespace mpvx::plugin {

class RemoteHub {
public:
    struct Options {
        std::filesystem::path cache_dir;           // ".../mpvx/plugins"
        std::vector<std::string> foreign_schemes;  // the app itself serves these
        bool allow_loopback_http{false};
        double time_scale{1.0};
        std::function<bool()> metered{};  // the connection costs money. Any thread; can wait.
    };
    using Ask = std::function<RemoteProvider::Reply(const std::string& plugin, std::string method, Json params, std::chrono::milliseconds deadline,
                                                    const std::atomic<bool>* cancel)>;
    // `on_needed`: a library folder of this plugin is in use.
    RemoteHub(Options options, Ask ask, std::function<void(const std::string& plugin)> on_needed);

    // Made when it is first asked for.
    [[nodiscard]] std::shared_ptr<RemoteProvider> provider(std::string_view plugin);
    [[nodiscard]] std::shared_ptr<RemoteProvider> provider_of(std::string_view uri);  // nullptr: nobody's
    [[nodiscard]] std::vector<std::shared_ptr<RemoteProvider>> providers() const;

    // nullptr if it isn't an address of a library folder that a plugin provides.
    [[nodiscard]] std::shared_ptr<LibrarySource> make_source(std::string_view root_uri);

    // Lets an mpv handle open the addresses of plugins. The player's handle also gets the schemes
    // of plugins that are installed later, until close(). An error names a scheme that mpv refused.
    [[nodiscard]] Result<void> register_schemes(mpv_handle* handle, bool is_player);
    [[nodiscard]] Result<void> schemes_changed();
    [[nodiscard]] std::optional<Error> last_stream_error(std::string_view uri) const;
    // The app is quitting: nothing can be opened any more, and what waits for a plugin gives up.
    void close();

private:
    struct Handle {
        RemoteHub* hub{nullptr};
        mpv_handle* mpv{nullptr};
        bool is_player{false};
        std::set<std::string, std::less<>> schemes;  // registered already
    };
    [[nodiscard]] Result<void> register_locked(Handle& h);
    void set_error(const std::string& uri, std::optional<Error> e);  // nullopt: it works again
    [[nodiscard]] int open(const std::string& uri, mpv_stream_cb_info& info, const Handle& h);

    const Options options_;
    const Ask ask_;
    const std::function<void(const std::string&)> on_needed_;
    const std::shared_ptr<std::atomic<bool>> closed_{std::make_shared<std::atomic<bool>>(false)};  // also for files that are still open
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<RemoteProvider>, std::less<>> providers_;
    std::vector<std::unique_ptr<Handle>> handles_;  // mpv has pointers to them
    std::map<std::string, Error, std::less<>> errors_;  // of the player, by address
};

} // namespace mpvx::plugin
