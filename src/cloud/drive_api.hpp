#pragma once

// Drive v3 calls (docs/google-drive-spec.md §4.3, §6.3–6.4, §7.7, §7.11) with the §5.6 retry
// policy. Blocking; service threads only.

#include "cloud/http.hpp"
#include "cloud/token_provider.hpp"
#include "cloud/wire/drive.hpp"

#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace mpvx::cloud {

inline constexpr std::string_view kFolderMime = "application/vnd.google-apps.folder";
inline constexpr std::string_view kShortcutMime = "application/vnd.google-apps.shortcut";

// Fields requested for index candidates (§6.3), reused by changes.list (§6.4).
inline constexpr std::string_view kCandidateFields =
    "id,name,mimeType,size,md5Checksum,modifiedTime,parents,thumbnailLink,driveId,trashed,"
    "videoMediaMetadata(width,height,durationMillis),shortcutDetails(targetId,targetMimeType)";

struct ListQuery {
    std::string q;
    std::string fields;            // e.g. "nextPageToken,incompleteSearch,files(id,name)"
    std::string page_token;
    std::string corpora{"user"};   // "user" | "drive"
    std::string drive_id;          // corpora=drive
    int page_size{1000};
    std::string order_by;
};

struct UploadProgress {
    bool done{false};
    uint64_t confirmed{0};        // bytes Drive has (308 Range: bytes=0-n → n+1)
    std::optional<wire::File> file;
};

class DriveApi {
public:
    DriveApi(Endpoints ep, std::shared_ptr<TokenProvider> tokens, double backoff_scale = 1.0,
             const std::atomic<bool>* cancel = nullptr);

    // Authorized request with retries: 401 → invalidate + retry once; 429/rate 403 → backoff
    // (0.5 s → 16 s, 6 tries); 5xx/network → backoff (4 tries). Non-retryable statuses return the
    // response; callers turn them into errors with api_error_from.
    // retry_transient = false for streamed bodies: a retry would re-deliver bytes already sunk.
    [[nodiscard]] Result<HttpResponse> call(HttpRequest req, bool auth = true, bool retry_transient = true);
    // call() + require 2xx + parse.
    template <typename T>
    [[nodiscard]] Result<T> call_json(HttpRequest req);

    Result<wire::About> about();
    Result<wire::File> get_file(std::string_view id, std::string_view fields);
    Result<wire::FileList> list(const ListQuery& q);
    Result<wire::DriveList> drives(std::string_view page_token);
    Result<std::string> start_page_token(std::string_view drive_id = {});
    Result<wire::ChangeList> changes(std::string_view page_token, std::string_view drive_id = {});
    Result<wire::File> create_folder(std::string_view name, std::string_view parent);
    Result<wire::File> copy(std::string_view id, const wire::UploadMeta& meta);
    Result<wire::File> multipart_upload(const wire::UploadMeta& meta, std::string_view mime, std::string_view bytes);
    Result<wire::FileList> find_by_app_property(std::string_view key, std::string_view value);

    // Resumable upload (§7.7).
    Result<std::string> start_resumable(const wire::UploadMeta& meta, std::string_view mime,
                                        std::optional<uint64_t> total);
    Result<UploadProgress> put_chunk(const std::string& session, uint64_t offset, std::string_view data,
                                     std::optional<uint64_t> total);
    Result<UploadProgress> query_upload(const std::string& session, std::optional<uint64_t> total);

    // Thumbnail bytes (tier 0, §6.6): Bearer header, size suffix replaced by =s<max_dim>.
    Result<std::string> fetch_thumbnail(std::string_view thumbnail_link, uint32_t max_dim = 320);
    Result<std::string> fetch_url(std::string_view url, bool auth, std::size_t max_bytes);

    [[nodiscard]] const Endpoints& endpoints() const noexcept { return ep_; }
    [[nodiscard]] TokenProvider& tokens() noexcept { return *tokens_; }

private:
    Endpoints ep_;
    std::shared_ptr<TokenProvider> tokens_;
    double backoff_scale_;
    const std::atomic<bool>* cancel_;
};

// "…=s220" → "…=s<max_dim>" (or appends it).
[[nodiscard]] std::string thumbnail_at_size(std::string_view link, uint32_t max_dim);
[[nodiscard]] std::string thumbnail_at_320(std::string_view link);
// Content-Range "bytes a-b/total" → total (nullopt if '*' or malformed).
[[nodiscard]] std::optional<uint64_t> content_range_total(std::string_view header);
// Range "bytes=0-n" → n+1 confirmed bytes.
[[nodiscard]] std::optional<uint64_t> confirmed_from_range(std::string_view header);
[[nodiscard]] std::optional<uint64_t> parse_u64(std::string_view s);

} // namespace mpvx::cloud
