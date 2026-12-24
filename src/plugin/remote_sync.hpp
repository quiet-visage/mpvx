#pragma once

// The library folders of plugins and the lists of what is in them: source.roots, library.sync and
// library.page (docs/plugin-system-spec.md §9.1, §9.2). On T9.

#include "mpvx/plugin.hpp"
#include "plugin/loop.hpp"
#include "plugin/remote_hub.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxDescribedRoots = 256;  // in one source.roots
inline constexpr std::chrono::seconds kSyncDeadline{5};    // to accept library.sync
inline constexpr std::chrono::seconds kSyncSilence{120};   // between two pages
inline constexpr std::chrono::seconds kSyncInterval{60};   // if the user didn't ask

class RemoteSync {
public:
    using Reply = std::function<void(Result<Json>)>;
    struct Deps {
        AppBridge& app;
        RemoteHub& hub;
        std::function<void(std::function<void()>)> post;  // to T9, from any thread
        std::function<void(std::function<void()>)> read;  // to T11
        std::function<Loop::TimerId(std::chrono::milliseconds, std::function<void()>)> after;
        std::function<void(Loop::TimerId)> cancel;
        std::function<Loop::Time()> now;
        // A request to a plugin, if it is running. The answer comes later, on T9.
        std::function<void(const std::string& plugin, std::string method, Json params, std::chrono::milliseconds deadline, Reply)> ask;
        // The folders that a plugin has suggested before, also those the user has removed since.
        std::function<std::vector<std::string>(const std::string& plugin)> suggested;
        std::function<void(const std::string& plugin, std::vector<std::string> added)> remember;
    };
    explicit RemoteSync(Deps deps) : d_(std::move(deps)) {}

    // `commanding`: a command.run of this plugin is unanswered, so the user is waiting for it.
    void roots(const std::string& plugin, bool commanding, const Json& params, const Reply& reply);
    void page(const std::string& plugin, const Json& params, Reply reply);
    // Reads what was saved, once. A sync before that would list everything, so it waits for it.
    void load(const std::string& plugin);
    // Lists the user's folders that haven't been listed since the plugin started.
    void sync_new(const std::string& plugin);
    // Every folder again: the window has the focus again, or the user `asked`.
    void sync_all(const std::string& plugin, bool asked);
    void stopped(const std::string& plugin);

private:
    using Key = std::pair<std::string, std::string>;  // plugin, space
    struct Space {
        std::optional<Loop::Time> started;  // the last sync
        std::set<std::string> folders;      // the user's, when it started
        Loop::TimerId silence{0};           // runs during a sync
        bool again{false};                  // once it has ended: the user has another folder
    };
    [[nodiscard]] std::set<std::string> spaces_in_use(const std::string& plugin, const std::vector<std::string>& user_roots) const;
    void sync(const std::string& plugin, const std::string& space);
    void drop_unready(const std::string& plugin);
    void wait_for_page(const Key& key);
    void give_up(const Key& key, std::string message);
    void applied(const Key& key, const Result<RemoteIndex::Applied>& r, const Reply& reply);

    Deps d_;
    std::map<Key, Space> spaces_;
    std::map<std::string, bool> loaded_;  // false while it is being read
};

} // namespace mpvx::plugin
