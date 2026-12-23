#include "mpvx/watch_history.hpp"

#include "fs_util.hpp"
#include "mpvx/remote_uri.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <print>
#include <utility>
#include <vector>

namespace mpvx {

namespace {

[[nodiscard]] bool is_uri_scheme(std::string_view s) noexcept {
    const auto sep = s.find("://");
    if (sep == std::string_view::npos || sep == 0) return false;
    for (std::size_t i = 0; i < sep; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (i > 0 && ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'));
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] bool read_watch_history_file(
    const std::filesystem::path& file,
    std::string& out,
    bool& file_existed) noexcept
{
    out.clear();
    file_existed = false;

    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return true;  // Missing file is normal on first launch
        }
        file_existed = true;
        return false;
    }
    file_existed = true;

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kMaxWatchHistoryFileBytes) {
        ::close(fd);
        return false;
    }

    try {
        out.reserve(static_cast<std::size_t>(st.st_size));
        char buf[65536];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                ::close(fd);
                out.clear();
                return false;
            }
            if (n == 0) break;
            if (out.size() + static_cast<std::size_t>(n) > kMaxWatchHistoryFileBytes) {
                ::close(fd);
                out.clear();
                return false;
            }
            out.append(buf, static_cast<std::size_t>(n));
        }
    } catch (...) {
        ::close(fd);
        out.clear();
        return false;
    }
    ::close(fd);
    return true;
}

[[nodiscard]] bool prefers_entry(const WatchHistoryEntry& candidate, const WatchHistoryEntry& existing) noexcept {
    if (candidate.last_watched_at != existing.last_watched_at) {
        return candidate.last_watched_at > existing.last_watched_at;
    }
    if (candidate.watched != existing.watched) {
        return candidate.watched;
    }
    return candidate.progress() > existing.progress();
}

[[nodiscard]] std::filesystem::path lock_path_for(const std::filesystem::path& file) {
    return std::filesystem::path(file.string() + ".lock");
}

} // namespace

std::optional<std::string> content_media_key(std::string_view uri) {
    constexpr std::string_view scheme = "content://";
    if (!uri.starts_with(scheme)) return std::nullopt;
    const std::string_view rest = uri.substr(scheme.size());
    const auto slash = rest.find('/');
    if (slash == std::string_view::npos || slash == 0) return std::string(uri);
    const std::string_view authority = rest.substr(0, slash);
    const std::string_view path = rest.substr(slash); // "/tree/T/document/D" or "/document/D"
    std::string_view doc;
    if (const auto d = path.rfind("/document/"); d != std::string_view::npos) {
        // Only the two SAF shapes: /document/D and /tree/T/document/D.
        if (d == 0 || path.starts_with("/tree/")) doc = path.substr(d + std::string_view("/document/").size());
    }
    if (doc.empty() || doc.contains('/')) return std::string(uri);
    std::string out;
    out.reserve(scheme.size() + authority.size() + 1 + doc.size());
    out.append(scheme).append(authority).append("/").append(doc);
    return out;
}

std::string history_key_for(std::string_view path) {
    if (path.empty()) return {};
    if (auto key = content_media_key(path)) return std::move(*key);
    if (auto key = scheme_table().history_key(path)) return std::move(*key);
    if (scheme_table().known_prefix(path) || is_uri_scheme(path)) {
        return std::string(path);
    }
    return canonicalize_local_path(path);
}

WatchHistoryMap parse_watch_history(std::string_view content, uint64_t* lines_rejected) {
    WatchHistoryMap result;
    result.reserve(std::min<std::size_t>(content.size() / 80, kMaxConfiguredHistoryEntries));

    uint64_t rejected = 0;
    std::size_t pos = 0;
    while (pos < content.size()) {
        const std::size_t nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
            ? content.substr(pos)
            : content.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? content.size() : (nl + 1);

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line.size() > kMaxHistoryLineBytes) {
            ++rejected;
            continue;
        }

        const std::size_t t1 = line.find('\t');
        if (t1 == std::string_view::npos) { ++rejected; continue; }
        const std::size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string_view::npos) { ++rejected; continue; }
        const std::size_t t3 = line.find('\t', t2 + 1);
        if (t3 == std::string_view::npos) { ++rejected; continue; }
        const std::size_t t4 = line.find('\t', t3 + 1);
        if (t4 == std::string_view::npos) { ++rejected; continue; }
        // Reject extra unexpected tab columns
        if (line.find('\t', t4 + 1) != std::string_view::npos) { ++rejected; continue; }

        const std::string_view path_sv = line.substr(0, t1);
        const std::string_view pos_sv = line.substr(t1 + 1, t2 - t1 - 1);
        const std::string_view dur_sv = line.substr(t2 + 1, t3 - t2 - 1);
        const std::string_view ts_sv = line.substr(t3 + 1, t4 - t3 - 1);
        const std::string_view watched_sv = line.substr(t4 + 1);

        if (path_sv.empty() || pos_sv.empty() || dur_sv.empty() || ts_sv.empty() || watched_sv.empty()) {
            ++rejected;
            continue;
        }

        WatchHistoryEntry entry;
        auto [p1, ec1] = std::from_chars(pos_sv.data(), pos_sv.data() + pos_sv.size(), entry.position_sec);
        auto [p2, ec2] = std::from_chars(dur_sv.data(), dur_sv.data() + dur_sv.size(), entry.duration_sec);
        auto [p3, ec3] = std::from_chars(ts_sv.data(), ts_sv.data() + ts_sv.size(), entry.last_watched_at);
        int w_flag = -1;
        auto [p4, ec4] = std::from_chars(watched_sv.data(), watched_sv.data() + watched_sv.size(), w_flag);

        if (ec1 != std::errc{} || p1 != pos_sv.data() + pos_sv.size() ||
            ec2 != std::errc{} || p2 != dur_sv.data() + dur_sv.size() ||
            ec3 != std::errc{} || p3 != ts_sv.data() + ts_sv.size() ||
            ec4 != std::errc{} || p4 != watched_sv.data() + watched_sv.size()) {
            ++rejected;
            continue;
        }
        if (!std::isfinite(entry.position_sec) || entry.position_sec < 0.0 ||
            !std::isfinite(entry.duration_sec) || entry.duration_sec < 0.0 ||
            (w_flag != 0 && w_flag != 1)) {
            ++rejected;
            continue;
        }

        entry.watched = (w_flag != 0);
        std::string key = unescape_tsv_field(path_sv);
        if (key.empty()) {
            ++rejected;
            continue;
        }

        auto [it, inserted] = result.try_emplace(std::move(key), entry);
        if (!inserted && entry.last_watched_at >= it->second.last_watched_at) {
            it->second = entry;
        }
    }

    if (lines_rejected) {
        *lines_rejected += rejected;
    }
    return result;
}

std::string serialize_watch_history(const WatchHistoryMap& entries) {
    std::vector<const WatchHistoryMap::value_type*> sorted;
    sorted.reserve(entries.size());
    for (const auto& kv : entries) {
        sorted.push_back(&kv);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) {
        if (a->second.last_watched_at != b->second.last_watched_at) {
            return a->second.last_watched_at > b->second.last_watched_at;
        }
        return a->first < b->first;
    });

    std::string out;
    out.reserve(sorted.size() * 96);
    char num_buf[64];
    for (const auto* kv : sorted) {
        const auto& [path, entry] = *kv;
        out += escape_tsv_field(path);
        out.push_back('\t');

        const double pos_val = (std::isfinite(entry.position_sec) && entry.position_sec >= 0.0)
            ? entry.position_sec : 0.0;
        const double dur_val = (std::isfinite(entry.duration_sec) && entry.duration_sec >= 0.0)
            ? entry.duration_sec : 0.0;

        auto [p1, e1] = std::to_chars(num_buf, num_buf + sizeof(num_buf), pos_val);
        if (e1 == std::errc{}) out.append(num_buf, p1); else out.push_back('0');
        out.push_back('\t');

        auto [p2, e2] = std::to_chars(num_buf, num_buf + sizeof(num_buf), dur_val);
        if (e2 == std::errc{}) out.append(num_buf, p2); else out.push_back('0');
        out.push_back('\t');

        auto [p3, e3] = std::to_chars(num_buf, num_buf + sizeof(num_buf), entry.last_watched_at);
        if (e3 == std::errc{}) out.append(num_buf, p3); else out.push_back('0');
        out.push_back('\t');

        out.push_back(entry.watched ? '1' : '0');
        out.push_back('\n');
    }
    return out;
}

std::size_t evict_excess_history_entries(
    WatchHistoryMap& entries,
    std::size_t cap,
    const WatchThresholdPolicy& policy)
{
    if (entries.size() <= cap) return 0;

    const std::size_t excess = entries.size() - cap;
    std::vector<const WatchHistoryMap::value_type*> items;
    items.reserve(entries.size());
    for (const auto& kv : entries) {
        items.push_back(&kv);
    }

    // Partition non-in-progress entries before in-progress entries so Continue Watching
    // items are evicted only if in-progress items alone exceed `cap`.
    auto in_prog_begin = std::partition(items.begin(), items.end(), [&](const auto* kv) {
        return !kv->second.is_in_progress(policy);
    });

    auto by_oldest = [](const auto* a, const auto* b) {
        if (a->second.last_watched_at != b->second.last_watched_at) {
            return a->second.last_watched_at < b->second.last_watched_at;
        }
        return a->first < b->first;
    };

    const auto non_in_prog_count = static_cast<std::size_t>(in_prog_begin - items.begin());
    std::vector<std::string> to_erase;
    to_erase.reserve(excess);

    if (non_in_prog_count >= excess) {
        std::nth_element(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(excess), in_prog_begin, by_oldest);
        for (std::size_t i = 0; i < excess; ++i) {
            to_erase.push_back(items[i]->first);
        }
    } else {
        for (auto it = items.begin(); it != in_prog_begin; ++it) {
            to_erase.push_back((*it)->first);
        }
        const std::size_t rem = excess - non_in_prog_count;
        std::nth_element(in_prog_begin, in_prog_begin + static_cast<std::ptrdiff_t>(rem), items.end(), by_oldest);
        for (std::size_t i = 0; i < rem; ++i) {
            to_erase.push_back(in_prog_begin[static_cast<std::ptrdiff_t>(i)]->first);
        }
    }

    for (const std::string& k : to_erase) {
        entries.erase(k);
    }
    return to_erase.size();
}

// ============================================================================
// WatchHistoryStore
// ============================================================================

WatchHistoryStore::DiskStat WatchHistoryStore::stat_file(const std::filesystem::path& file) noexcept {
    struct stat st{};
    if (::stat(file.c_str(), &st) != 0) {
        return DiskStat{};
    }
    const int64_t mtime_ns =
        static_cast<int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(st.st_mtim.tv_nsec);
    return DiskStat{
        .exists = true,
        .dev = static_cast<uint64_t>(st.st_dev),
        .ino = static_cast<uint64_t>(st.st_ino),
        .size = static_cast<int64_t>(st.st_size),
        .mtime_ns = mtime_ns,
    };
}

std::shared_ptr<const WatchHistoryMap> WatchHistoryStore::snapshot_locked() const {
    if (!cached_snapshot_ || cached_snapshot_gen_ != mutation_gen_) {
        cached_snapshot_ = std::make_shared<const WatchHistoryMap>(entries_);
        cached_snapshot_gen_ = mutation_gen_;
    }
    return cached_snapshot_;
}

void WatchHistoryStore::mark_mutated_locked() {
    ++mutation_gen_;
    cached_snapshot_.reset();
    dirty_ = true;
}

bool WatchHistoryStore::load_from_disk(const std::filesystem::path& file) {
    std::string raw;
    bool file_existed = false;
    DiskStat st{};

    {
        ScopedFileLock lock(lock_path_for(file));
        st = stat_file(file);
        if (!read_watch_history_file(file, raw, file_existed)) {
            load_failed_.store(true, std::memory_order_release);
            std::println(stderr, "[mpvx] Watch history '{}' could not be read or exceeds {} bytes; "
                                 "preserving disk file without overwriting.",
                         file.string(), kMaxWatchHistoryFileBytes);
            return false;
        }
    }

    uint64_t rejected = 0;
    WatchHistoryMap parsed = parse_watch_history(raw, &rejected);
    if (rejected > 0) {
        parse_lines_rejected_.fetch_add(rejected, std::memory_order_relaxed);
    }

    // One-time canonical migration for legacy local keys (spec §5.2).
    WatchHistoryMap migrated;
    migrated.reserve(parsed.size());
    bool any_migrated = false;
    for (auto& [raw_key, entry] : parsed) {
        std::string canonical = raw_key;
        // Keys of a removed plugin stay as they are too. Not in history_key_for(): "ep1:a.mkv" can be
        // a relative path from the command line there.
        if (!raw_key.empty() && !scheme_table().known_prefix(raw_key) && !is_uri_scheme(raw_key) && !is_unclaimed_history_key(raw_key)) {
            std::string c = canonicalize_local_path(raw_key);
            if (!c.empty() && c != raw_key) {
                canonical = std::move(c);
                any_migrated = true;
            }
        }
        auto [it, inserted] = migrated.try_emplace(std::move(canonical), entry);
        if (!inserted) {
            any_migrated = true;
            if (prefers_entry(entry, it->second)) {
                it->second = entry;
            }
        }
    }

    std::lock_guard lock(mutex_);
    entries_ = std::move(migrated);
    disk_stat_ = st;
    dirty_keys_.clear();
    deleted_keys_.clear();
    cleared_at_sec_ = 0;
    load_failed_.store(false, std::memory_order_release);
    ++mutation_gen_;
    cached_snapshot_.reset();
    dirty_ = any_migrated;
    if (any_migrated) {
        for (const auto& [k, _] : entries_) {
            dirty_keys_.insert(k);
        }
    }
    return true;
}

RecordOutcome WatchHistoryStore::record_progress(
    std::string_view canonical_key,
    double position_sec,
    double duration_sec,
    int64_t now_sec)
{
    if (canonical_key.empty() ||
        !std::isfinite(position_sec) || !std::isfinite(duration_sec) ||
        duration_sec <= 0.0) {
        return RecordOutcome::Ignored;
    }

    const double pos = std::clamp(position_sec, 0.0, duration_sec);

    std::lock_guard lock(mutex_);
    if (!config_.record_watch_history) {
        return RecordOutcome::Ignored;
    }

    const WatchThresholdPolicy& policy = config_.policy;
    auto it = entries_.find(canonical_key);

    if (is_watch_position_completed(pos, duration_sec, policy)) {
        if (it == entries_.end()) {
            auto [ins_it, _] = entries_.emplace(std::string(canonical_key), WatchHistoryEntry{});
            it = ins_it;
        }
        it->second.position_sec = duration_sec;
        it->second.duration_sec = duration_sec;
        it->second.watched = true;
        it->second.last_watched_at = now_sec;
        dirty_keys_.insert(it->first);
        deleted_keys_.erase(it->first);
        mark_mutated_locked();
        return RecordOutcome::Completed;
    }

    if (is_watch_position_past_start(pos, duration_sec, policy)) {
        if (it == entries_.end()) {
            auto [ins_it, _] = entries_.emplace(std::string(canonical_key), WatchHistoryEntry{});
            it = ins_it;
        }
        it->second.position_sec = pos;
        it->second.duration_sec = duration_sec;
        it->second.watched = false;
        it->second.last_watched_at = now_sec;
        dirty_keys_.insert(it->first);
        deleted_keys_.erase(it->first);
        mark_mutated_locked();
        return RecordOutcome::Updated;
    }

    // Below start threshold: preserve prior in-progress/watched state; do not create new entry.
    if (it != entries_.end()) {
        if (it->second.duration_sec <= 0.0) {
            it->second.duration_sec = duration_sec;
        }
    }
    return RecordOutcome::Ignored;
}

bool WatchHistoryStore::record_completed(
    std::string_view canonical_key,
    double duration_sec,
    int64_t now_sec)
{
    if (canonical_key.empty()) return false;
    const double clean_dur = (std::isfinite(duration_sec) && duration_sec > 0.0) ? duration_sec : 0.0;

    std::lock_guard lock(mutex_);
    if (!config_.record_watch_history) return false;

    auto it = entries_.find(canonical_key);
    if (it == entries_.end()) {
        auto [ins_it, _] = entries_.emplace(std::string(canonical_key), WatchHistoryEntry{});
        it = ins_it;
    }
    if (clean_dur > 0.0) {
        it->second.duration_sec = clean_dur;
    }
    it->second.position_sec = it->second.duration_sec;
    it->second.watched = true;
    it->second.last_watched_at = now_sec;
    dirty_keys_.insert(it->first);
    deleted_keys_.erase(it->first);
    mark_mutated_locked();
    return true;
}

void WatchHistoryStore::mark_watched(std::string_view canonical_key, bool watched, int64_t now_sec) {
    if (canonical_key.empty()) return;
    if (!watched) {
        (void)remove_entry(canonical_key);
        return;
    }

    std::lock_guard lock(mutex_);
    auto it = entries_.find(canonical_key);
    if (it == entries_.end()) {
        auto [ins_it, _] = entries_.emplace(std::string(canonical_key), WatchHistoryEntry{});
        it = ins_it;
    }
    it->second.watched = true;
    it->second.position_sec = it->second.duration_sec;
    it->second.last_watched_at = now_sec;
    dirty_keys_.insert(it->first);
    deleted_keys_.erase(it->first);
    mark_mutated_locked();
}

bool WatchHistoryStore::remove_entry(std::string_view canonical_key) {
    if (canonical_key.empty()) return false;
    std::lock_guard lock(mutex_);
    auto it = entries_.find(canonical_key);
    const bool existed = (it != entries_.end());
    std::string key_copy = existed ? it->first : std::string(canonical_key);
    if (existed) {
        entries_.erase(it);
    }
    dirty_keys_.erase(key_copy);
    deleted_keys_.insert(std::move(key_copy));
    mark_mutated_locked();
    return existed;
}

void WatchHistoryStore::clear_all(int64_t now_sec) {
    std::lock_guard lock(mutex_);
    entries_.clear();
    dirty_keys_.clear();
    deleted_keys_.clear();
    cleared_at_sec_ = std::max(cleared_at_sec_, now_sec);
    clear_epoch_.fetch_add(1, std::memory_order_acq_rel);
    mark_mutated_locked();
}

std::size_t WatchHistoryStore::prune_missing_local(compat::function_ref<bool(std::string_view)> exists_fn) {
    // Collect local keys under mutex_, run stat/exists predicate unlocked, then erase missing keys.
    std::vector<std::string> local_keys;
    {
        std::lock_guard lock(mutex_);
        local_keys.reserve(entries_.size());
        for (const auto& [k, _] : entries_) {
            if (!k.empty() && k.front() == '/') {
                local_keys.push_back(k);
            }
        }
    }

    std::vector<std::string> missing;
    for (const std::string& k : local_keys) {
        if (!exists_fn(k)) {
            missing.push_back(k);
        }
    }
    if (missing.empty()) return 0;

    std::size_t removed = 0;
    std::lock_guard lock(mutex_);
    for (const std::string& k : missing) {
        if (entries_.erase(k) > 0) {
            dirty_keys_.erase(k);
            deleted_keys_.insert(k);
            ++removed;
        }
    }
    if (removed > 0) {
        mark_mutated_locked();
    }
    return removed;
}

bool WatchHistoryStore::flush_to_disk(const std::filesystem::path& file, FlushMode mode) {
    if (load_failed_.load(std::memory_order_acquire)) {
        return false;
    }

    uint64_t local_gen = 0;
    std::unordered_set<std::string> local_dirty_keys;
    std::unordered_set<std::string> local_deleted_keys;
    WatchHistoryMap local_dirty_entries;
    std::shared_ptr<const WatchHistoryMap> local_snapshot;
    int64_t local_cleared_at = 0;
    DiskStat local_disk_stat{};
    WatchHistoryConfig local_cfg{};

    {
        std::lock_guard lock(mutex_);
        if (!dirty_ && entries_.size() <= config_.max_history_entries) {
            return true;
        }
        local_gen = mutation_gen_;
        local_dirty_keys = dirty_keys_;
        local_deleted_keys = deleted_keys_;
        local_cleared_at = cleared_at_sec_;
        local_disk_stat = disk_stat_;
        local_cfg = config_;
        local_snapshot = snapshot_locked();
        local_dirty_entries.reserve(local_dirty_keys.size());
        for (const std::string& k : local_dirty_keys) {
            if (auto it = entries_.find(k); it != entries_.end()) {
                local_dirty_entries.emplace(k, it->second);
            }
        }
    }

    bool did_merge = false;
    std::size_t evicted = 0;
    WatchHistoryMap merged_map;
    DiskStat new_disk_stat{};

    {
        ScopedFileLock flock(lock_path_for(file));
        if (!flock.locked()) {
            std::println(stderr, "[mpvx] Warning: could not acquire lock for '{}'; proceeding unlocked.",
                         file.string());
        }

        const DiskStat current_stat = stat_file(file);
        if (current_stat.exists && current_stat != local_disk_stat) {
            std::string disk_raw;
            bool disk_existed = false;
            if (!read_watch_history_file(file, disk_raw, disk_existed)) {
                std::println(stderr, "[mpvx] Watch history '{}' unreadable during merge; aborting flush.",
                             file.string());
                return false;
            }
            uint64_t rejected = 0;
            merged_map = parse_watch_history(disk_raw, &rejected);
            if (rejected > 0) {
                parse_lines_rejected_.fetch_add(rejected, std::memory_order_relaxed);
            }

            if (local_cleared_at > 0) {
                std::erase_if(merged_map, [&](const auto& kv) {
                    return kv.second.last_watched_at <= local_cleared_at;
                });
            }
            for (const std::string& dk : local_deleted_keys) {
                merged_map.erase(dk);
            }
            for (const auto& [k, mem_entry] : local_dirty_entries) {
                auto it = merged_map.find(k);
                if (it == merged_map.end() || mem_entry.last_watched_at >= it->second.last_watched_at) {
                    merged_map[k] = mem_entry;
                }
            }
            did_merge = true;
        } else {
            merged_map = *local_snapshot;
        }

        evicted = evict_excess_history_entries(merged_map, local_cfg.max_history_entries, local_cfg.policy);
        const std::string serialized = serialize_watch_history(merged_map);
        if (!write_file_atomic(file, serialized, mode == FlushMode::Durable)) {
            return false;
        }
        new_disk_stat = stat_file(file);
    }

    if (mode == FlushMode::Durable) {
        flushes_durable_.fetch_add(1, std::memory_order_relaxed);
    } else {
        flushes_nondurable_.fetch_add(1, std::memory_order_relaxed);
    }
    if (did_merge) {
        multi_instance_merges_.fetch_add(1, std::memory_order_relaxed);
    }
    if (evicted > 0) {
        evictions_performed_.fetch_add(evicted, std::memory_order_relaxed);
    }

    std::lock_guard lock(mutex_);
    disk_stat_ = new_disk_stat;
    if (mutation_gen_ == local_gen) {
        if (did_merge || evicted > 0) {
            entries_ = std::move(merged_map);
            ++mutation_gen_;
            cached_snapshot_.reset();
        }
        dirty_keys_.clear();
        deleted_keys_.clear();
        dirty_ = false;
    } else {
        // Concurrent mutations arrived while disk I/O was in flight: clear only deltas that
        // were flushed unchanged, merge external entries that don't conflict, and keep dirty_.
        for (const auto& [k, flushed_val] : local_dirty_entries) {
            if (auto it = entries_.find(k); it != entries_.end() && it->second == flushed_val) {
                dirty_keys_.erase(k);
            }
        }
        for (const std::string& dk : local_deleted_keys) {
            if (!entries_.contains(dk)) {
                deleted_keys_.erase(dk);
            }
        }
        if (did_merge) {
            bool changed = false;
            for (const auto& [k, disk_entry] : merged_map) {
                if (deleted_keys_.contains(k) || dirty_keys_.contains(k)) continue;
                if (cleared_at_sec_ > 0 && disk_entry.last_watched_at <= cleared_at_sec_) continue;
                auto it = entries_.find(k);
                if (it == entries_.end() || disk_entry.last_watched_at > it->second.last_watched_at) {
                    entries_[k] = disk_entry;
                    changed = true;
                }
            }
            if (changed) {
                ++mutation_gen_;
                cached_snapshot_.reset();
            }
        }
        dirty_ = true;
    }
    return true;
}

std::optional<WatchHistoryEntry> WatchHistoryStore::get(std::string_view canonical_key) const {
    if (canonical_key.empty()) return std::nullopt;
    std::lock_guard lock(mutex_);
    if (auto it = entries_.find(canonical_key); it != entries_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::shared_ptr<const WatchHistoryMap> WatchHistoryStore::snapshot() const {
    std::lock_guard lock(mutex_);
    return snapshot_locked();
}

void WatchHistoryStore::set_config(WatchHistoryConfig cfg) {
    std::lock_guard lock(mutex_);
    config_ = cfg;
    if (entries_.size() > config_.max_history_entries) {
        dirty_ = true;
    }
}

WatchHistoryConfig WatchHistoryStore::config() const {
    std::lock_guard lock(mutex_);
    return config_;
}

bool WatchHistoryStore::is_dirty() const {
    std::lock_guard lock(mutex_);
    return dirty_;
}

std::size_t WatchHistoryStore::size() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

WatchHistoryStats WatchHistoryStore::stats() const {
    return WatchHistoryStats{
        .flushes_durable = flushes_durable_.load(std::memory_order_relaxed),
        .flushes_nondurable = flushes_nondurable_.load(std::memory_order_relaxed),
        .multi_instance_merges = multi_instance_merges_.load(std::memory_order_relaxed),
        .parse_lines_rejected = parse_lines_rejected_.load(std::memory_order_relaxed),
        .evictions_performed = evictions_performed_.load(std::memory_order_relaxed),
        .load_failed = load_failed_.load(std::memory_order_acquire),
    };
}

} // namespace mpvx
