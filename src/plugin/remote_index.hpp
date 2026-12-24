#pragma once

// The videos and folders of plugins, as mpvx last heard of them (docs/plugin-system-spec.md §9).
// Listing a folder or scanning the library reads this and asks nobody.
//
// There is one tree for each space, a name that the plugin chose; for Drive, an account. The
// plugin sends changes in pages. A page is applied completely or not at all, and applying it twice
// gives the same tree.

#include "mpvx/plugin.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::size_t kMaxNodes = 500'000;  // of one plugin
inline constexpr std::size_t kMaxNodeName = 1024;  // bytes; a longer name is cut
inline constexpr std::size_t kMaxNodeParents = 32;
inline constexpr std::size_t kMaxPageChanges = 1000;
inline constexpr int kMaxShortcuts = 8;  // from one to the next
inline constexpr std::string_view kLibraryTooLarge = "This library is too large";
inline constexpr std::string_view kPageMissing = "an earlier page of this list was refused";

enum class NodeKind : std::uint8_t { Folder, Video, Subtitle, Image };

struct Node {
    std::string id, name;
    std::vector<std::string> parents;
    NodeKind kind{NodeKind::Video};
    std::string target;  // of a shortcut: another node
    std::string tag;     // changes when the content does
    std::optional<std::uint64_t> size;
    std::optional<std::int64_t> mtime_ms;
    std::optional<double> duration;
    std::optional<std::uint32_t> width, height;
    bool thumb{false};  // source.thumbnail may have a preview
    friend bool operator==(const Node&, const Node&) = default;
};

struct Page {
    std::string space;
    bool reset{false};  // everything from here on is a new, complete list
    std::vector<Node> upsert;
    std::vector<std::string> remove;  // comes first
    std::optional<std::string> cursor;
    bool done{false};
    // About something else than the list that is being made, such as an upload that has just
    // finished. The plugin may send it at any time, also before it gets to a sync.
    [[nodiscard]] bool alone() const { return done && !reset && !cursor; }
};

class RemoteIndex {
public:
    // Without a folder, nothing is saved.
    explicit RemoteIndex(std::filesystem::path mirror_dir, std::size_t max_nodes = kMaxNodes);

    // Reads what was saved. False if a file was damaged: its space then needs a full listing.
    bool load();
    // Where to continue; nullopt = a full listing is needed.
    [[nodiscard]] std::optional<std::string> cursor(std::string_view space) const;

    // False if one is running already, or if the name isn't allowed.
    bool begin_sync(std::string_view space);
    // The plugin ended or went quiet. A rebuild that isn't complete is dropped.
    void abandon_sync(std::string_view space);
    [[nodiscard]] bool syncing(std::string_view space) const;
    // Whether a complete list was ever received.
    [[nodiscard]] bool complete(std::string_view space) const;

    struct Applied {
        bool ended{false};    // the sync, with this page
        bool changed{false};  // what the functions below answer
    };
    // A page that stands alone is also accepted without a sync if the space is complete, and never
    // ends one. Saves the tree when a page is `done`.
    // After a page of a sync that was refused, the list has a gap: its end is refused as well
    // (kPageMissing), until the plugin starts over with `reset`.
    [[nodiscard]] Result<Applied> apply(Page page);
    // The same for a page that can't even be read.
    void refuse(std::string_view space);
    // Unless it is being synced again already.
    void forget(std::string_view space);

    [[nodiscard]] std::vector<std::string> spaces() const;
    [[nodiscard]] std::optional<Node> node(std::string_view space, std::string_view id) const;
    // What a folder contains, with the content of a shortcut under the shortcut's name. `visit`
    // returns false to stop. It must not use this object.
    void children(std::string_view space, std::string_view folder, const std::function<bool(const Node&)>& visit) const;
    // From `id` up to `top`, without `top`. nullopt if `id` isn't below it.
    [[nodiscard]] std::optional<std::vector<Node>> path_to(std::string_view space, std::string_view id, std::string_view top) const;
    [[nodiscard]] std::size_t size() const;  // nodes in all spaces, with those of rebuilds

private:
    struct Tree {
        std::unordered_map<std::string, Node> nodes;
        std::unordered_map<std::string, std::vector<std::string>> children;  // by parent
        // False if that changes nothing.
        bool upsert(Node n);
        bool remove(const std::string& id);
        bool apply(const std::vector<std::string>& removed, std::vector<Node> upserted);
    };
    struct Space {
        Tree tree;
        std::optional<Tree> rebuild;  // replaces `tree` when it is complete
        std::optional<std::string> cursor;
        bool complete{false};
        bool unsaved{false};
        bool syncing{false};
        bool gap{false};  // a page of this sync was refused
        void end_sync() { syncing = gap = false; }
    };
    [[nodiscard]] const Space* find(std::string_view space) const;  // under mu_
    [[nodiscard]] std::size_t size_locked() const;
    [[nodiscard]] static const Node* resolve(const Tree& tree, const Node& n);
    [[nodiscard]] bool load_file(const std::filesystem::path& file);
    void save(std::string_view space) const;
    [[nodiscard]] std::filesystem::path file_of(std::string_view space) const;

    const std::filesystem::path dir_;
    const std::size_t max_nodes_;
    mutable std::shared_mutex mu_;
    std::map<std::string, Space, std::less<>> spaces_;
};

} // namespace mpvx::plugin
