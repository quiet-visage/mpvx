#include "cloud/token_provider.hpp"

#include "cloud/http.hpp"

namespace mpvx::cloud {

TokenProvider::TokenProvider(Refresher refresher, Clock clock, double backoff_scale)
    : refresher_(std::move(refresher))
    , clock_(clock ? std::move(clock) : Clock([] { return std::chrono::steady_clock::now(); }))
    , backoff_scale_(backoff_scale) {}

void TokenProvider::set_token(std::string token, int64_t expires_in) {
    std::lock_guard lock(mu_);
    token_ = std::move(token);
    expires_at_ = clock_() + std::chrono::seconds(expires_in) - std::chrono::seconds(300);
    last_error_.reset();
    failures_ = 0;
}

void TokenProvider::invalidate() {
    std::lock_guard lock(mu_);
    token_.clear();
    expires_at_ = {};
}

int TokenProvider::refresh_count() const {
    std::lock_guard lock(mu_);
    return refreshes_;
}

Result<std::string> TokenProvider::access_token() {
    std::promise<Result<std::string>> promise;
    std::shared_future<Result<std::string>> wait_on;
    bool leader = false;
    {
        std::lock_guard lock(mu_);
        const auto now = clock_();
        if (!token_.empty() && now < expires_at_) return token_;
        if (inflight_) {
            wait_on = *inflight_;
        } else {
            // Permanent failures stick until sign-in; network failures until the backoff ends.
            if (last_error_ && (last_error_->code == ErrorCode::NeedsSignIn ||
                                last_error_->code == ErrorCode::InvalidClient || now < next_try_)) {
                return std::unexpected(*last_error_);
            }
            leader = true;
            wait_on = promise.get_future().share();
            inflight_ = wait_on;
            ++refreshes_;
        }
    }
    if (!leader) return wait_on.get();

    // Leader: refresh without holding the lock.
    auto r = refresher_();
    Result<std::string> out = r ? Result<std::string>(r->first) : std::unexpected(r.error());
    std::optional<Error> notify;
    bool recovered = false;
    {
        std::lock_guard lock(mu_);
        if (r) {
            token_ = r->first;
            expires_at_ = clock_() + std::chrono::seconds(r->second) - std::chrono::seconds(300);
            recovered = last_error_.has_value();
            last_error_.reset();
            failures_ = 0;
        } else {
            token_.clear();
            last_error_ = r.error();
            if (r.error().code != ErrorCode::NeedsSignIn && r.error().code != ErrorCode::InvalidClient) {
                // 1 s → 60 s with jitter, but never sooner than 1 s.
                const auto d = std::max(std::chrono::milliseconds(static_cast<int64_t>(1000 * backoff_scale_)),
                                        backoff_delay(failures_, std::chrono::seconds(1), std::chrono::seconds(60),
                                                      backoff_scale_));
                next_try_ = clock_() + d;
                ++failures_;
            }
            notify = r.error();
        }
        inflight_.reset();
    }
    promise.set_value(out);
    if (on_refresh_result && (notify || recovered)) on_refresh_result(notify);
    return out ? Result<std::string>(std::move(*out)) : std::unexpected(std::move(out.error()));
}

} // namespace mpvx::cloud
