#pragma once

// Watch History, Continue Watching & Playback Resume domain module
// (docs/watch-history-resume-spec.md §3, §5, §8).

#include "mpvx/compat.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace mpvx {

inline constexpr std::size_t kMaxWatchHistoryFileBytes = 16ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kMaxHistoryLineBytes = 8192;
inline constexpr std::size_t kDefaultMaxHistoryEntries = 10000;
inline constexpr std::size_t kMaxConfiguredHistoryEntries = 50000;

struct WatchThresholdPolicy {
    double start_ratio{0.05};     // [0.0, 0.25] — default 5%
    double start_max_sec{60.0};   // [0.0, 300.0] — default 60 s; 0.0 disables cap
    double end_ratio{0.05};       // [0.01, 0.25] — default 5%
    double end_max_sec{120.0};    // [0.0, 600.0] — default 120 s; 0.0 disables cap

    friend constexpr bool operator==(const WatchThresholdPolicy&, const WatchThresholdPolicy&) = default;
};

inline constexpr WatchThresholdPolicy kDefaultWatchThresholdPolicy{};

[[nodiscard]] constexpr double watch_start_threshold_sec(
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return 0.0;
    const double pct = duration_sec * policy.start_ratio;
    return policy.start_max_sec > 0.0 ? std::min(pct, policy.start_max_sec) : pct;
}

[[nodiscard]] constexpr double watch_end_remaining_sec(
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return 0.0;
    const double pct = duration_sec * policy.end_ratio;
    return policy.end_max_sec > 0.0 ? std::min(pct, policy.end_max_sec) : pct;
}

[[nodiscard]] constexpr bool is_watch_position_completed(
    double position_sec,
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return false;
    return (duration_sec - position_sec) <= watch_end_remaining_sec(duration_sec, policy);
}

[[nodiscard]] constexpr bool is_watch_position_past_start(
    double position_sec,
    double duration_sec,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) noexcept
{
    if (duration_sec <= 0.0) return false;
    return position_sec >= watch_start_threshold_sec(duration_sec, policy);
}

struct WatchHistoryConfig {
    WatchThresholdPolicy policy{};
    bool resume_enabled{true};
    bool record_watch_history{true};
    bool capture_playback_frames{true};
    std::size_t max_history_entries{kDefaultMaxHistoryEntries};
    int64_t history_flush_interval_ms{10000};

    friend constexpr bool operator==(const WatchHistoryConfig&, const WatchHistoryConfig&) = default;
};

struct WatchHistoryEntry {
    double position_sec{0.0};
    double duration_sec{0.0};
    int64_t last_watched_at{0};
    bool watched{false};

    friend constexpr bool operator==(const WatchHistoryEntry&, const WatchHistoryEntry&) = default;

    [[nodiscard]] constexpr float progress() const noexcept {
        if (watched) return 1.0f;
        if (duration_sec <= 0.0 || position_sec <= 0.0) return 0.0f;
        const double ratio = std::clamp(position_sec / duration_sec, 0.0, 1.0);
        return static_cast<float>(ratio);
    }

    [[nodiscard]] constexpr bool is_in_progress(
        const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) const noexcept
    {
        return !watched
            && is_watch_position_past_start(position_sec, duration_sec, policy)
            && !is_watch_position_completed(position_sec, duration_sec, policy);
    }

    [[nodiscard]] constexpr double effective_resume_position(
        double rewind_sec = 0.0,
        const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy) const noexcept
    {
        if (!is_in_progress(policy)) return 0.0;
        return std::max(0.0, position_sec - std::max(0.0, rewind_sec));
    }
};

struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return (*this)(std::string_view{s});
    }
    [[nodiscard]] std::size_t operator()(const char* s) const noexcept {
        return (*this)(std::string_view{s});
    }
};

using WatchHistoryMap = std::unordered_map<
    std::string, WatchHistoryEntry, TransparentStringHash, std::equal_to<>>;

enum class FlushMode : uint8_t {
    NonDurable,
    Durable,
};

enum class RecordOutcome : uint8_t {
    Ignored,
    Updated,
    Completed,
};

struct WatchHistoryStats {
    uint64_t flushes_durable{0};
    uint64_t flushes_nondurable{0};
    uint64_t multi_instance_merges{0};
    uint64_t parse_lines_rejected{0};
    uint64_t evictions_performed{0};
    bool load_failed{false};
};

// Canonicalizes a local filesystem path via weakly_canonical() (defined in src/fs_util.cpp).
[[nodiscard]] std::string canonicalize_local_path(std::string_view path) noexcept;

// Canonical watch-history key for a playback path or URI:
// - gdrive://<account>/file/<id> -> gdrive:<id>
// - other URIs (http://, https://, ...) -> unchanged
// - local filesystem paths -> canonicalize_local_path(path)
[[nodiscard]] std::string history_key_for(std::string_view path);

// Media key of an Android content:// URI (docs/android-port-spec.md §6.4, C20). Storage Access
// Framework document URIs, reached through a tree grant or a single-document grant, become
// "content://<authority>/<document-id>": the document id is stable across sessions, the tree
// part is not part of the file's identity. Other content URIs (MediaStore ids) are kept as
// they are. nullopt if `uri` is not a content:// URI.
[[nodiscard]] std::optional<std::string> content_media_key(std::string_view uri);

// Strict single-pass TSV parser & deterministic serializer (spec §5.3).
[[nodiscard]] WatchHistoryMap parse_watch_history(
    std::string_view content,
    uint64_t* lines_rejected = nullptr);
[[nodiscard]] std::string serialize_watch_history(const WatchHistoryMap& entries);

// O(N) soft-cap eviction: evicts oldest non-in-progress entries first (spec §5.3).
// Returns the number of entries evicted.
std::size_t evict_excess_history_entries(
    WatchHistoryMap& entries,
    std::size_t cap,
    const WatchThresholdPolicy& policy = kDefaultWatchThresholdPolicy);

// Thread-safe watch-history domain store with CoW immutable snapshots and
// flock(2)-synchronized multi-instance merge (spec §5.1, §5.3–§5.7).
class WatchHistoryStore {
public:
    WatchHistoryStore() = default;

    // Loads `file` with bounded 16 MiB reader, canonical migration, and circuit breaker.
    // Returns false if the file exists on disk but could not be safely loaded.
    bool load_from_disk(const std::filesystem::path& file);

    // Records playback progress under active config/policy (zero heap alloc on key hit).
    RecordOutcome record_progress(
        std::string_view canonical_key,
        double position_sec,
        double duration_sec,
        int64_t now_sec);

    // Authoritative EOF completion (spec §3.3). Returns true if recorded.
    bool record_completed(
        std::string_view canonical_key,
        double duration_sec,
        int64_t now_sec);

    // Explicit watched toggle: `watched == false` erases the entry (spec §5.5).
    void mark_watched(std::string_view canonical_key, bool watched, int64_t now_sec);

    // Removes a single entry (spec §5.5). Returns true if present.
    bool remove_entry(std::string_view canonical_key);

    // Clears all entries and bumps clear_epoch_ (spec §5.6).
    void clear_all(int64_t now_sec);

    // Removes local entries (starting with '/') for which `!exists_fn(key)` (spec §7.2).
    std::size_t prune_missing_local(compat::function_ref<bool(std::string_view)> exists_fn);

    // Linearizable multi-instance flush using flock(2) and PID-unique atomic rename (spec §5.4).
    // Performs all disk I/O without holding `mutex_`.
    bool flush_to_disk(const std::filesystem::path& file, FlushMode mode);

    [[nodiscard]] std::optional<WatchHistoryEntry> get(std::string_view canonical_key) const;

    // O(1) immutable CoW snapshot; returns the same shared_ptr while unmodified (spec §5.1).
    [[nodiscard]] std::shared_ptr<const WatchHistoryMap> snapshot() const;

    void set_config(WatchHistoryConfig cfg);
    [[nodiscard]] WatchHistoryConfig config() const;

    [[nodiscard]] uint64_t clear_epoch() const noexcept {
        return clear_epoch_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool load_failed() const noexcept {
        return load_failed_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_dirty() const;
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] WatchHistoryStats stats() const;

private:
    struct DiskStat {
        bool exists{false};
        uint64_t dev{0};
        uint64_t ino{0};
        int64_t size{0};
        int64_t mtime_ns{0};

        friend constexpr bool operator==(const DiskStat&, const DiskStat&) = default;
    };

    [[nodiscard]] static DiskStat stat_file(const std::filesystem::path& file) noexcept;
    [[nodiscard]] std::shared_ptr<const WatchHistoryMap> snapshot_locked() const;
    void mark_mutated_locked();

    mutable std::mutex mutex_;
    WatchHistoryConfig config_{};
    WatchHistoryMap entries_;
    mutable std::shared_ptr<const WatchHistoryMap> cached_snapshot_;
    mutable uint64_t cached_snapshot_gen_{0};
    uint64_t mutation_gen_{1};

    std::unordered_set<std::string> dirty_keys_;
    std::unordered_set<std::string> deleted_keys_;
    int64_t cleared_at_sec_{0};
    bool dirty_{false};
    DiskStat disk_stat_{};

    std::atomic<uint64_t> clear_epoch_{0};
    std::atomic<bool> load_failed_{false};
    std::atomic<uint64_t> flushes_durable_{0};
    std::atomic<uint64_t> flushes_nondurable_{0};
    std::atomic<uint64_t> multi_instance_merges_{0};
    std::atomic<uint64_t> parse_lines_rejected_{0};
    std::atomic<uint64_t> evictions_performed_{0};
};

} // namespace mpvx
