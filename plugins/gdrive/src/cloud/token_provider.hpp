#pragma once

// Per-account access tokens (docs/google-drive-spec.md §4.4).
//
// - Expiry on the monotonic clock: now + expires_in - 300 s (suspend and clock changes don't matter).
// - Single-flight: concurrent callers share one refresh (std::shared_future). The first caller
//   performs it on its own (service) thread; nothing does I/O while holding the mutex.
// - Network failures back off exponentially (1 s → 60 s, jitter); until the next attempt is due,
//   callers get the last error immediately instead of hammering the token endpoint.

#include "cloud/types.hpp"

#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>

namespace mpvx::cloud {

class TokenProvider {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    // Performs one refresh. Returns access token + expires_in, or an Error (NeedsSignIn,
    // InvalidClient, Network…).
    using Refresher = std::function<Result<std::pair<std::string, int64_t>>()>;

    TokenProvider(Refresher refresher, Clock clock = {}, double backoff_scale = 1.0);

    // Never call from the GUI thread: may wait for a refresh.
    [[nodiscard]] Result<std::string> access_token();
    // How long the token of the last access_token() is still accepted. 0 = there is none.
    [[nodiscard]] std::chrono::seconds valid_for() const;
    // Seeds a token from sign-in (expires_in seconds from now).
    void set_token(std::string token, int64_t expires_in);
    // Drops the cached token (after a 401); the next access_token() refreshes.
    void invalidate();
    [[nodiscard]] int refresh_count() const;

    // Called (outside the lock) when a refresh fails with NeedsSignIn / InvalidClient / Network,
    // and with nullopt when a refresh succeeds after failing.
    std::function<void(const std::optional<Error>&)> on_refresh_result;

private:
    Refresher refresher_;
    Clock clock_;
    double backoff_scale_;

    mutable std::mutex mu_;
    std::string token_;
    std::chrono::steady_clock::time_point expires_at_{};
    std::optional<std::shared_future<Result<std::string>>> inflight_;
    std::optional<Error> last_error_;
    std::chrono::steady_clock::time_point next_try_{};
    int failures_{0};
    int refreshes_{0};
};

} // namespace mpvx::cloud
