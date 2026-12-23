// The library (docs/plugin-system-spec.md §5.6; limits in §26, E-31 to E-33).
#include "plugin/api.hpp"
#include "plugin/wire/codec.hpp"
#include "plugin/wire/library.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <utility>

namespace mpvx::plugin {

namespace {

constexpr int kDefaultLimit = 50;
constexpr int kMaxLimit = 500;

[[nodiscard]] Result<std::size_t> limit_from(std::optional<int> limit) {
    if (limit && *limit < 1) return fail(ErrorCode::InvalidParams, "\"limit\" starts at 1.");
    return static_cast<std::size_t>(std::min(limit.value_or(kDefaultLimit), kMaxLimit));
}

// On T11: naming an item can wait for a disk too.
[[nodiscard]] wire::Item describe(ApiContext& c, const LibraryEntry& e) {
    wire::Item item;
    item.item = c.items.id_for({e.path, e.title, e.is_folder});
    item.title = e.title;
    item.kind = e.is_folder ? "folder" : "video";
    if (!e.folder.empty()) item.folder = c.items.id_for({e.folder, {}, true});
    if (e.is_folder) return item;
    if (e.duration > 0) item.duration = e.duration;
    if (e.position > 0) item.position = e.position;
    item.watched = e.watched;
    return item;
}

void ask(ApiContext& c, Call& call, LibraryQuery query) {
    c.read([&c, query = std::move(query), reply = std::move(call.reply), post = c.post] {
        const LibraryPage page = c.app.library(query);
        wire::ItemsResult r;
        for (const LibraryEntry& e : page.entries) r.items.push_back(describe(c, e));
        if (page.more) r.cursor = std::to_string(query.offset + page.entries.size());
        post([reply, json = wire::encode(r)] { reply(json); });
    });
}

void search(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::SearchParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto limit = limit_from(p->limit);
    if (!limit) return call.reply(std::unexpected(limit.error()));
    ask(c, call, {LibraryQuery::Kind::Search, p->query, {}, 0, *limit});
}

// A cursor is a position, so one from before a change is still good (E-32).
void list(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::ListParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto limit = limit_from(p->limit);
    if (!limit) return call.reply(std::unexpected(limit.error()));
    LibraryQuery query{LibraryQuery::Kind::List, {}, {}, 0, *limit};
    if (p->cursor) {
        const char* const end = p->cursor->data() + p->cursor->size();
        const auto [rest, error] = std::from_chars(p->cursor->data(), end, query.offset);
        if (error != std::errc{} || rest != end) return call.reply(fail(ErrorCode::InvalidParams, "\"cursor\" isn't from an earlier reply."));
    }
    if (p->folder) {
        const auto folder = c.items.find(*p->folder);
        if (!folder || !folder->folder) return call.reply(fail(ErrorCode::NotFound, "There is no such folder."));
        query.folder = folder->path;
    }
    ask(c, call, std::move(query));
}

void continue_watching(ApiContext& c, Call call) {
    const auto p = wire::decode<wire::LimitParams>(call.params);
    if (!p) return call.reply(std::unexpected(p.error()));
    const auto limit = limit_from(p->limit);
    if (!limit) return call.reply(std::unexpected(limit.error()));
    ask(c, call, {LibraryQuery::Kind::ContinueWatching, {}, {}, 0, *limit});
}

} // namespace

std::span<const Method> library_methods() {
    using enum Permission;
    static const std::array methods{
        Method{"library.search", {LibraryRead}, search},
        Method{"library.list", {LibraryRead}, list},
        Method{"library.continue_watching", {LibraryRead}, continue_watching},
    };
    return methods;
}

} // namespace mpvx::plugin
