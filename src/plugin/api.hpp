#pragma once

// What a plugin can ask mpvx to do (docs/plugin-system-spec.md §5.6): one table of methods with
// their permissions. Runs on T9.

#include "mpvx/plugin.hpp"
#include "plugin/item_ids.hpp"
#include "plugin/player_watch.hpp"

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

// What all plugins share.
struct ApiContext {
    AppBridge& app;
    PlayerWatch& watch;
    ItemIds& items;
    std::function<void()> refresh_player;             // brings `watch` up to date
    std::function<void(std::function<void()>)> post;  // to T9, from any thread
    std::function<void(std::function<void()>)> work;  // to T10, from any thread: for what may block
};

struct Call {
    const std::vector<Permission>& permissions;  // of the plugin that asks
    Json params;
    std::function<void(Result<Json>)> reply;  // exactly once, on T9, now or later
    std::function<void(bool)> set_autostart;

    [[nodiscard]] bool may(Permission p) const noexcept;
};

struct Method {
    std::string_view name;
    std::vector<Permission> needs;  // all of them
    void (*run)(ApiContext&, Call);
};

[[nodiscard]] std::span<const Method> plugin_methods();
[[nodiscard]] std::span<const Method> player_methods();
[[nodiscard]] const Method* find_method(std::string_view name) noexcept;

// Looks the method up, checks the permissions and runs it.
void dispatch(ApiContext& context, std::string_view method, Call call);

[[nodiscard]] std::unexpected<Error> permission_denied(Permission p);

// An absolute path, http(s), or an address of a known scheme: nothing else goes to mpv, whose own
// schemes include fd:// and edl:// (E-29).
[[nodiscard]] bool can_be_opened(std::string_view uri) noexcept;

} // namespace mpvx::plugin
