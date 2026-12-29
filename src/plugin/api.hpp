#pragma once

// What a plugin can ask mpvx to do (docs/plugin-system-spec.md §5.6): one table of methods with
// their permissions. Runs on T9.

#include "mpvx/plugin.hpp"
#include "plugin/item_ids.hpp"
#include "plugin/media_access.hpp"
#include "plugin/player_watch.hpp"
#include "plugin/remote_sync.hpp"
#include "sdk/channel.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

class Dialogs;
class Jobs;
struct Manifest;
class CookieReader;
class Secrets;
class SignIn;

// What all plugins share.
struct ApiContext {
    AppBridge& app;
    PlayerWatch& watch;
    ItemIds& items;
    // Calls the app outside of a request, which must happen in here. False: mpvx is quitting.
    std::function<bool(const std::function<void()>&)> with_app;
    std::function<void()> refresh_player;             // brings `watch` up to date
    std::function<void(std::function<void()>)> post;  // to T9, from any thread
    std::function<void(std::function<void()>)> work;  // to T10, from any thread: for what may block
    std::function<void(std::function<void()>)> read;  // to T11, from any thread: for what may take long
    MediaAccess& media;
    RemoteSync& sync;
    Dialogs& dialogs;
    Jobs& jobs;
    Secrets& secrets;
    SignIn& sign_in;
    CookieReader& cookies;
    std::function<BrowserSignIn(const std::string& plugin)> browser;                   // what the user chose
    std::function<bool(const std::string& plugin, const std::string& grant)> granted;  // cookie_grant()s
    std::function<void(const std::string& plugin, std::string grant)> grant;
    std::function<void(const std::string& plugin, std::vector<PageSection>)> set_page;
    std::function<void()> changed_soon;  // tells the app, at most 4 times per second
};

inline constexpr std::size_t kMaxReads = 4;  // unanswered player.read requests of a plugin (§10.6)
inline constexpr int kMaxSubtitles = 20;     // of a plugin, for one video (§10.7)
inline constexpr std::size_t kMaxToastLength = 200;
inline constexpr std::chrono::seconds kToastInterval{5};
inline constexpr std::chrono::seconds kNotifyInterval{10};

// What a plugin has used of its limits. On T9.
struct Usage {
    std::size_t reads{0};  // player.read requests that mpvx is working on
    std::uint64_t subtitles_load{0};
    int subtitles{0};  // for that video
    std::optional<std::chrono::steady_clock::time_point> toast, notified;
};

struct Call {
    const std::vector<Permission>& permissions;  // of the plugin that asks
    Json params;
    std::function<void(Result<Json>)> reply;  // exactly once, on T9, now or later
    std::function<void(bool)> set_autostart;
    std::string id{}, name{};  // the plugin's
    std::shared_ptr<Usage> usage{std::make_shared<Usage>()};
    std::size_t unread{0};  // answers to player.read that the plugin hasn't taken yet
    bool commanding{false};  // a command.run is unanswered, so the user waits for this plugin
    const Manifest* manifest{nullptr};
    std::optional<RequestId> request{};  // nullopt if it is a notification

    [[nodiscard]] bool may(Permission p) const noexcept;
};

struct Method {
    std::string_view name;
    std::vector<Permission> needs;  // all of them
    void (*run)(ApiContext&, Call);
};

[[nodiscard]] std::span<const Method> plugin_methods();
[[nodiscard]] std::span<const Method> player_methods();
[[nodiscard]] std::span<const Method> library_methods();
[[nodiscard]] std::span<const Method> playlist_methods();  // that change them
[[nodiscard]] std::span<const Method> media_methods();
[[nodiscard]] std::span<const Method> source_methods();
[[nodiscard]] std::span<const Method> ui_methods();
[[nodiscard]] std::span<const Method> account_methods();
[[nodiscard]] std::array<std::span<const Method>, 8> all_methods();  // every group above
[[nodiscard]] const Method* find_method(std::string_view name) noexcept;

// Looks the method up, checks the permissions and runs it.
void dispatch(ApiContext& context, std::string_view method, Call call);

[[nodiscard]] std::unexpected<Error> permission_denied(Permission p);

// Whether this plugin may open a dialog or the browser now (§10.4).
[[nodiscard]] Result<void> may_ask(const ApiContext& c, const Call& call);

// Whether a file is open, and the one the plugin means. Brings `watch` up to date.
[[nodiscard]] Result<void> check_open(ApiContext& c, std::optional<std::uint64_t> load);

// The videos with these IDs, in this order. Fails if one is unknown or a folder.
[[nodiscard]] Result<std::vector<QueueEntry>> find_videos(const ItemIds& items, const std::vector<std::string>& ids);

// An absolute path, http(s), or an address of a known scheme: nothing else goes to mpv, whose own
// schemes include fd:// and edl:// (E-29).
[[nodiscard]] bool can_be_opened(std::string_view uri) noexcept;

} // namespace mpvx::plugin
