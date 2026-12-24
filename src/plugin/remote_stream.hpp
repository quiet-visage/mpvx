#pragma once

// Remote videos for libmpv (docs/plugin-system-spec.md §8). A plugin only says where a video is;
// mpvx downloads it, and asks the plugin again when that stops working.
//
// RemoteFile makes one range request at a time per caller, and handles retries and renewals.
// RemoteStream is what mpv reads: its workers fill a small ring of byte windows.
//
//   [ consumed | window k (being read) | window k+1 (prefetched) | window k+2 (in flight) ]
//
// - Slow start: 1 MiB after opening or seeking, doubling up to 16 MiB; at most 2 windows ahead.
// - Starvation: if the reader catches up with the window in flight twice, a second worker fetches
//   the following window at the same time (at most 2 requests per stream).

#include "mpvx/library_source.hpp"
#include "plugin/http_rules.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mpvx::plugin {

inline constexpr int kMaxRenewals = 6;  // in a row, without a byte in between
inline constexpr std::size_t kMaxRenewBody = 4u << 10;

struct RenewRequest {
    std::string uri;
    int status{0};  // 0 = the headers expire soon
    std::string body;
    int attempt{1};
    std::optional<std::int64_t> retry_after_s;
};
struct Renewal {  // one of these
    std::optional<HttpSource> http;  // has passed check_http_source()
    std::optional<std::chrono::milliseconds> retry_after;
    bool no_plugin{false};  // it isn't running, so it wasn't asked
};
// source.renew. Blocks until the plugin has answered; an error ends the stream.
using AskRenewal = std::function<Result<Renewal>(const RenewRequest&, const std::atomic<bool>* cancel)>;

struct RemoteFileOptions {
    std::vector<std::string> stream_hosts;
    bool allow_loopback_http{false};              // for tests
    std::chrono::milliseconds retry_budget{30'000};  // without a byte
    double time_scale{1.0};                       // for tests: multiplies the waits
    std::shared_ptr<const std::atomic<bool>> closing{};  // cancels every fetch() that has no flag of its own
};

class RemoteFile {
public:
    RemoteFile(std::string uri, std::uint64_t size, HttpSource http, AskRenewal renew, RemoteFileOptions options);

    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }
    // The bytes from `start` on, at most `len`. Fewer only at the end of the file. `sink` returns
    // false to stop, which gives Cancelled. Without `cancel`, it ends when mpvx quits. Any thread,
    // several at once.
    // `cancel_question`: ends a question to the plugin as well. Without it, `cancel` does. A reader
    // that only goes elsewhere in the file still needs the answer.
    [[nodiscard]] Result<void> fetch(std::uint64_t start, std::uint64_t len, const std::atomic<bool>* cancel,
                                     const std::function<bool(std::string_view)>& sink, const std::atomic<bool>* cancel_question = nullptr);

private:
    using Clock = std::chrono::steady_clock;
    struct Current {
        HttpSource http;
        std::uint64_t generation{0};
        bool renew_early{false};
    };
    struct Failure {
        enum class Kind : std::uint8_t { Transient, AskPlugin, Final, Cancelled } kind{Kind::Final};
        int status{0};
        std::string body;
        std::optional<std::int64_t> retry_after_s;
        std::string message;
    };
    [[nodiscard]] Current current();
    void set_http(HttpSource http);  // under mu_
    [[nodiscard]] std::expected<void, Failure> request(const HttpSource& http, std::uint64_t start, std::uint64_t len,
                                                       const std::atomic<bool>* cancel, const std::function<bool(std::string_view)>& sink);
    // Asks the plugin, or waits for the answer to another worker that is asking already. False: it
    // isn't running.
    [[nodiscard]] Result<bool> renew(std::uint64_t generation, const Failure& f, const std::atomic<bool>* cancel, const std::atomic<bool>* cancel_question);
    [[nodiscard]] bool wait(std::chrono::milliseconds d, const std::atomic<bool>* cancel) const;

    const std::string uri_;
    const std::uint64_t size_;
    const AskRenewal ask_;
    const RemoteFileOptions options_;

    std::mutex mu_;
    std::condition_variable cv_;
    HttpSource http_;
    std::uint64_t generation_{0};  // counts the plugin's answers
    std::optional<Clock::time_point> renew_at_;
    Clock::time_point not_before_{};  // the plugin or the server asked for a pause
    bool asking_{false};
    std::optional<Error> refused_;  // the last answer
    int renewals_{0};               // in a row
};

struct StreamParams {
    std::uint64_t first_window{1u << 20};
    std::uint64_t max_window{16u << 20};
    int windows_ahead{2};
    int max_parallel{2};
};

class RemoteStream {
public:
    explicit RemoteStream(std::shared_ptr<RemoteFile> file, StreamParams params = {});
    ~RemoteStream();
    RemoteStream(const RemoteStream&) = delete;
    RemoteStream& operator=(const RemoteStream&) = delete;

    std::int64_t read(char* buf, std::uint64_t n);  // bytes, 0 at the end, -1 on an error or after cancel()
    std::int64_t seek(std::int64_t offset);         // the offset, or < 0 if it isn't in [0, size]
    [[nodiscard]] std::int64_t size() const noexcept { return static_cast<std::int64_t>(file_->size()); }
    void cancel();  // wakes blocked readers

    [[nodiscard]] std::optional<Error> error() const;
    [[nodiscard]] std::vector<std::uint64_t> window_sizes() const;  // for tests

private:
    struct Window {
        std::uint64_t start{0};
        std::uint64_t len{0};
        std::string data;
        bool inflight{true};
        bool failed{false};
    };
    void worker(const std::stop_token& st);
    [[nodiscard]] bool need_fetch_locked() const;
    void restart_locked(std::uint64_t at);
    void drop_consumed_locked();
    void fetch(std::uint64_t start, std::uint64_t len, std::uint64_t generation, const std::shared_ptr<std::atomic<bool>>& abort);

    const std::shared_ptr<RemoteFile> file_;
    const std::uint64_t size_;
    const StreamParams p_;

    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::map<std::uint64_t, Window> windows_;  // by start
    std::uint64_t pos_{0};
    std::uint64_t next_offset_{0};
    std::uint64_t next_size_;
    std::uint64_t generation_{0};
    std::shared_ptr<std::atomic<bool>> abort_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> over_{false};  // the same as cancelled_, for a question to the plugin
    int active_{0};  // workers since the last restart. One from before can still be asking the plugin.
    int allowed_{1};
    int starved_{0};
    bool cancelled_{false};
    std::optional<Error> error_;
    std::vector<std::uint64_t> sizes_;
    std::vector<std::jthread> workers_;
};

// Random access, for covers and for player.read. Keeps the last 256 KiB.
class RemoteRangeReader final : public RangeReader {
public:
    explicit RemoteRangeReader(std::shared_ptr<RemoteFile> file) : file_(std::move(file)) {}
    std::optional<std::size_t> read_at(std::uint64_t offset, std::span<std::byte> out) override;
    [[nodiscard]] std::uint64_t size() const noexcept override { return file_->size(); }

private:
    std::shared_ptr<RemoteFile> file_;
    std::uint64_t cache_start_{0};
    std::string cache_;
};

} // namespace mpvx::plugin
