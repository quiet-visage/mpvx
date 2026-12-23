#include "app/queue_builder.hpp"

#include "mpvx/remote_uri.hpp"

#include <algorithm>
#include <filesystem>
#include <utility>

namespace mpvx::app {

namespace {

QueueItem item_of(const LibraryViewSnapshot& snap, const ScannedVideoItem& v) {
    return QueueItem{std::string(snap.arena.view(v.path)),
                     video_display_title(snap.arena.view(v.title), snap.arena.view(v.episode_code))};
}

const ScannedVideoItem* find_by_path(const std::vector<ScannedVideoItem>& items, const LibraryViewSnapshot& snap,
                                     std::string_view path) {
    for (const auto& v : items) {
        if (snap.arena.view(v.path) == path) return &v;
    }
    return nullptr;
}

const ScannedVideoItem* find_anywhere(const LibraryViewSnapshot& snap, std::string_view path) {
    if (const auto* v = find_by_path(snap.continue_watching, snap, path)) return v;
    if (const auto* v = find_by_path(snap.direct_videos, snap, path)) return v;
    for (const auto& sh : snap.shelves) {
        if (const auto* v = find_by_path(sh.items, snap, path)) return v;
    }
    return nullptr;
}

std::string search_of(const LibraryViewSnapshot& snap) { return std::string(snap.arena.view(snap.search_query)); }

// The source of a list shown with a search query applied (§3.1, R4).
QueueSource search_or(QueueSource src, const std::string& search) {
    if (search.empty()) return src;
    return QueueSource{QueueSourceKind::Search, search, "Search: " + search};
}

QueueRequest provisional(QueueSource src, QueueItem clicked, QueueQuery query) {
    QueueRequest r;
    r.source = std::move(src);
    r.items.push_back(std::move(clicked));
    r.resolve = std::move(query);
    return r;
}

bool is_url(std::string_view path) { return path.find("://") != std::string_view::npos && !is_remote_uri(path); }

} // namespace

QueueRequest lone_queue(std::string path, std::string title) {
    QueueRequest r;
    r.source.kind = is_url(path) ? QueueSourceKind::Url : QueueSourceKind::LoneFile;
    r.source.id = path;
    r.items.push_back(QueueItem{std::move(path), std::move(title)});
    return r;
}

QueueRequest sibling_queue(std::string path, std::string title) {
    if (is_url(path)) return lone_queue(std::move(path), std::move(title));
    QueueQuery q;
    q.kind = QueueQuery::Kind::Siblings;
    q.path = path;
    q.sort = LibrarySortMode::Name;
    return provisional(QueueSource{QueueSourceKind::Folder, {}, {}}, QueueItem{std::move(path), std::move(title)},
                       std::move(q));
}

QueueRequest build_picker_queue(const LibraryViewSnapshot& snap, std::string_view section, std::string_view path) {
    const std::string search = search_of(snap);

    // A playlist view: its available entries in playlist order, duplicates included; unavailable
    // entries are skipped (§3.1, §5.6). The clicked entry is found by entry id.
    if (snap.nav_kind == LibraryNavKind::Playlist) {
        const std::string_view entry_id =
            section.starts_with(kEntrySectionPrefix) ? section.substr(kEntrySectionPrefix.size()) : std::string_view();
        std::vector<QueueItem> items;
        std::optional<std::size_t> start;
        for (const auto& v : snap.direct_videos) {
            if (v.unavailable) continue;
            const bool hit = entry_id.empty() ? snap.arena.view(v.path) == path : snap.arena.view(v.entry_id) == entry_id;
            if (!start && hit) start = items.size();
            items.push_back(item_of(snap, v));
        }
        if (!start) return lone_queue(std::string(path), {});
        std::string name = snap.breadcrumbs.empty() ? std::string() : std::string(snap.arena.view(snap.breadcrumbs.back()));
        return QueueRequest{
            search_or(QueueSource{QueueSourceKind::Playlist, std::string(snap.arena.view(snap.current_folder_path)),
                                  std::move(name)},
                      search),
            std::move(items),
            *start,
            std::nullopt,
        };
    }
    const ScannedVideoItem* clicked = find_anywhere(snap, path);
    if (clicked == nullptr) return lone_queue(std::string(path), {});
    QueueItem clicked_item = item_of(snap, *clicked);

    // A shelf: everything its recursive walk covers, not just the capped previews (R3). Shelves
    // are whole folders even while searching (a search shows the folders whose names match,
    // unfiltered), so the queue is the folder's, not a Search one.
    if (section != "hero" && section != "cw" && section != "grid") {
        const auto shelf = std::ranges::find_if(
            snap.shelves, [&](const ScannedShelf& sh) { return snap.arena.view(sh.folder_path) == section; });
        if (shelf == snap.shelves.end()) return lone_queue(std::move(clicked_item.path), std::move(clicked_item.title));
        QueueQuery q;
        q.kind = QueueQuery::Kind::ShelfFolder;
        q.path = std::string(section);
        q.sort = snap.sort_mode;
        QueueSource src{QueueSourceKind::Shelf, std::string(section), std::string(snap.arena.view(shelf->title))};
        return provisional(std::move(src), std::move(clicked_item), std::move(q));
    }

    const bool mixed_list = section == "hero" || section == "cw" || snap.nav_kind == LibraryNavKind::ContinueWatching ||
                            snap.nav_kind == LibraryNavKind::History || snap.nav_kind == LibraryNavKind::Recent;
    if (mixed_list) {
        // Continue Watching, History, Recently Added and the hero mix unrelated videos: the
        // clicked video's own folder is the queue (or a lone queue for URLs; §3.1, §6.1).
        if (is_url(clicked_item.path)) {
            return lone_queue(std::move(clicked_item.path), std::move(clicked_item.title));
        }
        QueueQuery q;
        q.kind = QueueQuery::Kind::Siblings;
        q.path = clicked_item.path;
        q.sort = LibrarySortMode::Name;
        q.search = search;
        return provisional(search_or(QueueSource{QueueSourceKind::Folder, {}, {}}, search), std::move(clicked_item),
                           std::move(q));
    }

    // The folder grid: the full list is on screen, in the order shown.
    const auto& list = snap.direct_videos;
    std::vector<QueueItem> items;
    items.reserve(list.size());
    std::optional<std::size_t> start;
    for (const auto& v : list) {
        if (!start && snap.arena.view(v.path) == path) start = items.size();
        items.push_back(item_of(snap, v));
    }
    if (!start) return lone_queue(std::move(clicked_item.path), std::move(clicked_item.title));
    std::string folder_name = snap.breadcrumbs.empty() ? std::string() : std::string(snap.arena.view(snap.breadcrumbs.back()));
    return QueueRequest{
        search_or(QueueSource{QueueSourceKind::Folder, std::string(snap.arena.view(snap.current_folder_path)),
                              std::move(folder_name)},
                  search),
        std::move(items),
        *start,
        std::nullopt,
    };
}

} // namespace mpvx::app
