#include "plugin/remote_stream.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>

namespace mpvx::plugin {

using namespace std::chrono_literals;

namespace {

constexpr std::chrono::milliseconds kMaxRetryAfter = 30s;
constexpr std::string_view kChanged = "The file changed. Open it again to play the new version.";

[[nodiscard]] std::optional<std::uint64_t> number(std::string_view s) {
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

// "bytes 0-99/1000" for a request that starts at `start`. "*" stands for an unknown size.
[[nodiscard]] bool is_our_range(std::string_view header, std::uint64_t start, std::uint64_t size) {
    constexpr std::string_view kBytes = "bytes ";
    if (!header.starts_with(kBytes)) return false;
    header.remove_prefix(kBytes.size());
    const auto dash = header.find('-'), slash = header.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash) return false;
    const std::string_view total = header.substr(slash + 1);
    return number(header.substr(0, dash)) == start && (total == "*" || number(total) == size);
}

[[nodiscard]] Error final_error(std::string text) {
    Error e;
    e.code = ErrorCode::Unavailable;
    e.message = text;
    e.user_message = std::move(text);
    return e;
}
[[nodiscard]] std::unexpected<Error> cancelled() { return fail(ErrorCode::Cancelled, "cancelled"); }
[[nodiscard]] bool is_set(const std::atomic<bool>* flag) { return flag && flag->load(); }

} // namespace

// --- RemoteFile ---------------------------------------------------------------------------------

RemoteFile::RemoteFile(std::string uri, std::uint64_t size, HttpSource http, AskRenewal renew, RemoteFileOptions options)
    : uri_(std::move(uri)), size_(size), ask_(std::move(renew)), options_(std::move(options)) {
    set_http(std::move(http));
}

void RemoteFile::set_http(HttpSource http) {
    renew_at_.reset();
    if (http.expires_in_s && std::isfinite(*http.expires_in_s)) {
        // Early enough for the answer to arrive in time.
        const double lifetime = std::clamp(*http.expires_in_s, 1.0, 1e9);
        const double after = lifetime < 120 ? lifetime / 2 : lifetime - 60;
        renew_at_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(after * options_.time_scale));
    }
    http_ = std::move(http);
}

RemoteFile::Current RemoteFile::current() {
    std::lock_guard lock(mu_);
    Current c{http_, generation_, renew_at_ && !asking_ && Clock::now() >= *renew_at_};
    if (c.renew_early) renew_at_.reset();  // once: if it fails, the old headers may still work
    return c;
}

bool RemoteFile::wait(std::chrono::milliseconds d, const std::atomic<bool>* cancel) const {
    return sdk::sleep_cancellable(std::chrono::duration_cast<std::chrono::milliseconds>(d * options_.time_scale), cancel);
}

std::expected<void, RemoteFile::Failure> RemoteFile::request(const HttpSource& http, std::uint64_t start, std::uint64_t len, const std::atomic<bool>* cancel,
                                                             const std::function<bool(std::string_view)>& sink) {
    using Kind = Failure::Kind;
    sdk::HttpRequest req;
    req.headers = {std::format("Range: bytes={}-{}", start, start + len - 1), "Accept-Encoding: identity"};
    req.compressed = false;
    req.cancel = cancel;
    req.timeout_ms = 0;
    req.low_speed_seconds = 20;
    bool changed = false, stopped = false;
    std::uint64_t got = 0;
    req.on_head = [&](const sdk::HttpResponse& h) {
        if (h.status == 206) {
            changed = !is_our_range(h.header("content-range"), start, size_);
        } else {  // all of the file: fine only for a read from its start
            const auto total = number(h.header("content-length"));
            changed = h.status != 200 || start != 0 || (total && *total != size_);
        }
        return !changed;
    };
    req.on_data = [&](std::string_view chunk) {
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(chunk.size(), len - got));
        got += take;
        stopped = take > 0 && !sink(chunk.substr(0, take));
        return !stopped && take == chunk.size();
    };
    const auto r = http_get(http, options_.stream_hosts, std::move(req), options_.allow_loopback_http);
    std::expected<void, Failure> out;
    if (changed) {
        out = std::unexpected(Failure{Kind::Final, 0, {}, {}, std::string(kChanged)});
    } else if (stopped || is_set(cancel)) {
        out = std::unexpected(Failure{Kind::Cancelled, 0, {}, {}, {}});
    } else if (got >= len) {
        return out;  // perhaps by ending a longer reply
    } else if (!r) {
        const bool refused = r.error().code == sdk::ErrorCode::Refused;
        out = std::unexpected(Failure{refused ? Kind::Final : Kind::Transient, 0, {}, {}, r.error().message});
    } else if (r->status == 416 || r->status == 200 || r->status == 206) {
        return out;  // the end of the file, or a shorter piece than asked for
    } else {
        Failure f{Kind::Final, static_cast<int>(r->status), r->body.substr(0, kMaxRenewBody), {}, std::format("The server answered with an error ({}).", r->status)};
        if (r->status >= 500) f.kind = Kind::Transient;
        if (r->status >= 400 && r->status < 500) f.kind = Kind::AskPlugin;
        if (const auto s = number(r->header("retry-after"))) f.retry_after_s = static_cast<std::int64_t>(std::min<std::uint64_t>(*s, 86'400));
        out = std::unexpected(std::move(f));
    }
    return out;
}

Result<bool> RemoteFile::renew(std::uint64_t generation, const Failure& f, const std::atomic<bool>* cancel, const std::atomic<bool>* cancel_question) {
    Result<bool> out = true;
    std::unique_lock lock(mu_);
    const bool waited = asking_;
    while (asking_ && !is_set(cancel)) cv_.wait_for(lock, 20ms);
    if (asking_) {
        out = cancelled();
    } else if (waited && refused_) {
        out = std::unexpected(*refused_);
    } else if (generation_ == generation && renewals_ >= kMaxRenewals) {
        out = std::unexpected(final_error(f.message.empty() ? "The video can't be loaded." : f.message));
    }
    if (!out || generation_ != generation) return out;  // or somebody else has the answer already
    asking_ = true;
    refused_.reset();
    RenewRequest ask{uri_, f.status, f.body, renewals_ + 1, f.retry_after_s};
    lock.unlock();
    auto answer = ask_(ask, cancel_question ? cancel_question : cancel);
    lock.lock();
    asking_ = false;
    if (!answer) {
        if (answer.error().user_message.empty() && answer.error().code != ErrorCode::Cancelled) answer.error().user_message = "The video can't be loaded.";
        refused_ = answer.error();
        out = std::unexpected(answer.error());
    } else if (answer->no_plugin) {
        out = false;
    } else {
        ++generation_;
        ++renewals_;
        // Not sooner than the server said, but at most 30 s: somebody is watching.
        auto pause = std::clamp<std::chrono::milliseconds>(answer->retry_after.value_or(0ms), 0ms, kMaxRetryAfter);
        if (f.retry_after_s) pause = std::max(pause, std::min<std::chrono::milliseconds>(std::chrono::seconds(*f.retry_after_s), kMaxRetryAfter));
        not_before_ = Clock::now() + std::chrono::duration_cast<Clock::duration>(pause * options_.time_scale);
        if (answer->http) set_http(std::move(*answer->http));
    }
    lock.unlock();
    cv_.notify_all();
    return out;
}

Result<void> RemoteFile::fetch(std::uint64_t start, std::uint64_t len, const std::atomic<bool>* cancel, const std::function<bool(std::string_view)>& sink,
                               const std::atomic<bool>* cancel_question) {
    using Kind = Failure::Kind;
    if (!cancel) cancel = options_.closing.get();
    if (start >= size_) return {};
    len = std::min(len, size_ - start);
    const auto budget = std::chrono::duration_cast<Clock::duration>(options_.retry_budget);
    auto deadline = Clock::now() + budget;
    std::uint64_t done = 0;
    int attempt = 0;
    const auto counted = [&](std::string_view chunk) {
        done += chunk.size();
        return sink(chunk);
    };
    while (done < len) {
        if (is_set(cancel)) return cancelled();
        Current c = current();
        if (c.renew_early) {
            // If it fails, the old headers are used until they stop working.
            if (const auto r = renew(c.generation, {}, cancel, cancel_question); !r && r.error().code == ErrorCode::Cancelled) return cancelled();
            c = current();
        }
        Clock::time_point not_before;
        {
            std::lock_guard lock(mu_);
            not_before = not_before_;
        }
        while (Clock::now() < not_before) {
            if (is_set(cancel)) return cancelled();
            std::this_thread::sleep_for(std::min<Clock::duration>(20ms, not_before - Clock::now()));
        }
        const std::uint64_t before = done;
        const auto r = request(c.http, start + done, len - done, cancel, counted);
        if (done > before) {
            deadline = Clock::now() + budget;
            attempt = 0;
            std::lock_guard lock(mu_);
            renewals_ = 0;
        }
        if (r) {
            if (done == before) return {};  // the file ends here
            continue;
        }
        const Failure& f = r.error();
        if (f.kind == Kind::Cancelled) return cancelled();
        if (f.kind == Kind::Final) return std::unexpected(final_error(f.message));
        if (f.kind == Kind::AskPlugin) {
            const auto renewed = renew(c.generation, f, cancel, cancel_question);
            if (!renewed) return std::unexpected(renewed.error());
            if (*renewed) {
                deadline = Clock::now() + budget;
                continue;
            }
            // The plugin isn't running: it may be back before the time is up.
        }
        if (Clock::now() >= deadline) return std::unexpected(final_error(f.message));
        auto pause = sdk::backoff_delay(attempt++, 250ms, 4s);
        if (f.retry_after_s) pause = std::max(pause, std::min<std::chrono::milliseconds>(std::chrono::seconds(*f.retry_after_s), kMaxRetryAfter));
        if (!wait(pause, cancel)) return cancelled();
    }
    return {};
}

// --- RemoteStream -------------------------------------------------------------------------------

RemoteStream::RemoteStream(std::shared_ptr<RemoteFile> file, StreamParams params)
    : file_(std::move(file)), size_(file_->size()), p_(params), next_size_(params.first_window) {
    for (int i = 0; i < p_.max_parallel; ++i) {
        workers_.emplace_back([this](const std::stop_token& st) { worker(st); });
    }
}

RemoteStream::~RemoteStream() {
    {
        std::lock_guard lock(mu_);
        cancelled_ = over_ = true;
        abort_->store(true);
    }
    for (auto& w : workers_) w.request_stop();
    cv_.notify_all();
    workers_.clear();
}

void RemoteStream::cancel() {
    {
        std::lock_guard lock(mu_);
        cancelled_ = over_ = true;
        abort_->store(true);
        if (!error_) error_ = cancelled().error();
    }
    cv_.notify_all();
}

std::optional<Error> RemoteStream::error() const {
    std::lock_guard lock(mu_);
    return error_;
}

std::vector<std::uint64_t> RemoteStream::window_sizes() const {
    std::lock_guard lock(mu_);
    return sizes_;
}

bool RemoteStream::need_fetch_locked() const {
    if (cancelled_ || error_ || next_offset_ >= size_ || active_ >= allowed_) return false;
    const auto ahead = std::ranges::count_if(windows_, [&](const auto& w) { return w.first + w.second.len > pos_; });  // with the one being read
    return ahead <= p_.windows_ahead;
}

void RemoteStream::restart_locked(std::uint64_t at) {
    ++generation_;
    abort_->store(true);
    abort_ = std::make_shared<std::atomic<bool>>(false);
    windows_.clear();
    pos_ = at;
    next_offset_ = at;
    next_size_ = p_.first_window;
    starved_ = 0;
    allowed_ = 1;
    active_ = 0;
}

void RemoteStream::drop_consumed_locked() {
    for (auto it = windows_.begin(); it != windows_.end() && it->first + it->second.len <= pos_ && !it->second.inflight;) it = windows_.erase(it);
}

void RemoteStream::worker(const std::stop_token& st) {
    while (!st.stop_requested()) {
        std::uint64_t start = 0, len = 0, generation = 0;
        std::shared_ptr<std::atomic<bool>> abort;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, st, [this] { return need_fetch_locked(); });
            if (st.stop_requested() || cancelled_) return;
            start = next_offset_;
            len = std::min(next_size_, size_ - start);
            next_offset_ += len;
            next_size_ = std::min(next_size_ * 2, p_.max_window);
            Window& w = windows_[start];
            w = Window{start, len, {}, true, false};
            w.data.reserve(static_cast<std::size_t>(len));
            generation = generation_;
            abort = abort_;
            ++active_;
            sizes_.push_back(len);
        }
        fetch(start, len, generation, abort);
        {
            std::lock_guard lock(mu_);
            if (generation == generation_) --active_;
        }
        cv_.notify_all();
    }
}

void RemoteStream::fetch(std::uint64_t start, std::uint64_t len, std::uint64_t generation, const std::shared_ptr<std::atomic<bool>>& abort) {
    // The window, or nullptr if the reader went elsewhere.
    const auto window = [&]() -> Window* {
        if (generation != generation_ || cancelled_) return nullptr;
        const auto it = windows_.find(start);
        return it == windows_.end() ? nullptr : &it->second;
    };
    const auto r = file_->fetch(start, len, abort.get(), [&](std::string_view chunk) {
        {
            std::lock_guard lock(mu_);
            Window* w = window();
            if (!w) return false;
            w->data.append(chunk);
        }
        cv_.notify_all();
        return true;
    }, &over_);
    std::lock_guard lock(mu_);
    Window* w = window();
    if (!w) return;
    w->inflight = false;
    if (r) {
        w->len = w->data.size();  // shorter if the file ended early
        if (w->len < len) next_offset_ = size_;
        return;
    }
    w->failed = true;
    if (!error_) error_ = r.error();
}

std::int64_t RemoteStream::read(char* buf, std::uint64_t n) {
    std::unique_lock lock(mu_);
    bool waited = false;
    while (true) {
        if (cancelled_) return -1;
        if (pos_ >= size_) return 0;
        auto it = windows_.upper_bound(pos_);
        if (it != windows_.begin()) --it;
        if (it == windows_.end() || it->first > pos_ || pos_ >= it->first + it->second.len) {
            if (error_) return -1;
            if (next_offset_ >= size_ && active_ == 0) return 0;  // the file ended early
            // A worker fetches next_offset_ next. Anything else is a gap: start again there.
            if (next_offset_ != pos_) restart_locked(pos_);
            cv_.notify_all();
            cv_.wait(lock);
            continue;
        }
        const Window& w = it->second;
        const std::uint64_t off = pos_ - w.start;
        if (off < w.data.size()) {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(n, w.data.size() - off));
            std::memcpy(buf, w.data.data() + off, take);
            pos_ += take;
            drop_consumed_locked();
            if (waited && ++starved_ >= 2) allowed_ = p_.max_parallel;
            cv_.notify_all();
            return static_cast<std::int64_t>(take);
        }
        if (w.failed || (error_ && !w.inflight)) return -1;
        waited = true;  // it caught up with the download
        cv_.wait(lock);
    }
}

std::int64_t RemoteStream::seek(std::int64_t offset) {
    constexpr std::uint64_t kSoon = 4u << 20;
    std::lock_guard lock(mu_);
    if (offset < 0 || static_cast<std::uint64_t>(offset) > size_) return -1;
    const auto to = static_cast<std::uint64_t>(offset);
    // In a window that is there, or will be soon: just move.
    const auto near = std::ranges::find_if(windows_, [&](const auto& entry) {
        const Window& w = entry.second;
        return to >= w.start && to < w.start + w.len && !w.failed && (!w.inflight || to <= w.start + w.data.size() + kSoon);
    });
    if (near != windows_.end()) {
        pos_ = to;
        drop_consumed_locked();
    } else {
        restart_locked(to);
        error_.reset();  // seeking tries again
    }
    cv_.notify_all();
    return offset;
}

// --- RemoteRangeReader --------------------------------------------------------------------------

std::optional<std::size_t> RemoteRangeReader::read_at(std::uint64_t offset, std::span<std::byte> out) {
    if (offset >= size() || out.empty()) return std::size_t{0};
    const std::uint64_t end = std::min<std::uint64_t>(size(), offset + out.size());
    if (offset < cache_start_ || end > cache_start_ + cache_.size()) {
        std::string data;
        const auto r = file_->fetch(offset, std::max<std::uint64_t>(out.size(), 256u << 10), nullptr, [&](std::string_view chunk) {
            data.append(chunk);
            return true;
        });
        if (!r) return std::nullopt;
        cache_start_ = offset;
        cache_ = std::move(data);
    }
    const auto at = static_cast<std::size_t>(offset - cache_start_);
    if (at >= cache_.size()) return std::size_t{0};
    const std::size_t n = std::min(out.size(), cache_.size() - at);
    std::memcpy(out.data(), cache_.data() + at, n);
    return n;
}

} // namespace mpvx::plugin
