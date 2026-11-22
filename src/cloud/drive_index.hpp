#pragma once

// Per-account Drive index (docs/google-drive-spec.md §6.3, §6.4).
//
// Built from two flat paginated queries per corpus (every folder, every candidate file) and kept
// current with changes.list. The tree is computed locally from `parents`; expanding a folder or
// enumerating a root never costs an API call. Cached to $XDG_CACHE_HOME/mpvx/drive/<acct>.index.json.
//
// Readers (scanner, sidebar, folder browser) take a shared lock; sync applies pages under an
// exclusive lock, page by page, so a 100 000-item Drive shows shelves after its first page.

#include "cloud/drive_api.hpp"
#include "mpvx/library_source.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mpvx::cloud {

enum class NodeKind : uint8_t { Folder, Video, Subtitle, Image, Shortcut };

struct IndexNode {
    std::string id;
    std::string name;
    std::string mime;
    std::vector<std::string> parents;
    NodeKind kind{NodeKind::Video};
    uint64_t size{0};
    int64_t mtime_ns{0};
    std::string md5;
    std::string thumb;  // thumbnailLink (expires after a few hours; never written to the cache)
    std::optional<MediaHint> hint;
    std::string drive_id;
    std::string target;       // shortcut target id
    std::string target_mime;  // shortcut target mime
};

// Classifies a Drive file; nullopt = not indexed (junk).
[[nodiscard]] std::optional<NodeKind> classify(std::string_view name, std::string_view mime);
[[nodiscard]] std::optional<IndexNode> node_from_wire(const wire::File& f);
[[nodiscard]] int64_t parse_rfc3339_ns(std::string_view s);

// "user" (My Drive + shared with me) or "drive:<sharedDriveId>".
using Corpus = std::string;

class DriveIndex {
public:
    DriveIndex(std::string account, std::filesystem::path cache_file);

    bool load();  // false: no usable cache (full scan needed)
    bool save() const;

    // Full scan for corpora without a token, delta for the rest (§6.4: the start page token is
    // fetched before the first files.list, so changes made during the scan are replayed).
    // `on_page` fires after each applied page. Returns the number of API calls made.
    Result<int> sync(DriveApi& api, const std::set<Corpus>& corpora, const std::atomic<bool>* cancel,
                     const std::function<void()>& on_page);

    // --- Queries (shared lock) ---
    [[nodiscard]] std::string root_id() const;
    [[nodiscard]] std::optional<IndexNode> node(std::string_view id) const;
    // Children of a folder (`root` alias allowed), with shortcuts resolved to their targets
    // (cycles cut at depth 8). The visitor returns false to stop.
    void children(std::string_view folder_id, const std::function<bool(const IndexNode&)>& visit) const;
    // Files with no indexed parent and outside My Drive: "Shared with me" (flat).
    void shared_with_me(const std::function<bool(const IndexNode&)>& visit) const;
    // Ancestor chain from `id` up to (excluding) `stop_at`; nullopt if `stop_at` is not an ancestor.
    [[nodiscard]] std::optional<std::vector<std::string>> path_to(std::string_view id, std::string_view stop_at) const;
    [[nodiscard]] bool contains(std::string_view id) const;
    [[nodiscard]] bool incomplete() const;
    [[nodiscard]] bool empty() const;
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::set<Corpus> corpora_with_tokens() const;

    // Tests and delta application.
    void upsert(IndexNode n);
    void erase(std::string_view id);
    void apply_changes(const wire::ChangeList& changes);
    void set_root_id(std::string id);
    void set_token(const Corpus& c, std::string token);
    void clear();

private:
    Result<int> full_scan(DriveApi& api, const Corpus& corpus, const std::atomic<bool>* cancel,
                          const std::function<void()>& on_page);
    Result<int> delta(DriveApi& api, const Corpus& corpus, const std::atomic<bool>* cancel,
                      const std::function<void()>& on_page);
    void upsert_locked(IndexNode n);
    void erase_locked(std::string_view id);
    [[nodiscard]] std::optional<IndexNode> resolve_locked(const IndexNode& n, int depth) const;

    std::string account_;
    std::filesystem::path cache_file_;
    mutable std::shared_mutex mu_;
    std::unordered_map<std::string, IndexNode> nodes_;
    std::unordered_map<std::string, std::vector<std::string>> children_;
    std::map<Corpus, std::string> tokens_;
    std::string root_id_;
    bool incomplete_{false};
};

} // namespace mpvx::cloud
