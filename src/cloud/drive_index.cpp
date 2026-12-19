#include "cloud/drive_index.hpp"

#include "cloud/json.hpp"
#include "fs_util.hpp"
#include "mpvx/media_meta.hpp"

#include <charconv>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>

namespace mpvx::cloud {

namespace wire {
struct IndexNodeRecord {
    std::string id;
    std::string name;
    std::optional<std::string> mime;
    std::vector<std::string> parents;
    int64_t kind{0};
    uint64_t size{0};
    int64_t mtime_ns{0};
    std::optional<std::string> md5;
    std::optional<double> dur;
    std::optional<int64_t> w;
    std::optional<int64_t> h;
    std::optional<std::string> drive_id;
    std::optional<std::string> target;
    std::optional<std::string> target_mime;
};
struct IndexFile {
    int64_t version{0};
    std::string account;
    std::string root_id;
    std::map<std::string, std::string> start_page_tokens;
    std::vector<IndexNodeRecord> nodes;
};
} // namespace wire

namespace {

constexpr int64_t kIndexVersion = 1;

bool ext_is(std::string_view name, std::initializer_list<std::string_view> exts) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos) return false;
    std::string ext(name.substr(dot));
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return std::ranges::find(exts, std::string_view(ext)) != exts.end();
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

int64_t parse_rfc3339_ns(std::string_view s) {
    // 2024-05-01T12:34:56.789Z
    if (s.size() < 20) return 0;
    auto num = [&](std::size_t off, std::size_t len) {
        int v = 0;
        std::from_chars(s.data() + off, s.data() + off + len, v);
        return v;
    };
    std::tm tm{};
    tm.tm_year = num(0, 4) - 1900;
    tm.tm_mon = num(5, 2) - 1;
    tm.tm_mday = num(8, 2);
    tm.tm_hour = num(11, 2);
    tm.tm_min = num(14, 2);
    tm.tm_sec = num(17, 2);
    const int64_t secs = static_cast<int64_t>(timegm(&tm));
    int64_t frac_ns = 0;
    if (s.size() > 20 && s[19] == '.') {
        int64_t scale = 100'000'000;
        for (std::size_t i = 20; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && scale > 0; ++i) {
            frac_ns += (s[i] - '0') * scale;
            scale /= 10;
        }
    }
    return secs * 1'000'000'000 + frac_ns;
}

std::optional<NodeKind> classify(std::string_view name, std::string_view mime) {
    if (mime == kFolderMime) return NodeKind::Folder;
    if (mime == kShortcutMime) return NodeKind::Shortcut;
    // Drive often labels .mkv and friends application/octet-stream: the extension decides (§6.3).
    if (is_supported_video_extension(name) || mime.starts_with("video/")) return NodeKind::Video;
    if (ext_is(name, {".srt", ".ass", ".ssa", ".vtt", ".sub"})) return NodeKind::Subtitle;
    if (mime.starts_with("image/") || ext_is(name, {".jpg", ".jpeg", ".png", ".webp"})) {
        const std::string l = lower(name);
        if (l.starts_with("cover.") || l.starts_with("poster.") || l.starts_with("folder.") ||
            ext_is(name, {".jpg", ".jpeg", ".png", ".webp"})) {
            return NodeKind::Image;
        }
    }
    return std::nullopt;
}

std::optional<IndexNode> node_from_wire(const wire::File& f) {
    if (!is_drive_id(f.id) || !f.name) return std::nullopt;
    const std::string mime = f.mimeType.value_or("");
    auto kind = classify(*f.name, mime);
    if (!kind) return std::nullopt;
    IndexNode n;
    n.id = f.id;
    n.name = *f.name;
    n.mime = mime;
    n.kind = *kind;
    if (f.parents) n.parents = *f.parents;
    if (f.size) n.size = parse_u64(*f.size).value_or(0);
    if (f.modifiedTime) n.mtime_ns = parse_rfc3339_ns(*f.modifiedTime);
    n.md5 = f.md5Checksum.value_or("");
    n.thumb = f.thumbnailLink.value_or("");
    n.drive_id = f.driveId.value_or("");
    if (f.videoMediaMetadata) {
        MediaHint h;
        if (f.videoMediaMetadata->durationMillis) {
            h.duration_sec = static_cast<double>(parse_u64(*f.videoMediaMetadata->durationMillis).value_or(0)) / 1000.0;
        }
        h.width = static_cast<uint32_t>(f.videoMediaMetadata->width.value_or(0));
        h.height = static_cast<uint32_t>(f.videoMediaMetadata->height.value_or(0));
        if (h.duration_sec > 0 || h.width > 0) n.hint = h;
    }
    if (f.shortcutDetails) {
        n.target = f.shortcutDetails->targetId;
        n.target_mime = f.shortcutDetails->targetMimeType.value_or("");
        if (!is_drive_id(n.target)) return std::nullopt;
    }
    return n;
}

DriveIndex::DriveIndex(std::string account, std::filesystem::path cache_file)
    : account_(std::move(account)), cache_file_(std::move(cache_file)) {}

bool DriveIndex::load() {
    std::ifstream in(cache_file_, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    auto f = json::read<wire::IndexFile>(ss.str());
    // Any parse or version error means a full rescan; it's only a cache.
    if (!f || f->version != kIndexVersion || f->account != account_) return false;
    std::unique_lock lock(mu_);
    nodes_.clear();
    children_.clear();
    root_id_ = f->root_id;
    tokens_ = f->start_page_tokens;
    for (auto& r : f->nodes) {
        if (!is_drive_id(r.id) || r.kind < 0 || r.kind > 4) continue;
        IndexNode n;
        n.id = std::move(r.id);
        n.name = std::move(r.name);
        n.mime = r.mime.value_or("");
        n.parents = std::move(r.parents);
        n.kind = static_cast<NodeKind>(r.kind);
        n.size = r.size;
        n.mtime_ns = r.mtime_ns;
        n.md5 = r.md5.value_or("");
        if (r.dur || r.w) n.hint = MediaHint{r.dur.value_or(0), static_cast<uint32_t>(r.w.value_or(0)), static_cast<uint32_t>(r.h.value_or(0))};
        n.drive_id = r.drive_id.value_or("");
        n.target = r.target.value_or("");
        n.target_mime = r.target_mime.value_or("");
        upsert_locked(std::move(n));
    }
    return true;
}

bool DriveIndex::save() const {
    wire::IndexFile f;
    {
        std::shared_lock lock(mu_);
        f.version = kIndexVersion;
        f.account = account_;
        f.root_id = root_id_;
        f.start_page_tokens = tokens_;  // saved together with the nodes they describe (§6.4)
        f.nodes.reserve(nodes_.size());
        for (const auto& [id, n] : nodes_) {
            wire::IndexNodeRecord r;
            r.id = n.id;
            r.name = n.name;
            if (!n.mime.empty()) r.mime = n.mime;
            r.parents = n.parents;
            r.kind = static_cast<int64_t>(n.kind);
            r.size = n.size;
            r.mtime_ns = n.mtime_ns;
            if (!n.md5.empty()) r.md5 = n.md5;
            if (n.hint) {
                r.dur = n.hint->duration_sec;
                r.w = n.hint->width;
                r.h = n.hint->height;
            }
            if (!n.drive_id.empty()) r.drive_id = n.drive_id;
            if (!n.target.empty()) r.target = n.target;
            if (!n.target_mime.empty()) r.target_mime = n.target_mime;
            f.nodes.push_back(std::move(r));
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(cache_file_.parent_path(), ec);
    return write_file_atomic(cache_file_, json::write(f), /*durable=*/false);
}

void DriveIndex::upsert_locked(IndexNode n) {
    if (auto it = nodes_.find(n.id); it != nodes_.end()) {
        for (const auto& p : it->second.parents) std::erase(children_[p], n.id);
        if (n.thumb.empty()) n.thumb = std::move(it->second.thumb);
    }
    for (const auto& p : n.parents) children_[p].push_back(n.id);
    nodes_[n.id] = std::move(n);
}

void DriveIndex::erase_locked(std::string_view id) {
    auto it = nodes_.find(std::string(id));
    if (it == nodes_.end()) return;
    for (const auto& p : it->second.parents) std::erase(children_[p], it->first);
    nodes_.erase(it);
}

void DriveIndex::upsert(IndexNode n) {
    std::unique_lock lock(mu_);
    upsert_locked(std::move(n));
}

void DriveIndex::erase(std::string_view id) {
    std::unique_lock lock(mu_);
    erase_locked(id);
}

void DriveIndex::set_root_id(std::string id) {
    std::unique_lock lock(mu_);
    root_id_ = std::move(id);
}

void DriveIndex::set_token(const Corpus& c, std::string token) {
    std::unique_lock lock(mu_);
    tokens_[c] = std::move(token);
}

void DriveIndex::clear() {
    std::unique_lock lock(mu_);
    nodes_.clear();
    children_.clear();
    tokens_.clear();
    root_id_.clear();
}

void DriveIndex::apply_changes(const wire::ChangeList& changes) {
    std::unique_lock lock(mu_);
    for (const auto& c : changes.changes) {
        const std::string id = c.fileId.value_or(c.file ? c.file->id : std::string());
        if (id.empty()) continue;
        if (c.removed.value_or(false) || (c.file && c.file->trashed.value_or(false))) {
            erase_locked(id);
            continue;
        }
        if (!c.file) continue;
        if (auto n = node_from_wire(*c.file)) {
            upsert_locked(std::move(*n));  // folders re-parent their whole subtree implicitly
        } else {
            erase_locked(id);  // no longer a candidate (renamed to junk, mime changed)
        }
    }
}

std::string DriveIndex::root_id() const {
    std::shared_lock lock(mu_);
    return root_id_;
}

std::optional<IndexNode> DriveIndex::node(std::string_view id) const {
    std::shared_lock lock(mu_);
    if (auto it = nodes_.find(std::string(id)); it != nodes_.end()) return it->second;
    return std::nullopt;
}

bool DriveIndex::contains(std::string_view id) const {
    std::shared_lock lock(mu_);
    return nodes_.contains(std::string(id));
}

bool DriveIndex::incomplete() const {
    std::shared_lock lock(mu_);
    return incomplete_;
}

bool DriveIndex::empty() const {
    std::shared_lock lock(mu_);
    return nodes_.empty();
}

std::size_t DriveIndex::size() const {
    std::shared_lock lock(mu_);
    return nodes_.size();
}

std::set<Corpus> DriveIndex::corpora_with_tokens() const {
    std::shared_lock lock(mu_);
    std::set<Corpus> out;
    for (const auto& [c, t] : tokens_) out.insert(c);
    return out;
}

std::optional<IndexNode> DriveIndex::resolve_locked(const IndexNode& n, int depth) const {
    if (n.kind != NodeKind::Shortcut) return n;
    if (depth >= 8) return std::nullopt;  // shortcut cycles are cut at depth 8
    auto it = nodes_.find(n.target);
    if (it == nodes_.end()) return std::nullopt;  // target outside the indexed corpora
    auto t = resolve_locked(it->second, depth + 1);
    if (!t) return std::nullopt;
    t->name = n.name;  // shown under the shortcut's own name and location
    return std::move(*t);
}

void DriveIndex::children(std::string_view folder_id, const std::function<bool(const IndexNode&)>& visit) const {
    std::shared_lock lock(mu_);
    const std::string key = folder_id == "root" ? root_id_ : std::string(folder_id);
    auto it = children_.find(key);
    if (it == children_.end()) return;
    for (const std::string& cid : it->second) {
        auto n = nodes_.find(cid);
        if (n == nodes_.end()) continue;
        auto r = resolve_locked(n->second, 0);
        if (r && !visit(*r)) return;
    }
}

void DriveIndex::shared_with_me(const std::function<bool(const IndexNode&)>& visit) const {
    std::shared_lock lock(mu_);
    for (const auto& [id, n] : nodes_) {
        if (n.kind == NodeKind::Folder || !n.drive_id.empty()) continue;
        // Shared items arrive without parents, or with parents mpvx can't see.
        const bool orphan = std::ranges::none_of(n.parents, [&](const std::string& p) { return p == root_id_ || nodes_.contains(p); });
        if (!orphan) continue;
        auto r = resolve_locked(n, 0);
        if (r && !visit(*r)) return;
    }
}

std::optional<std::vector<std::string>> DriveIndex::path_to(std::string_view id, std::string_view stop_at) const {
    std::shared_lock lock(mu_);
    const std::string stop = stop_at == "root" ? root_id_ : std::string(stop_at);
    std::vector<std::string> chain;
    std::string cur(id);
    for (int depth = 0; depth < 64; ++depth) {
        if (cur == stop) return chain;
        auto it = nodes_.find(cur);
        if (it == nodes_.end() || it->second.parents.empty()) return std::nullopt;
        chain.push_back(cur);
        cur = it->second.parents.front();
    }
    return std::nullopt;
}

Result<int> DriveIndex::full_scan(DriveApi& api, const Corpus& corpus, const std::atomic<bool>* cancel,
                                  const std::function<void()>& on_page) {
    int calls = 0;
    const std::string drive_id = corpus.starts_with("drive:") ? corpus.substr(6) : std::string();
    // Token first, so changes during the scan are replayed by the next delta (§6.4).
    auto token = api.start_page_token(drive_id);
    ++calls;
    if (!token) return std::unexpected(token.error());
    if (drive_id.empty()) {
        auto root = api.get_file("root", "id");
        ++calls;
        if (!root) return std::unexpected(root.error());
        set_root_id(root->id);
    }
    static constexpr std::string_view kFolderQ = "mimeType = 'application/vnd.google-apps.folder' and trashed = false";
    static constexpr std::string_view kCandidateQ =
        "(mimeType contains 'video/' or mimeType = 'application/octet-stream' or "
        "mimeType = 'application/vnd.google-apps.shortcut' or mimeType contains 'text/' or "
        "mimeType = 'application/x-subrip' or (mimeType contains 'image/' and (name contains 'cover' or "
        "name contains 'poster' or name contains 'folder'))) and trashed = false";
    for (const bool folders : {true, false}) {
        ListQuery q;
        q.q = std::string(folders ? kFolderQ : kCandidateQ);
        q.fields = folders ? "nextPageToken,incompleteSearch,files(id,name,mimeType,parents,driveId)"
                           : std::format("nextPageToken,incompleteSearch,files({})", kCandidateFields);
        if (!drive_id.empty()) {
            q.corpora = "drive";
            q.drive_id = drive_id;
        }
        do {
            if (cancel && cancel->load()) return fail(ErrorCode::Cancelled, "Cancelled.");
            auto page = api.list(q);
            ++calls;
            if (!page) return std::unexpected(page.error());
            {
                std::unique_lock lock(mu_);
                if (page->incompleteSearch.value_or(false)) incomplete_ = true;
                for (const auto& f : page->files) {
                    if (auto n = node_from_wire(f)) upsert_locked(std::move(*n));
                }
            }
            if (on_page) on_page();
            q.page_token = page->nextPageToken.value_or("");
        } while (!q.page_token.empty());
    }
    set_token(corpus, *token);
    return calls;
}

Result<int> DriveIndex::delta(DriveApi& api, const Corpus& corpus, const std::atomic<bool>* cancel,
                              const std::function<void()>& on_page) {
    std::string token;
    {
        std::shared_lock lock(mu_);
        token = tokens_.at(corpus);
    }
    const std::string drive_id = corpus.starts_with("drive:") ? corpus.substr(6) : std::string();
    int calls = 0;
    bool changed = false;
    while (true) {
        if (cancel && cancel->load()) return fail(ErrorCode::Cancelled, "Cancelled.");
        auto page = api.changes(token, drive_id);
        ++calls;
        if (!page) {
            // An expired token (rare) means a fresh full scan.
            if (page.error().http_status == 410 || page.error().http_status == 400) {
                std::unique_lock lock(mu_);
                tokens_.erase(corpus);
            }
            return std::unexpected(page.error());
        }
        if (!page->changes.empty()) {
            apply_changes(*page);
            changed = true;
        }
        if (page->newStartPageToken) {
            set_token(corpus, *page->newStartPageToken);
            break;
        }
        if (!page->nextPageToken) break;
        token = *page->nextPageToken;
    }
    if (changed && on_page) on_page();
    return calls;
}

Result<int> DriveIndex::sync(DriveApi& api, const std::set<Corpus>& corpora, const std::atomic<bool>* cancel,
                             const std::function<void()>& on_page) {
    int calls = 0;
    for (const Corpus& c : corpora) {
        bool have_token = false;
        {
            std::shared_lock lock(mu_);
            have_token = tokens_.contains(c);
        }
        auto r = have_token ? delta(api, c, cancel, on_page) : full_scan(api, c, cancel, on_page);
        if (!r && have_token && !corpora_with_tokens().contains(c)) r = full_scan(api, c, cancel, on_page);
        if (!r) return r;
        calls += *r;
    }
    (void)save();
    return calls;
}

} // namespace mpvx::cloud
