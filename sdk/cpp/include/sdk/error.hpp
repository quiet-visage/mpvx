#pragma once

// Errors of the HTTP, JSON and process helpers, and of everything built on them.

#include <cstdint>
#include <expected>
#include <string>
#include <utility>

namespace mpvx::sdk {

enum class ErrorCode : uint8_t {
    Network,        // connection failed, reset, DNS (transient)
    Timeout,
    Http,           // other HTTP failure (status in http_status)
    NeedsSignIn,    // invalid_grant, or a second 401
    InvalidClient,  // OAuth client deleted or its secret changed
    RateLimited,    // 403 rateLimitExceeded / userRateLimitExceeded / 429 after retries
    DownloadQuota,  // 403 downloadQuotaExceeded
    AbusiveFile,    // 403 cannotDownloadAbusiveFile
    NotFound,       // 404
    FileChanged,    // Content-Range total differs from the size at open (docs/google-drive-spec.md §5.3)
    StorageFull,    // 403 storageQuotaExceeded
    Cancelled,
    Parse,          // malformed JSON or response
    Invalid,        // bad input (import validation, IDs)
    Unsupported,    // no account, feature missing in this build
    Process,        // yt-dlp failed
    DiskFull,
    Refused,        // live stream, DRM (docs/google-drive-spec.md §7.2)
};

struct Error {
    ErrorCode code{ErrorCode::Http};
    std::string message;   // user-facing sentence
    long http_status{0};
    std::string reason;    // Google's errors[0].reason, OAuth "error", yt-dlp ERROR line

    Error() = default;
    Error(ErrorCode c, std::string m, long status = 0, std::string r = {})
        : code(c), message(std::move(m)), http_status(status), reason(std::move(r)) {}
};

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline std::unexpected<Error> fail(ErrorCode c, std::string message, long status = 0,
                                                 std::string reason = {}) {
    return std::unexpected(Error{c, std::move(message), status, std::move(reason)});
}

} // namespace mpvx::sdk
