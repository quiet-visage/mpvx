#pragma once

// Library sources (docs/google-drive-spec.md §6.2). The two-stage scanner (video-picker spec
// §10.2) asks sources for folder listings instead of calling std::filesystem directly, so local
// folders and Google Drive folders can sit side by side as library roots.
//
// A "folder" is named by a string the UI also uses: an absolute path for local folders, a
// gdrive:// URI for Drive folders. Entries handed to callbacks are valid only during the call.

#include "mpvx/compat.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace mpvx {

enum class SourceAvailability : uint8_t { Ready, Offline, NeedsSignIn, Missing };
enum class SourceIcon : uint8_t { Folder, Cloud };

// What a source knows without probing bytes (Drive's videoMediaMetadata).
struct MediaHint {
    double duration_sec{0.0};
    uint32_t width{0};
    uint32_t height{0};
};

struct SourceEntry {
    std::string_view id;           // local: the path as iterated (not canonicalized) · drive: fileId
    std::string_view name;
    bool is_dir{false};
    bool is_file{false};           // regular file (local: follows symlinks, like is_regular_file)
    bool is_symlink{false};        // local: true when the iterated entry itself is a symlink
    bool video{false};             // the source knows it is a video (Drive mimeType video/*), even
                                   // without a known extension
    // Filled by LibrarySource::fill_details (lazy, so local listings stat only candidate videos).
    uint64_t size{0};
    int64_t mtime_ns{0};
    std::string_view content_tag;  // drive: md5Checksum, else modifiedTime · local: empty
    std::optional<MediaHint> hint;
    std::string_view thumbnail_url;  // drive: thumbnailLink · local: empty
    const void* native{nullptr};     // source-private handle for fill_details
};

// pread-like random access, used by the cover probes (§6.6 tier 1).
class RangeReader {
public:
    virtual ~RangeReader() = default;
    // Reads up to out.size() bytes at `offset`. Short reads happen only at end of file.
    [[nodiscard]] virtual std::optional<std::size_t> read_at(uint64_t offset, std::span<std::byte> out) = 0;
    [[nodiscard]] virtual uint64_t size() const noexcept = 0;
};

// Local file reader over pread(2).
class FileRangeReader final : public RangeReader {
public:
    static std::unique_ptr<FileRangeReader> open(const std::filesystem::path& path);
    ~FileRangeReader() override;
    FileRangeReader(const FileRangeReader&) = delete;
    FileRangeReader& operator=(const FileRangeReader&) = delete;

    [[nodiscard]] std::optional<std::size_t> read_at(uint64_t offset, std::span<std::byte> out) override;
    [[nodiscard]] uint64_t size() const noexcept override { return size_; }

private:
    FileRangeReader(int fd, uint64_t size) : fd_(fd), size_(size) {}
    int fd_{-1};
    uint64_t size_{0};
};

// Return false from a visitor to stop the listing early.
using EntryVisitor = compat::function_ref<bool(SourceEntry&)>;

class LibrarySource {
public:
    virtual ~LibrarySource() = default;

    [[nodiscard]] virtual const std::string& root_uri() const noexcept = 0;
    [[nodiscard]] virtual std::string display_name() const = 0;  // "Videos", "My Drive", "Anime (Shared drive)"
    [[nodiscard]] virtual SourceIcon icon() const noexcept = 0;
    [[nodiscard]] virtual SourceAvailability availability() const = 0;

    // True if `folder` is this source's root or lies under it.
    [[nodiscard]] virtual bool contains(std::string_view folder) const = 0;
    // The folder above `folder`, or "" at (or above) the root.
    [[nodiscard]] virtual std::string parent_folder(std::string_view folder) const = 0;
    // Names from the root down to `folder`, with the folder string for each: the root itself
    // first. Empty if `folder` is not in this source.
    struct Crumb {
        std::string name;
        std::string folder;
    };
    [[nodiscard]] virtual std::vector<Crumb> crumbs(std::string_view folder) const = 0;

    // Direct children of `folder`. Local: symlinked entries are skipped (files and folders).
    virtual void list(std::string_view folder, EntryVisitor visit) = 0;
    // Every entry under `folder`, depth first, at most `budget` entries (folders count).
    // Local: does not descend into symlinked folders, but symlinked files are visited.
    virtual void walk(std::string_view folder, std::size_t budget, EntryVisitor visit) = 0;
    // Fills size, mtime and media hints of a file entry from list()/walk().
    virtual void fill_details(SourceEntry& e) = 0;

    [[nodiscard]] virtual std::string folder_of(const SourceEntry& e) const = 0;     // a folder entry's folder string
    [[nodiscard]] virtual std::string playback_uri(const SourceEntry& e) const = 0;  // what mpv opens
    [[nodiscard]] virtual std::string history_key(const SourceEntry& e) const = 0;   // watch-history key
    // Random access to a file named by its playback_uri, or nullptr.
    [[nodiscard]] virtual std::unique_ptr<RangeReader> open_range(std::string_view playback_uri) = 0;

    // --- Single files named by playback URI (docs/playlists-queue-spec.md §3.1, §5.6) ---
    // The folder string holding the file (as list() takes it), or nullopt if unknown.
    [[nodiscard]] virtual std::optional<std::string> parent_of_file(std::string_view playback_uri) const {
        (void)playback_uri;
        return std::nullopt;
    }
    // Visits one file as list() would (fill_details works on the entry). False if the file is
    // missing or not this source's; the visitor isn't called then.
    virtual bool visit_file(std::string_view playback_uri, EntryVisitor visit) {
        (void)playback_uri;
        (void)visit;
        return false;
    }
    // Visits the file a watch-history key names (history_key() of one of this source's
    // entries), as visit_file() would. False if the key isn't this source's or the file is gone.
    // Continue Watching is built from the history this way rather than from a bounded walk.
    virtual bool visit_history_key(std::string_view key, EntryVisitor visit) {
        (void)key;
        (void)visit;
        return false;
    }

    // --- Remote sources (docs/google-drive-spec.md §6.6, §6.7); local defaults ---
    // True if `playback_uri` is one of this source's files (routes thumbnail jobs).
    [[nodiscard]] virtual bool serves(std::string_view playback_uri) const { (void)playback_uri; return false; }
    // Tier 0: an encoded preview image from the service (Drive thumbnailLink), or nullopt.
    // `max_dim` requests Drive's =s<N> size (320 for cards, 1280 for hero stills).
    [[nodiscard]] virtual std::optional<std::string> thumbnail_bytes(
        std::string_view playback_uri, uint32_t max_dim = 320) {
        (void)playback_uri;
        (void)max_dim;
        return std::nullopt;
    }
    // Tier 1 sidecar: an encoded cover.jpg / poster.jpg / <stem>.jpg next to the file, or nullopt.
    [[nodiscard]] virtual std::optional<std::string> sidecar_cover_bytes(std::string_view playback_uri) {
        (void)playback_uri;
        return std::nullopt;
    }
    // Can the remote tiers reach the service right now? False while an account is still
    // connecting or offline: the thumbnail worker then skips the job without starting the 24 h
    // back-off, and the rescan that follows the account connecting queues it again.
    [[nodiscard]] virtual bool remote_ready() const { return true; }
    // Tier 2: may an offscreen mpv grab a frame (bandwidth, metered networks)?
    [[nodiscard]] virtual bool allow_frame_grab() const { return true; }
    // Small image drawn over the root's icon (the account avatar), or "".
    [[nodiscard]] virtual std::string badge_path() const { return {}; }
    // Tooltip for the root (the account's email), or "".
    [[nodiscard]] virtual std::string tooltip() const { return {}; }
};

class LocalSource final : public LibrarySource {
public:
    explicit LocalSource(std::filesystem::path root);

    [[nodiscard]] const std::string& root_uri() const noexcept override { return root_str_; }
    [[nodiscard]] std::string display_name() const override;
    [[nodiscard]] SourceIcon icon() const noexcept override { return SourceIcon::Folder; }
    [[nodiscard]] SourceAvailability availability() const override;
    [[nodiscard]] bool contains(std::string_view folder) const override;
    [[nodiscard]] std::string parent_folder(std::string_view folder) const override;
    [[nodiscard]] std::vector<Crumb> crumbs(std::string_view folder) const override;
    void list(std::string_view folder, EntryVisitor visit) override;
    void walk(std::string_view folder, std::size_t budget, EntryVisitor visit) override;
    void fill_details(SourceEntry& e) override;
    [[nodiscard]] std::string folder_of(const SourceEntry& e) const override { return std::string(e.id); }
    [[nodiscard]] std::string playback_uri(const SourceEntry& e) const override { return std::string(e.id); }
    [[nodiscard]] std::string history_key(const SourceEntry& e) const override;
    [[nodiscard]] std::unique_ptr<RangeReader> open_range(std::string_view playback_uri) override;
    [[nodiscard]] std::optional<std::string> parent_of_file(std::string_view playback_uri) const override;
    bool visit_file(std::string_view playback_uri, EntryVisitor visit) override;
    bool visit_history_key(std::string_view key, EntryVisitor visit) override;

private:
    std::filesystem::path root_;
    std::string root_str_;
    std::string canonical_root_;
};

// Builds a source for a gdrive:// root (installed by the cloud layer); nullptr if unavailable.
using SourceFactory = std::function<std::shared_ptr<LibrarySource>(std::string_view uri)>;

} // namespace mpvx
