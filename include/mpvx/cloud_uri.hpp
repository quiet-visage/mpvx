#pragma once

// gdrive:// URI scheme (docs/google-drive-spec.md §3.3). Pure parsing and formatting with no
// cloud dependencies: the config codec and the library need it even in builds without cloud
// support, so that gdrive:// roots in config.toml are validated and round-trip unchanged.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mpvx {

enum class CloudUriKind : uint8_t {
    File,          // gdrive://<acct>/file/<fileId>
    Root,          // gdrive://<acct>/root
    Folder,        // gdrive://<acct>/folder/<folderId>
    Drive,         // gdrive://<acct>/drive/<sharedDriveId>
    SharedWithMe,  // gdrive://<acct>/shared-with-me
};

struct CloudUri {
    CloudUriKind kind{CloudUriKind::Root};
    std::string account;  // Drive permissionId
    std::string id;       // empty for Root and SharedWithMe

    [[nodiscard]] bool is_library_root() const noexcept { return kind != CloudUriKind::File; }
    friend bool operator==(const CloudUri&, const CloudUri&) = default;
};

inline constexpr std::string_view kGdriveScheme = "gdrive://";
inline constexpr std::size_t kMaxDriveIdLength = 256;

// [A-Za-z0-9_-]{1,256}. Drive IDs and permissionIds are checked against this before they go
// into a URL, so a URI can never inject into a request path (§3.3, §10.7).
[[nodiscard]] constexpr bool is_drive_id(std::string_view s) noexcept {
    if (s.empty() || s.size() > kMaxDriveIdLength) return false;
    for (char c : s) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '-';
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] constexpr bool is_gdrive_uri(std::string_view s) noexcept { return s.starts_with(kGdriveScheme); }

[[nodiscard]] std::optional<CloudUri> parse_cloud_uri(std::string_view s) noexcept;
[[nodiscard]] std::string format_cloud_uri(const CloudUri& u);

// Watch-history key for a Drive file (§6.8): "gdrive:<fileId>", without the account.
[[nodiscard]] std::string drive_history_key(std::string_view file_id);

} // namespace mpvx
