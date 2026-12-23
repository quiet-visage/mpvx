#pragma once

// Google accounts, transfers and settings (docs/google-drive-spec.md). Used by mpvx's built-in
// Google Drive and by the plugin, until the plugin replaces it (docs/plugin-system-spec.md §13).

#include "sdk/error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::cloud {

// --- Errors -----------------------------------------------------------------------------------

using sdk::Error;
using sdk::ErrorCode;
using sdk::fail;
using sdk::Result;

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

[[nodiscard]] std::string_view state_label(AccountState s) noexcept;

inline constexpr std::size_t kMaxDriveIdLength = 256;

// [A-Za-z0-9_-]{1,256}. Drive's IDs are checked before they go into an address, so that they can't
// change the rest of it (§3.3, §10.7).
[[nodiscard]] constexpr bool is_drive_id(std::string_view s) noexcept {
    if (s.empty() || s.size() > kMaxDriveIdLength) return false;
    for (const char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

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

// The user's settings (docs/google-drive-spec.md §8.1).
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

} // namespace mpvx::cloud
