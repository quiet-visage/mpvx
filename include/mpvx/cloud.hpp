#pragma once

// Google Drive (docs/google-drive-spec.md). Public facade of the mpvx_cloud library: domain types
// and CloudService. No glaze or curl types appear here (§9.1); wire DTOs live in src/cloud/wire/.
//
// Threads (§3.2): every CloudService method is safe to call from the GUI thread (T0) and never
// blocks it. Network, Secret Service and process work runs on the service's own threads; results
// arrive through callbacks on those threads, so the app re-posts them to T0.

#include "mpvx/cloud_uri.hpp"
#include "mpvx/library_source.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct mpv_handle;

namespace mpvx::cloud {

// --- Errors -----------------------------------------------------------------------------------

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
    FileChanged,    // Content-Range total differs from the size at open (§5.3)
    StorageFull,    // 403 storageQuotaExceeded
    Cancelled,
    Parse,          // malformed JSON or response
    Invalid,        // bad input (import validation, IDs)
    Unsupported,    // no account, feature missing in this build
    Process,        // yt-dlp failed
    DiskFull,
    Refused,        // live stream, DRM (§7.2)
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

// Overridable for tests (§12: fake_google on 127.0.0.1).
struct Endpoints {
    std::string auth = "https://accounts.google.com/o/oauth2/v2/auth";
    std::string token = "https://oauth2.googleapis.com/token";
    std::string revoke = "https://oauth2.googleapis.com/revoke";
    std::string api = "https://www.googleapis.com/drive/v3";
    std::string upload = "https://www.googleapis.com/upload/drive/v3";
};

// --- Accounts (§4.2) ---------------------------------------------------------------------------

enum class AccountState : uint8_t { Connected, Refreshing, Offline, NeedsSignIn, Removing };
enum class ScopeSet : uint8_t {
    ReadAndAppFiles,  // drive.readonly + drive.file (default)
    Full,             // drive (opt-in upgrade, §7.8)
};

struct OAuthClient {
    std::string id;         // short local slug, "c1"
    std::string client_id;  // "<num>-<hash>.apps.googleusercontent.com"
    std::string label;      // project_id from the JSON, editable
};

struct Account {
    std::string id;  // Drive permissionId
    std::string client;
    std::string email;
    std::string display_name;
    std::string photo_url;
    std::filesystem::path avatar_path;  // cached avatar, empty until fetched
    ScopeSet scopes{ScopeSet::ReadAndAppFiles};
    bool can_read{false};
    bool can_write{false};
    AccountState state{AccountState::NeedsSignIn};
    std::string status_message;  // "Unlock your keyring to continue", reconnect reasons
    std::string mpvx_folder_id;
    std::vector<std::string> app_folders;  // folders mpvx created (drive.file can write there)
    // The account's mpvx folder was added as a library folder once (never re-added after removal).
    bool library_setup_done{false};
    int64_t added_at{0};
    int64_t last_used_at{0};
    uint64_t quota_limit{0};  // 0 = unlimited / unknown
    uint64_t quota_usage{0};
};

struct SaveTarget {
    std::string account;
    std::string folder_id;  // empty = the mpvx folder (created on first save)
    std::string folder_name;
    friend bool operator==(const SaveTarget&, const SaveTarget&) = default;
};

// Drive folder browser rows (§6.7).
struct FolderEntry {
    std::string id;
    std::string name;
    bool app_created{false};  // created by mpvx (drive.file can always write here)
    bool writable{true};      // false: "Needs full Drive access" (§7.8)
};
struct SharedDrive {
    std::string id;
    std::string name;
};

// --- Transfers (§7.10) -------------------------------------------------------------------------

enum class TransferState : uint8_t { Queued, Resolving, Downloading, Uploading, Paused, Failed, Done, Cancelled };
enum class TransferKind : uint8_t { Direct, Staged, Copy };

struct TransferView {
    std::string id;
    std::string title;
    std::string account;
    std::string account_email;
    std::string folder_name;
    TransferKind kind{TransferKind::Direct};
    TransferState state{TransferState::Queued};
    uint64_t total_bytes{0};       // 0 = unknown
    uint64_t done_bytes{0};        // phase progress: downloaded (staged prepare) or uploaded
    bool preparing{false};         // staged: still in the yt-dlp phase
    double speed_bps{0};
    double eta_s{-1};
    std::string error_message;
    std::string diagnostic;        // last lines of yt-dlp output (Details)
    std::string drive_file_id;
    std::string web_view_link;
    std::string thumbnail_url;
    int64_t updated_at{0};
};

// Save request (§7.1): a page URL for yt-dlp, or a Drive link (files.copy, §7.11).
struct SaveRequest {
    std::string url;
    std::string title;          // optional; resolved title wins
    SaveTarget target;
    std::string format;         // yt-dlp -f expression; empty = config default
    std::string ytdl_json;      // mpv's json-subprocess-result stdout, when saving what plays
    bool into_playlist_folder{true};
    std::vector<int> playlist_entries;  // selected entry indexes; empty = all
    bool allow_duplicate{false};
};

struct PlaylistPreview {
    std::string title;
    std::vector<std::string> entries;  // entry titles, playlist order
};

struct DuplicateInfo {
    std::string file_id;
    std::string folder_name;
    std::string web_view_link;
    int64_t created_at{0};
};

// Preferences the service reads (a copy of config.toml's [cloud], §8.1).
struct CloudPrefs {
    bool enabled{true};
    std::string save_format;          // empty = bv*+ba/b
    bool mp4_container{false};
    bool save_subtitles{true};
    std::vector<std::string> subtitle_languages;
    int max_active_transfers{1};
    bool resume_transfers_on_start{true};
    std::filesystem::path staging_dir;  // empty = $XDG_CACHE_HOME/mpvx/staging
    std::string ytdlp_path;             // empty = PATH
    std::string cookies_from_browser;   // "" = none
    bool frame_thumbnails{true};
};

struct CloudOptions {
    std::filesystem::path state_dir;  // cloud-accounts.json, transfers.json, cloud-secrets.json
    std::filesystem::path cache_dir;  // drive/<acct>.index.json, avatars, staging
    Endpoints endpoints;
    // Opens the sign-in page. Default: portal OpenURI, then xdg-open (§4.3 step 4).
    std::function<void(const std::string& url)> open_browser;
    // Tests: force the 0600 file secret store instead of the Secret Service.
    bool force_file_secrets{false};
    // Tests: a fixed loopback port 0 is always used; this bounds the sign-in wait (§4.3: 5 min).
    int signin_timeout_s{300};
    // Tests: zero disables backoff sleeps.
    double backoff_scale{1.0};
};

template <typename T>
using Callback = std::function<void(Result<T>)>;

class CloudService {
public:
    static std::shared_ptr<CloudService> create(CloudOptions options);
    virtual ~CloudService() = default;

    // Stops every thread, aborts streams and transfers (transfers resume at next start).
    virtual void shutdown() = 0;

    // Fired (from a service thread) whenever accounts, clients, transfers or index state change.
    // Coalesce on the GUI side.
    virtual void set_on_changed(std::function<void()> fn) = 0;
    // Fired when Drive library content changed (index page published, delta applied).
    virtual void set_on_library_changed(std::function<void()> fn) = 0;
    // Fired when a transfer finishes or fails (for desktop notifications).
    virtual void set_on_transfer_finished(std::function<void(const TransferView&)> fn) = 0;
    virtual void set_prefs(CloudPrefs prefs) = 0;

    // --- Snapshots (thread-safe copies) ---
    [[nodiscard]] virtual std::vector<OAuthClient> clients() const = 0;
    [[nodiscard]] virtual std::vector<Account> accounts() const = 0;
    [[nodiscard]] virtual std::optional<Account> account(std::string_view id) const = 0;
    [[nodiscard]] virtual std::optional<SaveTarget> default_target() const = 0;
    [[nodiscard]] virtual bool keyring_fallback() const = 0;  // secrets in the 0600 file (§4.6)
    [[nodiscard]] virtual bool signing_in() const = 0;
    [[nodiscard]] virtual bool can_save() const = 0;  // some Connected account has can_write
    [[nodiscard]] virtual std::string ytdlp_version() const = 0;  // "" = not found
    [[nodiscard]] virtual bool ffmpeg_available() const = 0;

    // --- Clients & accounts (§4) ---
    // Imports client_secret.json contents. Same client_id again replaces the stored secret.
    virtual void import_client(std::string json, Callback<std::string> done) = 0;
    virtual void add_client(std::string client_id, std::string client_secret, std::string label,
                            Callback<std::string> done) = 0;
    virtual void rename_client(std::string id, std::string label) = 0;
    virtual void remove_client(std::string id, Callback<void> done) = 0;  // refused while accounts use it
    // Loopback + PKCE sign-in (§4.3). `reconnect` names an existing account (login_hint).
    virtual void sign_in(std::string client_id, std::optional<std::string> reconnect, ScopeSet scopes,
                         Callback<Account> done) = 0;
    virtual void cancel_sign_in() = 0;
    virtual void remove_account(std::string account, Callback<void> done) = 0;
    virtual void set_default_target(SaveTarget target) = 0;
    // The account's app-created "mpvx" folder in My Drive (created on first use). It is both the
    // default save target and the default Drive library folder.
    virtual void ensure_mpvx_folder(std::string account, Callback<std::string> done) = 0;
    virtual void mark_library_setup(std::string account) = 0;
    // About + delta sync for every account (Refresh Drive now, focus, timers).
    // `force` = the user asked; otherwise at most once a minute and not for accounts that need a
    // sign-in.
    virtual void refresh(bool force) = 0;
    // Checks the accounts that went Offline again and syncs those that are back.
    virtual void recheck_offline() = 0;

    // --- Streaming (§5) ---
    // Registers the gdrive:// protocol on an mpv handle, right after mpv_initialize. The player's
    // handle also gets force-media-title set to the Drive file name (§5.2).
    virtual void register_gdrive(mpv_handle* handle, bool is_player = false) = 0;
    // The user-facing reason the last open/read of `uri` failed, or nullopt.
    [[nodiscard]] virtual std::optional<Error> last_stream_error(std::string_view uri) const = 0;
    // "Play anyway" for a file Google flagged (§5.6); remembered for this session.
    virtual void acknowledge_abuse(std::string_view file_id) = 0;
    // A Drive share link → gdrive://<acct>/file/<id> or …/folder/<id> (§5.7).
    virtual void resolve_drive_link(std::string url, Callback<CloudUri> done) = 0;
    // Sidecar subtitles next to a playing Drive file (§5.8): gdrive:// URIs.
    virtual void find_sidecar_subtitles(std::string uri, Callback<std::vector<std::string>> done) = 0;

    // --- Library (§6) ---
    [[nodiscard]] virtual std::shared_ptr<LibrarySource> make_source(std::string_view root_uri) = 0;
    // Display name and detail for a gdrive:// root ("My Drive", "me@example.com").
    [[nodiscard]] virtual std::pair<std::string, std::string> describe_root(std::string_view root_uri) const = 0;
    // Folder browser (§6.7). `parent`: "root", "shared-with-me", "drive:<id>" or a folder id.
    virtual void list_folders(std::string account, std::string parent, Callback<std::vector<FolderEntry>> done) = 0;
    virtual void list_shared_drives(std::string account, Callback<std::vector<SharedDrive>> done) = 0;
    virtual void create_folder(std::string account, std::string parent, std::string name,
                               Callback<FolderEntry> done) = 0;
    // Accounts that can read `file_id`, most recently used first (Continue Watching routing, §6.8).
    [[nodiscard]] virtual std::vector<std::string> accounts_with_file(std::string_view file_id) const = 0;
    [[nodiscard]] virtual std::string web_view_link(std::string_view uri) const = 0;

    // --- Save to Drive (§7) ---
    virtual void check_duplicate(SaveRequest req, Callback<std::optional<DuplicateInfo>> done) = 0;
    virtual void preview_playlist(std::string url, Callback<std::optional<PlaylistPreview>> done) = 0;
    virtual void save(SaveRequest req, Callback<std::vector<std::string>> done) = 0;  // transfer ids
    virtual void pause_transfer(std::string id) = 0;
    virtual void resume_transfer(std::string id) = 0;
    virtual void cancel_transfer(std::string id) = 0;
    virtual void retry_transfer(std::string id) = 0;
    virtual void remove_transfer(std::string id) = 0;
    [[nodiscard]] virtual std::vector<TransferView> transfers() const = 0;
    [[nodiscard]] virtual bool transfers_read_only() const = 0;  // another mpvx owns transfers.json
};

[[nodiscard]] std::string_view state_label(AccountState s) noexcept;
// Desktop notification through the portal Notification interface (§7.12). Non-blocking.
void desktop_notify(std::string title, std::string body);
// Opens a URL with the portal OpenURI (xdg-open fallback). Non-blocking.
void open_external(std::string url);
[[nodiscard]] std::string format_bytes(uint64_t bytes);

} // namespace mpvx::cloud
