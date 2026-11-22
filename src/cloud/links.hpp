#pragma once

// Drive share links (docs/google-drive-spec.md §5.7). Pure parsing; fuzzed as fuzz_drive_link.

#include <optional>
#include <string>
#include <string_view>

namespace mpvx::cloud {

struct DriveLink {
    bool folder{false};
    std::string id;
};

// https://drive.google.com/file/d/<id>/…, …/open?id=<id>, …/uc?id=<id>&…, …/drive/folders/<id>
// (also with /u/<n>/ and docs.google.com). IDs are checked against the §3.3 charset.
[[nodiscard]] std::optional<DriveLink> parse_drive_link(std::string_view url);

} // namespace mpvx::cloud
