// The library and the playlists (docs/plugin-system-spec.md §5.6; limits in §26, E-31 to E-33).
#include "mpvx/queue.hpp"
#include "mpvx/watch_history.hpp"
#include "plugin/api.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/library.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::plugin {

namespace {

constexpr int kDefaultLimit = 50;
constexpr int kMaxLimit = 500;

[[nodiscard]] Result<std::size_t> limit_from(std::optional<int> limit) {
    if (limit && *limit < 1) return fail(ErrorCode::InvalidParams, "\"limit\" starts at 1.");
    return static_cast<std::size_t>(std::min(limit.value_or(kDefaultLimit), kMaxLimit));
}

// A cursor is a position, so one from before a change is still good (E-32).
[[nodiscard]] Result<std::size_t> offset_from(const std::optional<std::string>& cursor) {
    std::size_t offset = 0;
    if (!cursor) return offset;
    const char* const end = cursor->data() + cursor->size();
    const auto [rest, error] = std::from_chars(cursor->data(), end, offset);
    if (error != std::errc{} || rest != end) return fail(ErrorCode::InvalidParams, "\"cursor\" isn't from an earlier reply.");
    return offset;
}

// On T11: naming an item can wait for a disk too.
[[nodiscard]] wire::Item describe(ApiContext& c, const LibraryEntry& e) {
    wire::Item item;
    item.item = c.items.id_for({e.path, e.title, e.is_folder});
    item.title = title_without_address(e.path, e.title);
    item.kind = e.is_folder ? "folder" : "video";
    if (!e.folder.empty()) item.folder = c.items.id_for({e.folder, {}, true});
    if (e.is_folder) return item;
    if (e.duration > 0) item.duration = e.duration;
    if (e.position > 0) item.position = e.position;
    item.watched = e.watched;
    if (!e.available) item.available = false;
    return item;
}

// Reads the page that `params` asks for, and replies.
template <class Params>
void ask(ApiContext& c, Call& call, const Params& params, LibraryQuery query) {
    const auto limit = limit_from(params.limit);
    if (!limit) return call.reply(std::unexpected(limit.error()));
    const auto offset = offset_from(params.cursor);
    if (!offset) return call.reply(std::unexpected(offset.error()));
    query.limit = *limit;
    query.offset = *offset;
    c.read([&c, query = std::move(query), reply = std::move(call.reply), post = c.post] {
        const LibraryPage page = c.app.library(query);
        wire::ItemsResult r;
        for (const LibraryEntry& e : page.entries) {
            r.items.push_back(describe(c, e));
            if (query.kind == LibraryQuery::Kind::Playlist) r.items.back().index = static_cast<int>(query.offset + r.items.size() - 1);
        }
        if (page.more) r.cursor = std::to_string(query.offset + page.entries.size());
        post([reply, json = wire::encode(r)] { reply(json); });
    });
}

void search(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::SearchParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    ask(c, call, *p, {.kind = LibraryQuery::Kind::Search, .text = p->query, .folder = {}});
}

void list(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ListParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    LibraryQuery query;
    if (p->folder) {
        const auto folder = c.items.find(*p->folder);
        if (!folder || !folder->folder) return call.reply(fail(ErrorCode::NotFound, "There is no such folder."));
        query.folder = folder->path;
    }
    ask(c, call, *p, std::move(query));
}

void continue_watching(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ContinueWatchingParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    ask(c, call, *p, {.kind = LibraryQuery::Kind::ContinueWatching, .text = {}, .folder = {}});
}

// The open video is refused: its progress would replace the mark a moment later (E-103).
[[nodiscard]] Result<void> mark(ApiContext& c, const wire::SetWatchedParams& p, const std::string& open) {
    if (p.items.empty()) return fail(ErrorCode::InvalidParams, "\"items\" is empty.");
    auto videos = find_videos(c.items, p.items);
    if (!videos) return std::unexpected(videos.error());
    std::erase_if(*videos, [&](const QueueEntry& v) {  // nothing to do, and the time it was watched stays
        const WatchInfo info = c.app.watch_info(v.path);
        return p.watched ? info.watched : !info.watched && info.position <= 0;
    });
    const std::string open_key = open.empty() ? "" : history_key_for(open);
    if (!open_key.empty() && std::ranges::any_of(*videos, [&](const QueueEntry& v) { return history_key_for(v.path) == open_key; })) {
        return fail(ErrorCode::NotNow, "One of these videos is open, so its progress would replace the mark. Stop it or play another one first.");
    }
    for (const QueueEntry& v : *videos) c.app.mark_watched(v.path, p.watched);
    return {};
}

void set_watched(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::SetWatchedParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    std::string open = check_open(c, {}) ? c.app.media().path : std::string();
    c.work([&c, p = *p, open = std::move(open), reply = std::move(call.reply), post = c.post] {
        post([reply, r = mark(c, p, open)] { r ? reply(Json("null")) : reply(std::unexpected(r.error())); });
    });
}

// --- Playlists --------------------------------------------------------------------------------

[[nodiscard]] Result<PlaylistInfo> find_playlist(ApiContext& c, const std::string& id) {
    auto all = c.app.playlists();
    const auto it = std::ranges::find(all, id, &PlaylistInfo::id);
    if (it == all.end()) return fail(ErrorCode::NotFound, "There is no such playlist.");
    return std::move(*it);
}

void playlists_list(ApiContext& c, Call call) {
    wire::PlaylistsResult r;
    for (PlaylistInfo& p : c.app.playlists()) {
        r.playlists.push_back({std::move(p.id), std::move(p.name), p.count, p.read_only ? std::optional(true) : std::nullopt});
    }
    call.reply(wire::encode(r));
}

void playlists_get(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::PlaylistGetParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (const auto found = find_playlist(c, p->playlist); !found) return call.reply(std::unexpected(found.error()));
    ask(c, call, *p, {.kind = LibraryQuery::Kind::Playlist, .text = {}, .folder = p->playlist});
}

// The queue a playlist makes: what can be played of it, from the entry that was asked for.
struct PlaylistQueue {
    std::vector<QueueEntry> entries;
    std::size_t start{0};
};
[[nodiscard]] Result<PlaylistQueue> queue_of(ApiContext& c, const wire::PlaylistPlayParams& p) {
    PlaylistQueue queue;
    const LibraryPage page = c.app.library({.kind = LibraryQuery::Kind::Playlist, .text = {}, .folder = p.playlist, .offset = 0, .limit = kMaxQueueItems});
    if (p.index) {
        const auto index = static_cast<std::size_t>(*p.index);
        if (index >= page.entries.size() || c.items.id_for({page.entries[index].path, page.entries[index].title}) != *p.item) {
            return fail(ErrorCode::Stale, "The playlist has changed.");
        }
        if (!page.entries[index].available) return fail(ErrorCode::NotFound, "The file of this video is gone.");
    }
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        if (!page.entries[i].available) continue;
        if (p.index && static_cast<std::size_t>(*p.index) == i) queue.start = queue.entries.size();
        queue.entries.push_back({page.entries[i].path, page.entries[i].title});
    }
    if (queue.entries.empty()) return fail(ErrorCode::NotFound, "Nothing in this playlist can be played.");
    return queue;
}

void playlists_play(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::PlaylistPlayParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    if (p->index.has_value() != p->item.has_value()) return call.reply(fail(ErrorCode::InvalidParams, "\"index\" and \"item\" belong together."));
    if (p->index && *p->index < 0) return call.reply(fail(ErrorCode::InvalidParams, "\"index\" starts at 0."));
    auto playlist = find_playlist(c, p->playlist);
    if (!playlist) return call.reply(std::unexpected(playlist.error()));
    c.read([&c, p = *p, playlist = std::move(*playlist), reply = std::move(call.reply), post = c.post] {
        post([&c, playlist, reply, post, queue = queue_of(c, p)]() mutable {
            if (!queue) return reply(std::unexpected(queue.error()));
            const AppBridge::Answer answer = [reply, post](Result<void> r) {
                post([reply, r = std::move(r)] { r ? reply(Json("null")) : reply(std::unexpected(r.error())); });
            };
            if (!c.with_app([&] { c.app.play_playlist(std::move(playlist), std::move(queue->entries), queue->start, answer); })) {
                reply(fail(ErrorCode::Unavailable, "mpvx is closing"));
            }
        });
    });
}

} // namespace

std::span<const Method> library_methods() {
    using enum Permission;
    static const std::array methods{
        Method{"library.search", {LibraryRead}, search},
        Method{"library.list", {LibraryRead}, list},
        Method{"library.continue_watching", {LibraryRead}, continue_watching},
        Method{"library.set_watched", {LibraryRead, HistoryWrite}, set_watched},
        Method{"playlists.list", {LibraryRead}, playlists_list},
        Method{"playlists.get", {LibraryRead}, playlists_get},
        Method{"playlists.play", {LibraryRead, PlayerControl}, playlists_play},
    };
    return methods;
}

} // namespace mpvx::plugin
