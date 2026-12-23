// Videos and library folders of plugins (docs/plugin-system-spec.md §8, §9).
#include "plugin/api.hpp"
#include "plugin/remote_sync.hpp"

#include <array>
#include <utility>

namespace mpvx::plugin {

namespace {

void roots(ApiContext& c, Call call) { c.sync.roots(call.id, call.commanding, call.params, call.reply); }
void page(ApiContext& c, Call call) { c.sync.page(call.id, call.params, std::move(call.reply)); }

} // namespace

std::span<const Method> source_methods() {
    static const std::array methods{
        Method{"source.roots", {Permission::LibraryProvide}, roots},
        Method{"library.page", {Permission::LibraryProvide}, page},
    };
    return methods;
}

} // namespace mpvx::plugin
