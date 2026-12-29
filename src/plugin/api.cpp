#include "plugin/api.hpp"

#include "sdk/wire/codec.hpp"
#include "sdk/wire/lifecycle.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

void set_autostart(ApiContext&, Call call) {
    const auto p = wire::decode<wire::SetAutostartParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    call.set_autostart(p->enabled);
    call.reply(Json("null"));
}

} // namespace

bool Call::may(Permission p) const noexcept { return std::ranges::contains(permissions, p); }

std::unexpected<Error> permission_denied(Permission p) {
    Error e;
    e.code = ErrorCode::PermissionDenied;
    e.permission = permission_name(p);
    e.message = std::format("This needs the permission \"{}\".", e.permission);
    return std::unexpected(std::move(e));
}

std::span<const Method> plugin_methods() {
    static const std::array methods{
        Method{"plugin.set_autostart", {}, set_autostart},
    };
    return methods;
}

std::array<std::span<const Method>, 8> all_methods() {
    return {plugin_methods(), player_methods(), library_methods(), playlist_methods(), media_methods(), source_methods(), ui_methods(), account_methods()};
}

const Method* find_method(std::string_view name) noexcept {
    for (const auto methods : all_methods()) {
        if (const auto it = std::ranges::find(methods, name, &Method::name); it != methods.end()) return &*it;
    }
    return nullptr;
}

Result<std::vector<QueueEntry>> find_videos(const ItemIds& items, const std::vector<std::string>& ids) {
    std::vector<QueueEntry> out;
    out.reserve(ids.size());
    for (const std::string& id : ids) {
        auto item = items.find(id);
        if (!item || item->folder) return fail(ErrorCode::NotFound, std::format("There is no video \"{}\".", id.substr(0, 64)));
        out.push_back({std::move(item->path), std::move(item->title)});
    }
    return out;
}

void dispatch(ApiContext& context, std::string_view method, Call call) {
    const Method* m = find_method(method);
    if (!m) return call.reply(fail(ErrorCode::MethodNotFound, std::format("There is no method \"{}\".", method)));
    for (const Permission p : m->needs) {
        if (!call.may(p)) return call.reply(permission_denied(p));
    }
    m->run(context, std::move(call));
}

} // namespace mpvx::plugin
