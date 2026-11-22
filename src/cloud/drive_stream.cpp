#include "cloud/drive_stream.hpp"

#include <algorithm>
#include <cstring>

namespace mpvx::cloud {

Result<void> fetch_range(DriveApi& api, std::string_view file_id, uint64_t size, uint64_t start, uint64_t len,
                         bool acknowledge_abuse, const std::atomic<bool>* cancel,
                         const std::function<bool(std::string_view)>& sink) {
    if (len == 0) return {};
    HttpRequest req;
    req.url = std::format("{}/files/{}?alt=media&supportsAllDrives=true{}", api.endpoints().api, file_id,
                          acknowledge_abuse ? "&acknowledgeAbuse=true" : "");
    req.headers = {std::format("Range: bytes={}-{}", start, start + len - 1)};
    req.cancel = cancel;
    req.timeout_ms = 0;
    req.low_speed_seconds = 20;
    std::optional<Error> integrity;
    uint64_t delivered = 0;
    req.on_head = [&](const HttpResponse& h) {
        if (h.status == 206) {
            const auto total = content_range_total(h.header("content-range"));
            if (total && *total != size) {
                integrity = Error{ErrorCode::FileChanged, "This file changed on Drive. Reopen it to play the new version."};
                return false;
            }
            return true;
        }
        // A 200 means the server ignored Range: fine only for a read from byte 0.
        if (h.status == 200 && start == 0) return true;
        integrity = Error{ErrorCode::Http, "Google Drive ignored the requested byte range."};
        return false;
    };
    req.on_data = [&](std::string_view chunk) {
        if (delivered >= len) return false;
        const std::size_t take = static_cast<std::size_t>(std::min<uint64_t>(chunk.size(), len - delivered));
        delivered += take;
        if (!sink(chunk.substr(0, take))) return false;
        return delivered < len || take == chunk.size();
    };
    auto r = api.call(std::move(req), /*auth=*/true, /*retry_transient=*/false);
    if (integrity) return std::unexpected(*integrity);
    if (!r) {
        // The sink stopping after `len` bytes of a 200 counts as success.
        if (r.error().code == ErrorCode::Cancelled && delivered >= len && !(cancel && cancel->load())) return {};
        return std::unexpected(r.error());
    }
    if (r->status == 416) return {};  // past the end: EOF
    if (r->status != 206 && r->status != 200) return std::unexpected(api_error_from(*r));
    return {};
}

// --- DriveStream -------------------------------------------------------------------------------

DriveStream::DriveStream(std::shared_ptr<DriveApi> api, std::string file_id, uint64_t size, bool acknowledge_abuse,
                         StreamParams params)
    : api_(std::move(api)), file_id_(std::move(file_id)), size_(size), acknowledge_abuse_(acknowledge_abuse), p_(params),
      next_size_(params.first_window) {
    for (int i = 0; i < p_.max_parallel; ++i) {
        workers_.emplace_back([this](std::stop_token st) { worker(st); });
    }
}

DriveStream::~DriveStream() {
    {
        std::lock_guard lock(mu_);
        cancelled_ = true;
        abort_->store(true);
    }
    for (auto& w : workers_) w.request_stop();
    cv_.notify_all();
    workers_.clear();  // joins (close_fn: request_stop + join, §5.5)
}

void DriveStream::cancel() {
    {
        std::lock_guard lock(mu_);
        cancelled_ = true;
        abort_->store(true);
        if (!error_) error_ = Error{ErrorCode::Cancelled, "Cancelled."};
    }
    cv_.notify_all();
}

std::optional<Error> DriveStream::error() const {
    std::lock_guard lock(mu_);
    return error_;
}

int DriveStream::requests_started() const {
    std::lock_guard lock(mu_);
    return requests_;
}

std::vector<uint64_t> DriveStream::window_sizes() const {
    std::lock_guard lock(mu_);
    return sizes_;
}

bool DriveStream::need_fetch_locked() const {
    if (cancelled_ || error_ || next_offset_ >= size_ || active_ >= allowed_) return false;
    // Windows at or beyond the one being read.
    int ahead = 0;
    for (const auto& [start, w] : windows_) {
        if (start + w.len > pos_) ++ahead;
    }
    return ahead <= p_.windows_ahead;
}

void DriveStream::restart_locked(uint64_t at) {
    ++generation_;
    abort_->store(true);
    abort_ = std::make_shared<std::atomic<bool>>(false);
    windows_.clear();
    pos_ = at;
    next_offset_ = at;
    next_size_ = p_.first_window;
    starved_ = 0;
    allowed_ = 1;
}

void DriveStream::worker(std::stop_token st) {
    while (!st.stop_requested()) {
        uint64_t start = 0;
        uint64_t len = 0;
        uint64_t gen = 0;
        std::shared_ptr<std::atomic<bool>> abort;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, st, [this] { return need_fetch_locked(); });
            if (st.stop_requested() || cancelled_) return;
            start = next_offset_;
            len = std::min(next_size_, size_ - start);
            next_offset_ += len;
            next_size_ = std::min(next_size_ * 2, p_.max_window);
            windows_[start] = Window{start, len, {}, true, false};
            windows_[start].data.reserve(static_cast<std::size_t>(len));
            gen = generation_;
            abort = abort_;
            ++active_;
            ++requests_;
            sizes_.push_back(len);
        }
        fetch(start, len, gen, std::move(abort));
        {
            std::lock_guard lock(mu_);
            --active_;
        }
        cv_.notify_all();
    }
}

void DriveStream::fetch(uint64_t start, uint64_t len, uint64_t gen, std::shared_ptr<std::atomic<bool>> abort) {
    const auto deadline = std::chrono::steady_clock::now() + p_.retry_budget;
    int attempt = 0;
    while (true) {
        uint64_t have = 0;
        {
            std::lock_guard lock(mu_);
            if (gen != generation_ || cancelled_) return;
            auto it = windows_.find(start);
            if (it == windows_.end()) return;
            have = it->second.data.size();
        }
        if (have >= len) break;
        auto r = fetch_range(*api_, file_id_, size_, start + have, len - have, acknowledge_abuse_, abort.get(),
                             [&](std::string_view chunk) {
                                 {
                                     std::lock_guard lock(mu_);
                                     if (gen != generation_ || cancelled_) return false;
                                     auto it = windows_.find(start);
                                     if (it == windows_.end()) return false;
                                     it->second.data.append(chunk);
                                 }
                                 cv_.notify_all();
                                 return true;
                             });
        if (r) {
            std::lock_guard lock(mu_);
            auto it = windows_.find(start);
            if (gen == generation_ && it != windows_.end() && it->second.data.size() < len) {
                // 416 / short body at the end of the file: shrink the window to what exists.
                it->second.len = it->second.data.size();
                next_offset_ = std::min(next_offset_, size_);
            }
            break;
        }
        const ErrorCode c = r.error().code;
        const bool transient = c == ErrorCode::Network || c == ErrorCode::Timeout || c == ErrorCode::RateLimited ||
                               (c == ErrorCode::Http && r.error().http_status >= 500);
        if (c == ErrorCode::Cancelled || abort->load()) return;
        if (!transient || std::chrono::steady_clock::now() >= deadline) {
            std::lock_guard lock(mu_);
            if (gen != generation_) return;
            if (auto it = windows_.find(start); it != windows_.end()) it->second.failed = true;
            if (!error_) error_ = r.error();
            break;
        }
        if (!sleep_cancellable(backoff_delay(attempt++, std::chrono::milliseconds(250), std::chrono::seconds(4),
                                             p_.backoff_scale),
                               abort.get())) {
            return;
        }
    }
    std::lock_guard lock(mu_);
    if (auto it = windows_.find(start); it != windows_.end() && gen == generation_) it->second.inflight = false;
}

int64_t DriveStream::read(char* buf, uint64_t n) {
    std::unique_lock lock(mu_);
    bool waited_on_inflight = false;
    while (true) {
        if (cancelled_) return -1;
        if (pos_ >= size_) return 0;
        auto it = windows_.upper_bound(pos_);
        if (it != windows_.begin()) --it;
        const bool covers = it != windows_.end() && it->first <= pos_ && pos_ < it->first + it->second.len;
        if (!covers) {
            if (error_) return -1;
            // The planner fetches next_offset_ next; anything else means pos_ is in a gap, so
            // slow start restarts there.
            if (next_offset_ != pos_) restart_locked(pos_);
            cv_.notify_all();
            cv_.wait(lock);
            continue;
        }
        Window& w = it->second;
        const uint64_t off = pos_ - w.start;
        if (off < w.data.size()) {
            const uint64_t take = std::min<uint64_t>(n, w.data.size() - off);
            std::memcpy(buf, w.data.data() + off, static_cast<std::size_t>(take));
            pos_ += take;
            // Drop windows entirely behind the reader.
            for (auto d = windows_.begin(); d != windows_.end() && d->first + d->second.len <= pos_ && !d->second.inflight;) {
                d = windows_.erase(d);
            }
            if (waited_on_inflight && ++starved_ >= 2 && allowed_ < p_.max_parallel) allowed_ = p_.max_parallel;
            cv_.notify_all();
            return static_cast<int64_t>(take);
        }
        if (w.failed || (error_ && !w.inflight)) return -1;
        waited_on_inflight = true;  // the reader caught up with the window being fetched
        cv_.wait(lock);
    }
}

int64_t DriveStream::seek(int64_t offset) {
    std::lock_guard lock(mu_);
    if (offset < 0 || static_cast<uint64_t>(offset) > size_) return -1;
    const auto off = static_cast<uint64_t>(offset);
    // Inside a buffered window, or in an in-flight one close enough to arrive soon: just move.
    for (const auto& [start, w] : windows_) {
        if (off >= start && off < start + w.len && !w.failed &&
            (off <= start + w.data.size() + (4u << 20) || !w.inflight)) {
            pos_ = off;
            for (auto d = windows_.begin(); d != windows_.end() && d->first + d->second.len <= pos_ && !d->second.inflight;) {
                d = windows_.erase(d);
            }
            cv_.notify_all();
            return offset;
        }
    }
    restart_locked(off);
    if (error_ && error_->code != ErrorCode::FileChanged) error_.reset();  // a seek gets a fresh try
    cv_.notify_all();
    return offset;
}

// --- DriveRangeReader --------------------------------------------------------------------------

DriveRangeReader::DriveRangeReader(std::shared_ptr<DriveApi> api, std::string file_id, uint64_t size)
    : api_(std::move(api)), file_id_(std::move(file_id)), size_(size) {}

std::optional<std::size_t> DriveRangeReader::read_at(uint64_t offset, std::span<std::byte> out) {
    if (offset >= size_ || out.empty()) return std::size_t{0};
    const uint64_t want_end = std::min<uint64_t>(size_, offset + out.size());
    if (!(offset >= cache_start_ && want_end <= cache_start_ + cache_.size())) {
        const uint64_t len = std::min<uint64_t>(size_ - offset, std::max<uint64_t>(out.size(), 256u << 10));
        std::string data;
        auto r = fetch_range(*api_, file_id_, size_, offset, len, false, nullptr, [&](std::string_view c) {
            data.append(c);
            return true;
        });
        if (!r) return std::nullopt;
        cache_start_ = offset;
        cache_ = std::move(data);
    }
    const uint64_t rel = offset - cache_start_;
    const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(out.size(), cache_.size() - rel));
    std::memcpy(out.data(), cache_.data() + rel, n);
    return n;
}

} // namespace mpvx::cloud
