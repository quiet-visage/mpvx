#pragma once

#include "mpvx/core.hpp"
#include "mpvx/file_dialog.hpp"
#include "mpvx/library_source.hpp"
#include "mpvx/media_meta.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/queue.hpp"
#include "mpvx/watch_history.hpp"

#include <slint.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct mpv_node;
struct mpv_handle;

namespace mpvx {

inline constexpr uint32_t kThumbnailWidth = 320;
inline constexpr uint32_t kThumbnailHeight = 180;
inline constexpr size_t kL1PixelCacheCapacity = 128;
inline constexpr size_t kViewportLifoCapacity = 64;
inline constexpr size_t kShelfPreviewCap = 20;
inline constexpr size_t kShelfTraversalBudget = 500;
inline constexpr size_t kContinueWatchingHomeCap = 20;
inline constexpr size_t kHistoryViewLimit = 500;
// Search (docs/video-picker-ui-spec.md §8.5): entries listed per query (folders count), and
// the most videos / folders a result view shows, best matches first.
inline constexpr size_t kSearchTraversalBudget = 20000;
inline constexpr size_t kSearchVideoCap = 500;
inline constexpr size_t kSearchFolderCap = 24;

// MediaIndexRecord::flags bit assignments (bits 8..15 hold VideoCodec in media_meta.hpp).
inline constexpr uint32_t kIndexFlagHasThumb = 1u << 0;
inline constexpr uint32_t kIndexFlagArtworkCover = 1u << 1;
inline constexpr uint32_t kIndexFlagPlaybackFrame = 1u << 2;

enum class LibraryNavKind : uint8_t {
    Home,
    ContinueWatching,
    History,   // All watched + in-progress items, sorted by last_watched_at desc (watch-history spec §6.1)
    Recent,    // Newest files by mtime_ns desc (sidebar label: "Recently Added")
    Folder,
    Playlist,  // current folder = playlist id (docs/playlists-queue-spec.md §5.6)
};

// Breadcrumb path of a playlist view's own crumb ("playlist:<id>").
inline constexpr std::string_view kPlaylistCrumbPrefix = "playlist:";

enum class LibrarySortMode : uint8_t {
    Name,
    Recent,
    Progress,
};

struct StringSlice {
    uint32_t offset{0};
    uint32_t length{0};
};

struct StringArena {
    std::vector<char> buffer;

    [[nodiscard]] StringSlice intern(std::string_view sv) {
        const auto off = static_cast<uint32_t>(buffer.size());
        buffer.insert(buffer.end(), sv.begin(), sv.end());
        return StringSlice{off, static_cast<uint32_t>(sv.size())};
    }

    [[nodiscard]] std::string_view view(StringSlice s) const noexcept {
        if (s.length == 0 || static_cast<size_t>(s.offset) + s.length > buffer.size()) {
            return {};
        }
        return std::string_view(buffer.data() + s.offset, s.length);
    }
};

struct ScannedVideoItem {
    uint64_t cache_key{0};
    StringSlice id_hex;
    StringSlice path;
    StringSlice title;
    StringSlice subtitle;
    StringSlice duration_text;
    double duration_sec{0.0};
    double position_sec{0.0};
    float progress{0.0f};
    bool resumable{false};
    bool watched{false};
    int64_t mtime_ns{0};
    uint64_t file_size{0};
    int64_t last_watched_at{0};
    // Glass library metadata (docs/glass-visual-language-ui-spec.md §6.1, §10.3, §10.4).
    StringSlice episode_line;   // hero: "S02E05 · Home", or empty
    StringSlice episode_code;   // card subline: "S02E05", or empty
    StringSlice raw_name;       // original filename: tooltip / accessible description
    StringSlice res_label;      // "4K", "1080p", ... (probe, else filename hint)
    StringSlice codec_label;    // "HEVC", "H.264", ... (probe, else filename hint)
    uint32_t ambient_rgba{0};   // packed, see media_meta.hpp
    // Playlist views (docs/playlists-queue-spec.md §5.6): the entry this card shows (a playlist
    // can hold a video twice, so the cache key isn't unique there), and whether its file is gone.
    StringSlice entry_id;
    bool unavailable{false};
    StringSlice unavailable_reason;
    // Fuzzy search score (mpvx/fuzzy.hpp); 0 without a query. Search results sort by it.
    int32_t match_score{0};
};

struct ScannedFolderNode {
    StringSlice path;
    StringSlice name;
    int depth{1};
    bool has_children{false};
    bool expanded{false};
    bool selected{false};
    // Multi-root sidebars list the roots themselves at depth 1 (docs/google-drive-spec.md §6.7).
    bool is_root{false};
    SourceIcon icon{SourceIcon::Folder};
    SourceAvailability availability{SourceAvailability::Ready};
    StringSlice badge{};    // account avatar file for Drive roots
    StringSlice tooltip{};  // account email for Drive roots
};

struct ScannedShelf {
    StringSlice folder_path;
    StringSlice title;
    int total_count{0};
    std::vector<ScannedVideoItem> items;
};

struct LibraryViewSnapshot {
    uint64_t epoch{0};
    bool shelves_complete{false};
    LibraryNavKind nav_kind{LibraryNavKind::Home};
    LibrarySortMode sort_mode{LibrarySortMode::Name};
    StringArena arena;
    StringSlice root_path;            // Home's folder: the single root, or "" with several roots
    StringSlice current_folder_path;
    std::vector<StringSlice> breadcrumbs;
    std::vector<StringSlice> breadcrumb_paths;
    std::vector<ScannedFolderNode> sidebar_folders;
    std::vector<ScannedVideoItem> continue_watching;
    std::vector<ScannedVideoItem> direct_videos;
    std::vector<ScannedShelf> shelves;
    // The search filter this snapshot was built with: queue building applies the filter that
    // is on screen, not one typed since (docs/playlists-queue-spec.md §3.1, R4).
    StringSlice search_query;
};

// A queue the picker can't build from its snapshot (docs/playlists-queue-spec.md §3.1.1).
struct QueueQuery {
    enum class Kind : uint8_t {
        Siblings,     // `path` is a playback path: its folder's videos (non-recursive)
        ShelfFolder,  // `path` is a folder: the shelf's recursive walk (kShelfTraversalBudget)
    };
    Kind kind{Kind::Siblings};
    std::string path;
    LibrarySortMode sort{LibrarySortMode::Name};
    std::string search;
};

struct QueueResolution {
    std::vector<QueueItem> items;  // in display order; empty if the folder couldn't be listed
    std::string folder;            // the folder listed
    std::string folder_name;       // its display name ("" if unknown)
};

struct ThumbnailUpdate {
    uint64_t epoch{0};
    uint64_t cache_key{0};
    std::string id_hex;
    std::string path;
    double duration_sec{0.0};
    std::string duration_text;
    bool has_pixels{false};
    slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels;
    // Filled from the media index when known (badges and ambient arrive with the thumbnail).
    uint32_t width{0};
    uint32_t height{0};
    VideoCodec codec{VideoCodec::Unknown};
    uint32_t ambient_rgba{0};
    // 32×18 spatial ambient bleed (glass spec §6), computed on the worker only.
    bool has_bleed{false};
    slint::SharedPixelBuffer<slint::Rgba8Pixel> bleed{};
    // True when a playback-captured thumbnail was reverted (evicts cached_images_ on GUI thread).
    bool invalidated{false};
};

struct alignas(8) MediaIndexHeader {
    uint32_t magic{0x5856504D}; // "MPVX"
    uint32_t version{1};
    uint64_t entry_count{0};
    uint64_t payload_crc64{0};
};
static_assert(sizeof(MediaIndexHeader) == 24);

struct alignas(8) MediaIndexRecord {
    uint64_t cache_key{0};
    double duration_sec{0.0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t flags{0}; // Bit 0: has_thumbnail_on_disk
    uint32_t reserved{0};
};
static_assert(sizeof(MediaIndexRecord) == 32);

struct alignas(4) MpxtHeader {
    uint32_t magic{0x5458504D}; // "MPXT"
    uint32_t width{kThumbnailWidth};
    uint32_t height{kThumbnailHeight};
    uint32_t format{4}; // 4 = RGBA8 (v4: direct EBML/ISOBMFF cover + sidecar + single-pass 10% fallback)
};
static_assert(sizeof(MpxtHeader) == 16);

// ============================================================================
// Pure, Zero-Allocation & Deterministic Helpers
// ============================================================================

[[nodiscard]] constexpr uint64_t compute_media_cache_key(
    std::string_view canonical_path,
    int64_t mtime_ns,
    uint64_t file_size) noexcept
{
    uint64_t h = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    for (char ch : canonical_path) {
        const auto c = static_cast<unsigned char>(ch);
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    h ^= static_cast<uint64_t>(mtime_ns) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= file_size + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

[[nodiscard]] std::string format_cache_key_hex(uint64_t key);
[[nodiscard]] std::optional<uint64_t> parse_cache_key_hex(std::string_view hex) noexcept;

[[nodiscard]] constexpr uint64_t pack_ext_lower(std::string_view ext) noexcept {
    if (ext.empty() || ext.size() > 8) {
        return 0;
    }
    uint64_t packed = 0;
    for (size_t i = 0; i < ext.size(); ++i) {
        auto c = static_cast<unsigned char>(ext[i]);
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<unsigned char>(c | 0x20);
        }
        packed |= (static_cast<uint64_t>(c) << (i * 8));
    }
    return packed;
}

[[nodiscard]] constexpr bool is_supported_video_extension(std::string_view filename) noexcept {
    const auto dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return false;
    }
    switch (pack_ext_lower(filename.substr(dot))) {
        case pack_ext_lower(".mp4"):
        case pack_ext_lower(".mkv"):
        case pack_ext_lower(".webm"):
        case pack_ext_lower(".mov"):
        case pack_ext_lower(".avi"):
        case pack_ext_lower(".m4v"):
        case pack_ext_lower(".ts"):
        case pack_ext_lower(".flv"):
        case pack_ext_lower(".wmv"):
            return true;
        default:
            return false;
    }
}

// Directory resolvers. Defined per platform: src/platform/linux/paths_xdg.cpp reads the XDG
// environment; src/platform/android/paths_context.cpp maps them to app-private directories.
[[nodiscard]] std::filesystem::path resolve_xdg_videos_dir(
    std::string_view env_xdg_videos = {},
    std::string_view user_dirs_content = {},
    std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_state_dir(std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_cache_dir(std::string_view home_dir = {});
[[nodiscard]] std::filesystem::path resolve_xdg_config_dir(std::string_view home_dir = {});
// $XDG_DATA_HOME/mpvx, default ~/.local/share/mpvx: user data such as playlists
// (docs/playlists-queue-spec.md §5.2).
[[nodiscard]] std::filesystem::path resolve_xdg_data_dir(std::string_view home_dir = {});

[[nodiscard]] StringSlice normalize_video_title_to(std::string_view filename, StringArena& arena);
[[nodiscard]] std::string normalize_video_title(std::string_view filename);

[[nodiscard]] StringSlice format_video_subtitle_to(
    const WatchHistoryEntry& watch,
    std::string_view ext_upper,
    uint64_t file_size_bytes,
    StringArena& arena,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy);
[[nodiscard]] std::string format_video_subtitle(
    const WatchHistoryEntry& watch,
    std::string_view ext_upper,
    uint64_t file_size_bytes,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy);

struct VideoTrackProbeResult {
    int embedded_thumb_vid{-1};
    int primary_video_vid{-1};
    int selected_vid{-1};
    uint32_t primary_width{0};
    uint32_t primary_height{0};
    VideoCodec primary_codec{VideoCodec::Unknown};
};

struct ContainerProbeResult {
    bool parsed{false};
    bool has_embedded_cover{false};
    double duration_sec{0.0};
    uint32_t width{0};
    uint32_t height{0};
    VideoCodec codec{VideoCodec::Unknown};
    std::string cover_format;
    std::vector<uint8_t> cover_data;
};

[[nodiscard]] VideoTrackProbeResult inspect_track_list_for_thumbnail(const mpv_node& root) noexcept;
[[nodiscard]] ContainerProbeResult probe_container_for_thumbnail(const std::filesystem::path& path);
[[nodiscard]] ContainerProbeResult probe_container_for_thumbnail(RangeReader& reader);
[[nodiscard]] slint::SharedPixelBuffer<slint::Rgba8Pixel> resize_cover_rgba8(
    const slint::SharedPixelBuffer<slint::Rgba8Pixel>& src,
    uint32_t dst_w = kThumbnailWidth,
    uint32_t dst_h = kThumbnailHeight);
[[nodiscard]] std::optional<slint::SharedPixelBuffer<slint::Rgba8Pixel>> decode_and_resize_cover_image(
    std::span<const uint8_t> encoded_bytes,
    std::string_view format_hint = {},
    uint32_t dst_w = kThumbnailWidth,
    uint32_t dst_h = kThumbnailHeight);

// Hero still (docs/glass-visual-language-ui-spec.md §9.2): 2.39:1, left and bottom edges
// feathered into alpha (the stage is full-bleed top and right), <id>.mpxh.
inline constexpr uint32_t kHeroStillWidth = 1280;
inline constexpr uint32_t kHeroStillHeight = 536;
inline constexpr uint32_t kHeroStillFormat = 7;  // 5, 6: earlier stage treatments, ignored
// Crops `src` to 2.39:1 at hero size and feathers its left and bottom edges.
[[nodiscard]] slint::SharedPixelBuffer<slint::Rgba8Pixel> make_hero_still(
    const slint::SharedPixelBuffer<slint::Rgba8Pixel>& src,
    uint32_t dst_w = kHeroStillWidth,
    uint32_t dst_h = kHeroStillHeight);

[[nodiscard]] std::vector<MediaIndexRecord>
read_media_index_file(const std::filesystem::path& path);
[[nodiscard]] bool write_media_index_file_atomic(
    const std::filesystem::path& path,
    const std::vector<MediaIndexRecord>& records);

[[nodiscard]] std::optional<slint::SharedPixelBuffer<slint::Rgba8Pixel>>
read_mpxt_thumbnail(const std::filesystem::path& path);
[[nodiscard]] bool write_mpxt_thumbnail_atomic(
    const std::filesystem::path& path,
    const slint::SharedPixelBuffer<slint::Rgba8Pixel>& buffer);

// ============================================================================
// Two-Tier LIFO Viewport + FIFO Background Thumbnail Scheduler
// ============================================================================

struct ThumbnailJob {
    uint64_t epoch{0};
    uint64_t cache_key{0};
    std::string id_hex;
    std::string path;
    bool viewport{false};  // asked for by a visible card (Drive frame grabs only run for these, §6.6)
    bool grab_only{false}; // Drive: tiers 0-1 already failed; waiting only for the frame-grab slot
};

class ThumbnailScheduler {
public:
    explicit ThumbnailScheduler(size_t lifo_capacity = kViewportLifoCapacity);

    void reset_for_epoch();
    // A key still waiting in the background queue is promoted to the viewport queue. A key that is
    // already running or done is remembered as wanted by a visible card (take_viewport_interest).
    bool push_viewport(ThumbnailJob job);
    bool push_background(ThumbnailJob job);
    [[nodiscard]] std::optional<ThumbnailJob> pop_next(uint64_t current_epoch);
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] size_t pending_count() const noexcept;

    // Drive: a background job that needs a frame grab asks whether a visible card wanted it
    // meanwhile. If not, the key is forgotten so the card's next request queues it again.
    bool take_viewport_interest(uint64_t cache_key);
    // Drive frame grabs run one at a time. A job that finds the slot busy waits here (not in the
    // queues, so idle workers don't spin on it) until release_deferred_grabs() requeues it.
    void defer_grab(ThumbnailJob job);
    // Requeued through the viewport queue's capacity limit (overflow goes to the background queue).
    size_t release_deferred_grabs();
    // Forgets a key whose job ended without a result that should stick (e.g. its Drive account
    // wasn't ready yet), so a card's next request queues it again in the same epoch.
    void release_key(uint64_t cache_key);

private:
    // Pushes onto the viewport LIFO, evicting its oldest entry to the background FIFO when full.
    void push_lifo_bounded(ThumbnailJob job);

    size_t lifo_capacity_;
    std::deque<ThumbnailJob> viewport_lifo_;
    std::deque<ThumbnailJob> background_fifo_;
    std::deque<ThumbnailJob> deferred_grabs_;
    std::unordered_set<uint64_t> active_or_done_keys_;
    std::unordered_set<uint64_t> viewport_wanted_;
};

// ============================================================================
// LibraryService (Background Scanner, Cache & Thumbnail Pool)
// ============================================================================

struct LibraryServiceCallbacks {
    std::function<void(std::shared_ptr<const LibraryViewSnapshot>)> on_snapshot;
    std::function<void(std::vector<ThumbnailUpdate>)> on_thumbnail_updates;
    std::function<void()> on_schedule_ui_flush;
    // Hero still ready (worker thread). Carries the cache key it was requested for.
    std::function<void(uint64_t cache_key, slint::SharedPixelBuffer<slint::Rgba8Pixel>)> on_hero_still;
};

class LibraryService {
public:
    LibraryService();
    ~LibraryService();

    LibraryService(const LibraryService&) = delete;
    LibraryService& operator=(const LibraryService&) = delete;

    // `roots`: library root URIs (absolute paths, gdrive://…); empty uses the XDG Videos folder.
    void initialize(
        LibraryServiceCallbacks callbacks,
        std::vector<std::string> roots = {},
        std::optional<std::filesystem::path> state_dir_override = std::nullopt,
        std::optional<std::filesystem::path> cache_dir_override = std::nullopt,
        bool enable_thumb_workers = true);
    void shutdown();

    // GUI-thread-safe non-blocking commands (T0 -> T3/T4)
    void navigate(LibraryNavKind kind, std::string folder_path = {});
    void set_search_query(std::string query);
    void set_sort_mode(LibrarySortMode mode);
    void toggle_folder_expanded(std::string folder_path);
    void navigate_up();
    void request_refresh();

    void request_thumbnail(std::string_view cache_key_hex, std::string_view path);
    // Hero still for the Up Next candidate (§9.2). Single slot: a newer request replaces a
    // pending one. Keyed by cache_key, not the navigation epoch, so a quick round trip through
    // another folder does not cancel it (§14 E4).
    void request_hero_still(uint64_t cache_key, std::string id_hex, std::string path);
    // Builds a queue list on the scanner thread, ahead of any pending scan, and calls `done`
    // there (wrap it in slint::invoke_from_event_loop). Not cancelled by navigation: the
    // caller checks its queue generation (§3.1.1).
    void resolve_queue(QueueQuery query, std::function<void(QueueResolution)> done);
    // Source of playlist views (LibraryNavKind::Playlist). Set before initialize().
    void set_playlist_reader(std::shared_ptr<const PlaylistReader> reader);

    void set_watch_history_config(WatchHistoryConfig cfg);
    [[nodiscard]] WatchHistoryConfig watch_history_config() const;
    [[nodiscard]] WatchHistoryStats watch_history_stats() const;
    [[nodiscard]] uint64_t history_clear_epoch() const noexcept;
    [[nodiscard]] bool history_load_failed() const noexcept;

    void record_playback_progress(
        std::string_view path,
        double position_sec,
        double duration_sec,
        bool force_flush = false,
        bool key_is_canonical = false);
    // Authoritative EOF completion (watch-history spec §3.3).
    void record_playback_completed(
        std::string_view path,
        double duration_sec,
        std::string_view canonical_key = {});
    // Persists a live-rendered playback frame as the item's thumbnail (.mpxt) and hero still
    // (.mpxh), updating L1 cache and pushing UI updates off the GUI thread.
    void save_playback_frame(
        std::string_view path,
        slint::SharedPixelBuffer<slint::Rgba8Pixel> frame);
    void mark_watched(std::string_view path, bool watched);
    void remove_watch_entry(std::string_view path);
    // Removes missing local file entries on T3; `on_done` runs on T3 with removed count.
    void prune_missing_watch_history(std::function<void(std::size_t)> on_done);
    [[nodiscard]] std::optional<WatchHistoryEntry> get_watch_entry(std::string_view path) const;

    void open_external_folder_dialog(std::function<void(DialogResult)> on_finished);
    void open_media_file_dialog(
        DialogRequest request,
        std::function<void(DialogResult)> on_finished);
    void reveal_in_file_manager(std::string_view path);

    // Persistence on T3 (config.toml, state.toml): atomic, fsync'd, symlink-preserving.
    // A later write to the same path replaces a pending one. Flushed by shutdown().
    void write_file(std::filesystem::path path, std::string data);
    // Opens `path` with the platform URL opener (xdg-open on Linux), first creating it from `default_content` if it does not exist.
    // Runs on T3 in order with write_file(), so it never races a pending write to the same path.
    void open_file_creating(std::filesystem::path path, std::string default_content);

    // Settings › Library (docs/configuration-ui-spec.md §6.5)
    void set_roots(std::vector<std::string> roots);  // bumps the epoch and rescans on T3
    // Builds sources for gdrive:// roots. Without one, those roots are kept but not scanned.
    // Set before initialize(); the factory is called on the GUI thread.
    void set_source_factory(SourceFactory factory);
    // Called with every offscreen mpv handle right after mpv_initialize (gdrive:// registration).
    // Set before initialize().
    void set_mpv_handle_hook(std::function<void(mpv_handle*)> hook);
    // Drive roots that need the user to sign in again: {account email/tooltip, root display name}.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> roots_needing_sign_in() const;
    void set_thumbnails_enabled(bool enabled);
    void clear_watch_history();
    void clear_thumbnail_cache();
    // Size of the thumbnail cache, computed on T3; `on_done` runs on T3.
    void request_thumbnail_cache_size(std::function<void(uint64_t)> on_done);
    // Opens a file with the default application (platform::UrlOpener; xdg-open on Linux).
    void open_path(std::string_view path);

    // Called on T0 inside slint::invoke_from_event_loop to drain coalesced outbox
    void flush_pending_updates_on_gui_thread();

    [[nodiscard]] uint64_t current_epoch() const noexcept {
        return nav_epoch_.load(std::memory_order_acquire);
    }
    // Root URIs in use (the XDG Videos folder when none are configured).
    [[nodiscard]] std::vector<std::string> root_uris() const;
    // True if no root can be scanned (every local root is missing and no other root exists).
    [[nodiscard]] bool all_roots_missing() const;
    // Key into watch-history.tsv for a playback path: "gdrive:<fileId>" for Drive files
    // (docs/google-drive-spec.md §6.8), else the path itself.
    [[nodiscard]] static std::string history_key_for(std::string_view path);

private:
    enum class ScannerCmdKind : uint8_t {
        Rescan,
        FlushHistory,
        FlushIndex,
    };

    void scanner_loop(std::stop_token stop);
    void thumb_worker_loop(std::stop_token stop);
    void run_scan(uint64_t epoch);
    void reap_spawned_children();
    [[nodiscard]] bool take_ui_flush_slot_locked();
    void notify_ui_flush(bool should_schedule);

    using SourceList = std::vector<std::shared_ptr<LibrarySource>>;
    [[nodiscard]] SourceList build_sources(const std::vector<std::string>& roots) const;
    [[nodiscard]] static std::string home_folder_of(const SourceList& sources);
    // The source holding `folder` (deepest root wins), or a temporary LocalSource for a local
    // folder outside every root (Open Folder…), or nullptr.
    [[nodiscard]] std::shared_ptr<LibrarySource> source_for(const SourceList& sources, std::string_view folder) const;

    SourceFactory source_factory_;
    std::function<void(mpv_handle*)> mpv_hook_;
    std::shared_ptr<LibrarySource> remote_source_for(std::string_view playback_uri) const;
    std::atomic<int> remote_frame_grabs_{0};
    std::mutex remote_fail_mutex_;
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> remote_thumb_failed_;
    // Drive files whose cheap tiers (Drive thumbnail, range-read cover probe, sidecar) found
    // nothing: skipped for 24 h, so an off-screen file waiting for a frame grab isn't probed over
    // the network again on every rescan.
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> remote_probe_failed_;
    std::unordered_set<uint64_t> hero_failed_keys_;  // guarded by remote_fail_mutex_
    struct CapturedFrameJob {
        std::string path;
        slint::SharedPixelBuffer<slint::Rgba8Pixel> frame;
    };
    void process_captured_frame(const CapturedFrameJob& job, bool notify_ui);
    [[nodiscard]] std::optional<std::pair<uint64_t, std::string>> resolve_cache_key_for(std::string_view path) const;
    [[nodiscard]] double in_progress_position_for(std::string_view path) const;
    SourceList sources_;  // guarded by cmd_mutex_; replaced as a whole
    std::filesystem::path state_dir_;
    std::filesystem::path cache_dir_;
    std::filesystem::path thumb_dir_;
    std::filesystem::path history_file_;
    std::filesystem::path index_file_;

    LibraryServiceCallbacks callbacks_;
    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> nav_epoch_{1};

    // Navigation & filter state (protected by cmd_mutex_, micro-lock only)
    mutable std::mutex cmd_mutex_;
    std::condition_variable_any cmd_cv_;
    LibraryNavKind nav_kind_{LibraryNavKind::Home};
    LibrarySortMode sort_mode_{LibrarySortMode::Name};
    std::string current_folder_;
    std::string search_query_;
    std::unordered_set<std::string> expanded_folders_;
    enum class PendingHistoryFlush : uint8_t {
        None,
        NonDurable,
        Durable,
    };

    void schedule_history_flush(FlushMode mode);
    void queue_playback_frame_invalidation(std::string_view path);
    void invalidate_playback_frame_on_scanner(std::string_view path);
    [[nodiscard]] std::string cached_history_key_for(std::string_view path) const;
    void clear_canonical_cache();

    bool pending_rescan_{true};
    PendingHistoryFlush pending_history_flush_mode_{PendingHistoryFlush::None};
    bool pending_index_flush_{false};
    std::function<void(std::size_t)> pending_prune_cb_;
    std::vector<std::string> pending_frame_invalidations_;
    struct PendingWrite {
        std::filesystem::path path;
        std::string data;
        bool if_missing{false};  // write only when the file does not exist yet
        bool open_after{false};  // xdg-open the file once the write step is done
    };
    void run_pending_write(const PendingWrite& w);
    std::vector<PendingWrite> pending_writes_;
    bool pending_clear_thumbnails_{false};
    std::function<void(uint64_t)> pending_cache_size_;
    struct QueueJob {
        QueueQuery query;
        std::function<void(QueueResolution)> done;
    };
    std::vector<QueueJob> pending_queue_jobs_;
    std::shared_ptr<const PlaylistReader> playlist_reader_;  // guarded by cmd_mutex_
    [[nodiscard]] QueueResolution run_queue_job(const QueueQuery& query) const;
    std::atomic<bool> thumbnails_enabled_{true};

    // Watch history domain store (own leaf mutex; CoW immutable snapshots for T3 scans)
    WatchHistoryStore history_store_;
    std::atomic<int64_t> last_history_flush_ms_{0};

    // Bounded 256-entry canonical-path lookup cache for ad-hoc calls (spec §5.2)
    static constexpr std::size_t kCanonicalCacheCapacity = 256;
    mutable std::mutex canonical_cache_mutex_;
    mutable std::list<std::string> canonical_cache_order_;
    mutable std::unordered_map<std::string, std::pair<std::string, std::list<std::string>::iterator>,
                               TransparentStringHash, std::equal_to<>> canonical_cache_;

    // Media index (owned by T3; short lock only for snapshot reads)
    mutable std::mutex state_mutex_;
    std::unordered_map<uint64_t, MediaIndexRecord> media_index_;
    bool index_dirty_{false};
    // Lazy ambient fills batch their index flush (glass spec §14 E2). Guarded by state_mutex_.
    std::chrono::steady_clock::time_point last_lazy_index_flush_{};
    // Adds width/height/codec/ambient from the media index; computes ambient if missing.
    void attach_media_meta(ThumbnailUpdate& u, bool may_compute);

    // Thumbnail queue & L1 pixel LRU cache (protected by queue_mutex_, never held across I/O)
    mutable std::mutex queue_mutex_;
    std::condition_variable_any queue_cv_;
    std::deque<CapturedFrameJob> captured_frame_jobs_;  // guarded by queue_mutex_
    std::optional<ThumbnailJob> hero_job_;  // guarded by queue_mutex_
    ThumbnailScheduler scheduler_;
    std::list<uint64_t> lru_order_;
    std::unordered_map<uint64_t, std::pair<slint::SharedPixelBuffer<slint::Rgba8Pixel>, std::list<uint64_t>::iterator>> l1_pixels_;

    // Coalesced outbox to GUI thread (protected by outbox_mutex_, <50ns swap only)
    std::mutex outbox_mutex_;
    std::shared_ptr<const LibraryViewSnapshot> pending_snapshot_;
    std::vector<ThumbnailUpdate> pending_ui_updates_;
    bool ui_flush_scheduled_{false};

    // Dialog & external process worker guard
    std::atomic<bool> dialog_open_{false};
    std::mutex dialog_mutex_;
    std::jthread dialog_thread_;

    // Background worker threads
    std::jthread scanner_thread_;
    std::vector<std::jthread> thumb_workers_;
};

} // namespace mpvx
