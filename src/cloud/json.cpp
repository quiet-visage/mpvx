#include "cloud/json.hpp"

#include "cloud/http.hpp"
#include "cloud/wire/drive.hpp"
#include "cloud/wire/oauth.hpp"

namespace mpvx::cloud {

Error api_error_from(const HttpResponse& r) {
    Error e;
    e.http_status = r.status;
    std::string message;
    if (auto parsed = json::read<wire::ApiError>(r.body)) {
        if (parsed->error.errors && !parsed->error.errors->empty() && (*parsed->error.errors)[0].reason) {
            e.reason = *(*parsed->error.errors)[0].reason;
        }
        if (parsed->error.message) message = *parsed->error.message;
    } else if (auto oauth = json::read<wire::OAuthError>(r.body); oauth && !oauth->error.empty()) {
        e.reason = oauth->error;
        if (oauth->error_description) message = *oauth->error_description;
    }
    const std::string& why = e.reason;
    if (r.status == 401) {
        e.code = ErrorCode::NeedsSignIn;
        e.message = "Google asked mpvx to sign in again.";
    } else if (r.status == 404) {
        e.code = ErrorCode::NotFound;
        e.message = "This file is no longer available.";
    } else if (r.status == 429 || why == "rateLimitExceeded" || why == "userRateLimitExceeded") {
        e.code = ErrorCode::RateLimited;
        e.message = "Google is limiting requests right now. Try again in a moment.";
    } else if (why == "downloadQuotaExceeded") {
        e.code = ErrorCode::DownloadQuota;
        e.message = "Google has temporarily limited downloads of this file. Try again later.";
    } else if (why == "cannotDownloadAbusiveFile") {
        e.code = ErrorCode::AbusiveFile;
        e.message = "Google flagged this file as potentially harmful.";
    } else if (why == "storageQuotaExceeded") {
        e.code = ErrorCode::StorageFull;
        e.message = "Google Drive is full.";
    } else if (why == "invalid_grant") {
        e.code = ErrorCode::NeedsSignIn;
        e.message = "Google asked mpvx to sign in again.";
    } else if (why == "invalid_client" || why == "unauthorized_client") {
        e.code = ErrorCode::InvalidClient;
        e.message = "Your OAuth client was deleted or its secret changed.";
    } else {
        e.code = ErrorCode::Http;
        e.message = message.empty() ? std::format("Google Drive returned an error (HTTP {}).", r.status)
                                    : std::format("Google Drive: {}", message);
    }
    return e;
}

} // namespace mpvx::cloud
