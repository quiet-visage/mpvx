#pragma once

// gdrive:// stream for libmpv (docs/google-drive-spec.md §5). mpv's demuxer thread calls read /
// seek / size / cancel; prefetch workers fill a small ring of byte windows with HTTP range GETs.
//
//   [ consumed | window k (being read) | window k+1 (prefetched) | window k+2 (in flight) ]
//
// - Slow start: 1 MiB after open/seek, doubling to 16 MiB; at most 2 windows ahead (≤ 48 MiB).
// - Starvation (the reader catches up with the in-flight window twice): a second worker fetches
//   the following window concurrently (at most 2 requests per stream).
// - Integrity: every 206 must report the size seen at open; a 200 for offset > 0 is an error.
// - Transient failures retry for up to 30 s while mpv's cache drains.

#include "cloud/drive_api.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace mpvx::cloud {

struct StreamParams {
    uint64_t first_window{1u << 20};
    uint64_t max_window{16u << 20};
    int windows_ahead{2};
    int max_parallel{2};
    std::chrono::milliseconds retry_budget{30'000};
    double backoff_scale{1.0};
};

class DriveStream {
public:
    DriveStream(std::shared_ptr<DriveApi> api, std::string file_id, uint64_t size, bool acknowledge_abuse,
                StreamParams params = {});
    ~DriveStream();
    DriveStream(const DriveStream&) = delete;
    DriveStream& operator=(const DriveStream&) = delete;

    int64_t read(char* buf, uint64_t n);  // bytes, 0 at EOF, -1 on error / cancel
    int64_t seek(int64_t offset);         // offset, or < 0 outside [0, size]
    [[nodiscard]] int64_t size() const noexcept { return static_cast<int64_t>(size_); }
    void cancel();                        // wakes blocked readers; they return -1

    [[nodiscard]] std::optional<Error> error() const;
    [[nodiscard]] int requests_started() const;  // tests: slow start and parallelism
    [[nodiscard]] std::vector<uint64_t> window_sizes() const;

private:
    struct Window {
        uint64_t start{0};
        uint64_t len{0};
        std::string data;
        bool inflight{true};
        bool failed{false};
    };
    void worker(std::stop_token st);
    bool need_fetch_locked() const;
    void restart_locked(uint64_t at);
    void fetch(uint64_t start, uint64_t len, uint64_t generation, std::shared_ptr<std::atomic<bool>> abort);

    std::shared_ptr<DriveApi> api_;
    std::string file_id_;
    uint64_t size_;
    bool acknowledge_abuse_;
    StreamParams p_;

    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::map<uint64_t, Window> windows_;  // by start offset
    uint64_t pos_{0};
    uint64_t next_offset_{0};
    uint64_t next_size_;
    uint64_t generation_{0};
    std::shared_ptr<std::atomic<bool>> abort_ = std::make_shared<std::atomic<bool>>(false);
    int active_{0};
    int allowed_{1};
    int starved_{0};
    bool cancelled_{false};
    std::optional<Error> error_;
    int requests_{0};
    std::vector<uint64_t> sizes_;
    std::vector<std::jthread> workers_;
};

// Random access for the cover probes (§6.6 tier 1): fixed 256 KiB windows, last one cached.
class DriveRangeReader final : public RangeReader {
public:
    DriveRangeReader(std::shared_ptr<DriveApi> api, std::string file_id, uint64_t size);
    std::optional<std::size_t> read_at(uint64_t offset, std::span<std::byte> out) override;
    [[nodiscard]] uint64_t size() const noexcept override { return size_; }

private:
    std::shared_ptr<DriveApi> api_;
    std::string file_id_;
    uint64_t size_;
    uint64_t cache_start_{0};
    std::string cache_;
};

// One range GET of [start, start+len). `sink` receives the bytes. Validates 206 + total == size.
Result<void> fetch_range(DriveApi& api, std::string_view file_id, uint64_t size, uint64_t start, uint64_t len,
                         bool acknowledge_abuse, const std::atomic<bool>* cancel,
                         const std::function<bool(std::string_view)>& sink);

} // namespace mpvx::cloud
