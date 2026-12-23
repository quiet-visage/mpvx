#include "plugin/api.hpp"

#include "plugin/wire/codec.hpp"
#include "plugin/wire/lifecycle.hpp"
#include "plugin/wire/ui.hpp"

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

void toast(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ToastParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    // Characters, not bytes: those that continue one don't count.
    const auto length = std::ranges::count_if(p->text, [](char ch) { return (static_cast<unsigned char>(ch) & 0xC0) != 0x80; });
    if (length < 1 || static_cast<std::size_t>(length) > kMaxToastLength) {
        return call.reply(fail(ErrorCode::InvalidParams, std::format("\"text\" has 1 to {} characters.", kMaxToastLength)));
    }
    const auto now = std::chrono::steady_clock::now();
    if (call.usage->toast && now < *call.usage->toast + kToastInterval) return call.reply(fail(ErrorCode::NotNow, "The last message was only just shown."));
    call.usage->toast = now;
    c.app.notice({call.id, std::format("{}: {}", call.name, p->text), false});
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
        Method{"ui.toast", {}, toast},
    };
    return methods;
}

const Method* find_method(std::string_view name) noexcept {
    for (const auto methods : {plugin_methods(), player_methods(), library_methods(), media_methods()}) {
        if (const auto it = std::ranges::find(methods, name, &Method::name); it != methods.end()) return &*it;
    }
    return nullptr;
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
