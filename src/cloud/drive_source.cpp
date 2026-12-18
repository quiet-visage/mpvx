#include "cloud/drive_source.hpp"

#include "cloud/drive_stream.hpp"

namespace mpvx::cloud {

namespace {

SourceEntry entry_for(const IndexNode& n) {
    SourceEntry e;
    e.id = n.id;
    e.name = n.name;
    e.is_dir = n.kind == NodeKind::Folder;
    e.is_file = !e.is_dir;
    e.video = n.kind == NodeKind::Video;
    e.native = &n;
    return e;
}

} // namespace

DriveSource::DriveSource(std::shared_ptr<AccountContext> ctx, CloudUri root)
    : ctx_(std::move(ctx)), root_(std::move(root)), root_str_(format_cloud_uri(root_)) {}

std::string DriveSource::display_name() const {
    switch (root_.kind) {
        case CloudUriKind::Root: return "My Drive";
        case CloudUriKind::SharedWithMe: return "Shared with me";
        case CloudUriKind::Drive: {
            const std::string name = ctx_->shared_drive_name ? ctx_->shared_drive_name(root_.id) : std::string();
            return name.empty() ? std::string("Shared drive") : std::format("{} (Shared drive)", name);
        }
        case CloudUriKind::Folder:
            if (auto n = ctx_->index->node(root_.id)) return n->name;
            return "Google Drive folder";
        case CloudUriKind::File: break;
    }
    return "Google Drive";
}

SourceAvailability DriveSource::availability() const {
    const auto a = ctx_->info ? ctx_->info() : std::nullopt;
    if (!a) return SourceAvailability::Missing;
    switch (a->state) {
        case AccountState::Connected:
        // drive.file alone still reaches folders mpvx created (the default mpvx library folder).
        case AccountState::Refreshing: return a->can_read || a->can_write ? SourceAvailability::Ready : SourceAvailability::NeedsSignIn;
        case AccountState::Offline: return SourceAvailability::Offline;
        case AccountState::NeedsSignIn: return SourceAvailability::NeedsSignIn;
        case AccountState::Removing: return SourceAvailability::Missing;
    }
    return SourceAvailability::Missing;
}

std::string DriveSource::root_folder_id() const {
    switch (root_.kind) {
        case CloudUriKind::Root: return ctx_->index->root_id();
        case CloudUriKind::Folder:
        case CloudUriKind::Drive: return root_.id;  // a shared drive's root folder id is its drive id
        case CloudUriKind::SharedWithMe:
        case CloudUriKind::File: return {};
    }
    return {};
}

std::optional<std::string> DriveSource::folder_id(std::string_view folder) const {
    if (folder == root_str_) return root_folder_id();
    auto u = parse_cloud_uri(folder);
    if (!u || u->account != root_.account || u->kind != CloudUriKind::Folder) return std::nullopt;
    return u->id;
}

bool DriveSource::contains(std::string_view folder) const {
    if (folder == root_str_) return true;
    if (root_.kind == CloudUriKind::SharedWithMe) return false;  // shown flat
    const auto id = folder_id(folder);
    if (!id) return false;
    const std::string root_id = root_folder_id();
    return !root_id.empty() && ctx_->index->path_to(*id, root_id).has_value();
}

std::string DriveSource::parent_folder(std::string_view folder) const {
    if (folder == root_str_) return {};
    const auto id = folder_id(folder);
    if (!id) return {};
    const auto chain = ctx_->index->path_to(*id, root_folder_id());
    if (!chain || chain->size() <= 1) return root_str_;
    return format_cloud_uri({CloudUriKind::Folder, root_.account, (*chain)[1]});
}

std::vector<LibrarySource::Crumb> DriveSource::crumbs(std::string_view folder) const {
    std::vector<Crumb> out;
    if (folder == root_str_) {
        out.push_back({display_name(), root_str_});
        return out;
    }
    const auto id = folder_id(folder);
    if (!id) return out;
    const auto chain = ctx_->index->path_to(*id, root_folder_id());
    if (!chain) return out;
    out.push_back({display_name(), root_str_});
    for (auto it = chain->rbegin(); it != chain->rend(); ++it) {
        const auto n = ctx_->index->node(*it);
        out.push_back({n ? n->name : *it, format_cloud_uri({CloudUriKind::Folder, root_.account, *it})});
    }
    return out;
}

void DriveSource::visit_children(const std::string& id, const std::function<bool(const IndexNode&)>& fn) const {
    if (root_.kind == CloudUriKind::SharedWithMe && id.empty()) {
        ctx_->index->shared_with_me(fn);
    } else {
        ctx_->index->children(id, fn);
    }
}

void DriveSource::list(std::string_view folder, EntryVisitor visit) {
    const auto id = folder_id(folder);
    if (!id) return;
    // Copy the children first: the visitor runs scanner code and must not hold the index lock.
    std::vector<IndexNode> nodes;
    visit_children(*id, [&](const IndexNode& n) {
        nodes.push_back(n);
        return true;
    });
    for (const IndexNode& n : nodes) {
        SourceEntry e = entry_for(n);
        if (!visit(e)) return;
    }
}

void DriveSource::walk(std::string_view folder, std::size_t budget, EntryVisitor visit) {
    const auto start = folder_id(folder);
    if (!start) return;
    std::size_t visited = 0;
    // Depth-first; depth cap guards against parent cycles (multi-parent files, §6.3).
    std::vector<std::pair<std::string, int>> stack{{*start, 0}};
    while (!stack.empty()) {
        auto [id, depth] = std::move(stack.back());
        stack.pop_back();
        std::vector<IndexNode> nodes;
        visit_children(id, [&](const IndexNode& n) {
            nodes.push_back(n);
            return true;
        });
        for (const IndexNode& n : nodes) {
            if (++visited > budget) return;
            SourceEntry e = entry_for(n);
            if (!visit(e)) return;
            if (n.kind == NodeKind::Folder && depth < 32) stack.emplace_back(n.id, depth + 1);
        }
    }
}

void DriveSource::fill_details(SourceEntry& e) {
    const auto* n = static_cast<const IndexNode*>(e.native);
    if (!n) {
        if (auto node = ctx_->index->node(e.id)) {
            e.size = node->size;
            e.mtime_ns = node->mtime_ns;
            e.hint = node->hint;
        }
        return;
    }
    e.size = n->size;
    e.mtime_ns = n->mtime_ns;
    e.content_tag = n->md5;
    e.hint = n->hint;
    e.thumbnail_url = n->thumb;
}

std::string DriveSource::folder_of(const SourceEntry& e) const {
    return format_cloud_uri({CloudUriKind::Folder, root_.account, std::string(e.id)});
}

std::string DriveSource::playback_uri(const SourceEntry& e) const {
    return format_cloud_uri({CloudUriKind::File, root_.account, std::string(e.id)});
}

std::string DriveSource::history_key(const SourceEntry& e) const { return drive_history_key(e.id); }

bool DriveSource::serves(std::string_view playback_uri) const {
    const auto u = parse_cloud_uri(playback_uri);
    return u && u->kind == CloudUriKind::File && u->account == root_.account;
}

std::optional<std::string> DriveSource::parent_of_file(std::string_view playback_uri) const {
    const auto u = parse_cloud_uri(playback_uri);
    if (!u || u->kind != CloudUriKind::File || u->account != root_.account) return std::nullopt;
    const auto node = ctx_->index->node(u->id);
    if (!node || node->parents.empty()) return std::nullopt;
    const std::string& parent = node->parents.front();
    if (parent == root_folder_id()) return root_str_;
    return format_cloud_uri({CloudUriKind::Folder, root_.account, parent});
}

bool DriveSource::visit_file(std::string_view playback_uri, EntryVisitor visit) {
    const auto u = parse_cloud_uri(playback_uri);
    if (!u || u->kind != CloudUriKind::File || u->account != root_.account) return false;
    // Trashed and removed files are erased from the index, so a lookup is the availability check.
    const auto node = ctx_->index->node(u->id);
    if (!node || node->kind != NodeKind::Video) return false;
    SourceEntry e = entry_for(*node);  // native points at `node`, alive for the visit
    (void)visit(e);
    return true;
}

bool DriveSource::visit_history_key(std::string_view key, EntryVisitor visit) {
    // "gdrive:<fileId>" carries no account (§6.8): any source whose account's index still
    // holds the file can play it, the same rule playlist entries follow (visit_file).
    const std::string_view id = key.starts_with("gdrive:") ? key.substr(7) : std::string_view();
    if (!is_drive_id(id)) return false;
    return visit_file(format_cloud_uri({CloudUriKind::File, root_.account, std::string(id)}), visit);
}

std::unique_ptr<RangeReader> DriveSource::open_range(std::string_view playback_uri) {
    const auto u = parse_cloud_uri(playback_uri);
    if (!u || u->account != root_.account || availability() != SourceAvailability::Ready) return nullptr;
    auto api = ctx_->api();
    if (!api) return nullptr;
    const auto n = ctx_->index->node(u->id);
    if (!n || n->size == 0) return nullptr;
    return std::make_unique<DriveRangeReader>(std::move(api), u->id, n->size);
}

std::optional<std::string> DriveSource::thumbnail_bytes(std::string_view playback_uri, uint32_t max_dim) {
    const auto u = parse_cloud_uri(playback_uri);
    if (!u || availability() != SourceAvailability::Ready) return std::nullopt;
    const auto api = ctx_->api();
    if (!api) return std::nullopt;
    auto n = ctx_->index->node(u->id);
    std::string link = n ? n->thumb : std::string();
    if (!link.empty()) {
        if (auto bytes = api->fetch_thumbnail(link, max_dim)) return std::move(*bytes);
    }
    // Links expire after a few hours (and are never cached on disk): ask for a fresh one.
    auto f = api->get_file(u->id, "thumbnailLink");
    if (!f || !f->thumbnailLink) return std::nullopt;  // not processed yet: retried later (§6.6)
    if (n) {
        n->thumb = *f->thumbnailLink;
        ctx_->index->upsert(*n);
    }
    auto bytes = api->fetch_thumbnail(*f->thumbnailLink, max_dim);
    if (!bytes) return std::nullopt;
    return std::move(*bytes);
}

std::optional<std::string> DriveSource::sidecar_cover_bytes(std::string_view playback_uri) {
    const auto u = parse_cloud_uri(playback_uri);
    if (!u || availability() != SourceAvailability::Ready) return std::nullopt;
    const auto api = ctx_->api();
    if (!api) return std::nullopt;
    const auto n = ctx_->index->node(u->id);
    if (!n || n->parents.empty()) return std::nullopt;
    const auto dot = n->name.rfind('.');
    const std::string stem = dot == std::string::npos ? n->name : n->name.substr(0, dot);
    std::string pick;
    ctx_->index->children(n->parents.front(), [&](const IndexNode& c) {
        if (c.kind != NodeKind::Image) return true;
        const auto cdot = c.name.rfind('.');
        const std::string cstem = cdot == std::string::npos ? c.name : c.name.substr(0, cdot);
        if (cstem == stem) {
            pick = c.id;
            return false;
        }
        std::string l = cstem;
        for (char& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (pick.empty() && (l == "cover" || l == "poster" || l == "folder")) pick = c.id;
        return true;
    });
    if (pick.empty()) return std::nullopt;
    auto bytes = api->fetch_url(std::format("{}/files/{}?alt=media&supportsAllDrives=true", api->endpoints().api, pick),
                                      /*auth=*/true, 8u << 20);
    if (!bytes) return std::nullopt;
    return std::move(*bytes);
}

bool DriveSource::allow_frame_grab() const {
    return remote_ready() && (!ctx_->frame_grabs_allowed || ctx_->frame_grabs_allowed());
}

// A saved account starts out Refreshing (shown as Ready) before its tokens load, so readiness
// also needs the API client.
bool DriveSource::remote_ready() const {
    return availability() == SourceAvailability::Ready && ctx_->api() != nullptr;
}

std::string DriveSource::badge_path() const {
    const auto a = ctx_->info ? ctx_->info() : std::nullopt;
    return a ? a->avatar_path.string() : std::string();
}

std::string DriveSource::tooltip() const {
    const auto a = ctx_->info ? ctx_->info() : std::nullopt;
    return a ? a->email : std::string();
}

} // namespace mpvx::cloud
