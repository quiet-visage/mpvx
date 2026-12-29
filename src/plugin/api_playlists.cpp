// Changing playlists (docs/plugin-system-spec.md §5.6; limits in §26, E-99 to E-102).
#include "plugin/api.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/library.hpp"

#include <array>
#include <format>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpvx::plugin {

namespace {

// Decodes the parameters, runs `fn` on T10, because it can wait for a disk, and replies.
template <class Params, class F>
void change(ApiContext& c, Call& call, F fn) {
    auto p = wire::decode<Params>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    c.work([p = std::move(*p), fn = std::move(fn), reply = std::move(call.reply), post = c.post] {
        auto r = fn(p);
        Result<Json> out = Json("null");
        if (!r) {
            out = std::unexpected(std::move(r).error());
        } else if constexpr (!std::is_void_v<typename decltype(r)::value_type>) {
            out = wire::encode(*r);
        }
        post([reply, out = std::move(out)] { reply(out); });
    });
}

// All of them, or an error that names the first one that is no video.
[[nodiscard]] Result<std::vector<QueueEntry>> videos(ApiContext& c, const std::vector<std::string>& ids) {
    std::vector<QueueEntry> out;
    out.reserve(ids.size());
    for (const std::string& id : ids) {
        auto item = c.items.find(id);
        if (!item || item->folder) return fail(ErrorCode::NotFound, std::format("There is no video \"{}\".", id.substr(0, 64)));
        out.push_back({std::move(item->path), std::move(item->title)});
    }
    return out;
}

template <class Params>
[[nodiscard]] Result<PlaylistPlace> place(ApiContext& c, const Params& p) {
    if (p.index < 0) return fail(ErrorCode::InvalidParams, "\"index\" starts at 0.");
    auto item = c.items.find(p.item);
    if (!item) return fail(ErrorCode::Stale, "The playlist has changed.");
    return PlaylistPlace{p.playlist, static_cast<std::size_t>(p.index), std::move(item->path)};
}

void create(ApiContext& c, Call call) {
    change<wire::PlaylistCreateParams>(c, call, [&c](const wire::PlaylistCreateParams& p) -> Result<wire::PlaylistCreateResult> {
        const auto entries = videos(c, p.items.value_or(std::vector<std::string>{}));
        if (!entries) return std::unexpected(entries.error());
        const auto id = c.app.playlist_create(p.name);
        if (!id) return std::unexpected(id.error());
        if (entries->empty()) return wire::PlaylistCreateResult{*id, 0};
        const auto added = c.app.playlist_add(*id, *entries);
        if (!added) return std::unexpected(added.error());
        return wire::PlaylistCreateResult{*id, *added};
    });
}

void add(ApiContext& c, Call call) {
    change<wire::PlaylistAddParams>(c, call, [&c](const wire::PlaylistAddParams& p) -> Result<wire::PlaylistAddResult> {
        if (p.items.empty()) return fail(ErrorCode::InvalidParams, "\"items\" is empty.");
        const auto entries = videos(c, p.items);
        if (!entries) return std::unexpected(entries.error());
        const auto added = c.app.playlist_add(p.playlist, *entries);
        if (!added) return std::unexpected(added.error());
        return wire::PlaylistAddResult{*added};
    });
}

void remove(ApiContext& c, Call call) {
    change<wire::PlaylistRemoveParams>(c, call, [&c](const wire::PlaylistRemoveParams& p) -> Result<void> {
        const auto entry = place(c, p);
        return entry ? c.app.playlist_remove(*entry) : std::unexpected(entry.error());
    });
}

void move(ApiContext& c, Call call) {
    change<wire::PlaylistMoveParams>(c, call, [&c](const wire::PlaylistMoveParams& p) -> Result<void> {
        if (p.to < 0) return fail(ErrorCode::InvalidParams, "\"to\" starts at 0.");
        const auto entry = place(c, p);
        return entry ? c.app.playlist_move(*entry, static_cast<std::size_t>(p.to)) : std::unexpected(entry.error());
    });
}

void rename(ApiContext& c, Call call) {
    change<wire::PlaylistRenameParams>(c, call, [&c](const wire::PlaylistRenameParams& p) { return c.app.playlist_rename(p.playlist, p.name); });
}

void erase(ApiContext& c, Call call) {
    change<wire::PlaylistIdParams>(c, call, [&c, by = call.name](const wire::PlaylistIdParams& p) { return c.app.playlist_delete(p.playlist, by); });
}

void restore(ApiContext& c, Call call) {
    change<wire::PlaylistIdParams>(c, call, [&c](const wire::PlaylistIdParams& p) { return c.app.playlist_restore(p.playlist); });
}

} // namespace

std::span<const Method> playlist_methods() {
    using enum Permission;
    static const std::array methods{
        Method{"playlists.create", {LibraryRead, PlaylistsWrite}, create},
        Method{"playlists.add", {LibraryRead, PlaylistsWrite}, add},
        Method{"playlists.remove", {LibraryRead, PlaylistsWrite}, remove},
        Method{"playlists.move", {LibraryRead, PlaylistsWrite}, move},
        Method{"playlists.rename", {LibraryRead, PlaylistsWrite}, rename},
        Method{"playlists.delete", {LibraryRead, PlaylistsWrite}, erase},
        Method{"playlists.restore", {LibraryRead, PlaylistsWrite}, restore},
    };
    return methods;
}

} // namespace mpvx::plugin
