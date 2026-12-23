#pragma once

// Drive v3 wire DTOs (docs/google-drive-spec.md §9.2). Only the fields mpvx uses; unknown keys
// are ignored by kWireRead. Drive sends int64 values as JSON strings (size, durationMillis).

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::cloud::wire {

struct User {
    std::string permissionId;
    std::optional<std::string> emailAddress;
    std::optional<std::string> displayName;
    std::optional<std::string> photoLink;
};

struct StorageQuota {
    std::optional<std::string> limit;
    std::optional<std::string> usage;
};

struct About {
    User user;
    std::optional<StorageQuota> storageQuota;
};

struct VideoMediaMetadata {
    std::optional<int64_t> width;
    std::optional<int64_t> height;
    std::optional<std::string> durationMillis;
};

struct ShortcutDetails {
    std::string targetId;
    std::optional<std::string> targetMimeType;
};

struct File {
    std::string id;
    std::optional<std::string> name;
    std::optional<std::string> mimeType;
    std::optional<std::string> size;
    std::optional<std::string> md5Checksum;
    std::optional<std::string> modifiedTime;
    std::optional<std::string> createdTime;
    std::optional<std::vector<std::string>> parents;
    std::optional<std::string> thumbnailLink;
    std::optional<VideoMediaMetadata> videoMediaMetadata;
    std::optional<ShortcutDetails> shortcutDetails;
    std::optional<std::string> driveId;
    std::optional<bool> trashed;
    std::optional<std::string> webViewLink;
    std::optional<std::string> headRevisionId;
    std::optional<std::map<std::string, std::string>> appProperties;
};

struct FileList {
    std::optional<std::string> nextPageToken;
    std::optional<bool> incompleteSearch;
    std::vector<File> files;
};

struct Change {
    std::optional<std::string> fileId;
    std::optional<bool> removed;
    std::optional<File> file;
    std::optional<std::string> driveId;
    std::optional<std::string> changeType;
};

struct ChangeList {
    std::optional<std::string> nextPageToken;
    std::optional<std::string> newStartPageToken;
    std::vector<Change> changes;
};

struct StartPageToken {
    std::string startPageToken;
};

struct SharedDrive {
    std::string id;
    std::optional<std::string> name;
};

struct DriveList {
    std::optional<std::string> nextPageToken;
    std::vector<SharedDrive> drives;
};

struct ThumbnailHint {
    std::string image;  // base64url
    std::string mimeType;
};
struct ContentHints {
    std::optional<ThumbnailHint> thumbnail;
};

// Metadata for uploads and files.copy (§7.8, §7.11).
struct UploadMeta {
    std::string name;
    std::optional<std::string> mimeType;
    std::optional<std::vector<std::string>> parents;
    std::optional<std::string> description;
    std::optional<std::map<std::string, std::string>> appProperties;
    std::optional<ContentHints> contentHints;
};

struct NewFolder {
    std::string name;
    std::string mimeType{"application/vnd.google-apps.folder"};
    std::optional<std::vector<std::string>> parents;
};

struct ApiErrorItem {
    std::optional<std::string> reason;
    std::optional<std::string> message;
};
struct ApiErrorBody {
    std::optional<int64_t> code;
    std::optional<std::string> message;
    std::optional<std::vector<ApiErrorItem>> errors;
    std::optional<std::string> status;
};
struct ApiError {
    ApiErrorBody error;
};

} // namespace mpvx::cloud::wire
