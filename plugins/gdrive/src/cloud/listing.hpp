#pragma once

// What Drive's lists of files mean to a video player (docs/google-drive-spec.md §6.3): which files
// are asked for, and what they are.

#include "cloud/drive_api.hpp"
#include "mpvx/library_source.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::cloud {

enum class NodeKind : uint8_t { Folder, Video, Subtitle, Image, Shortcut };

struct IndexNode {
    std::string id;
    std::string name;
    std::string mime;
    std::vector<std::string> parents;
    NodeKind kind{NodeKind::Video};
    uint64_t size{0};
    int64_t mtime_ns{0};
    std::string md5;
    std::string thumb;  // thumbnailLink (expires after a few hours; never written to the cache)
    std::optional<MediaHint> hint;
    std::string drive_id;
    std::string target;       // shortcut target id
    std::string target_mime;  // shortcut target mime
};

// Classifies a Drive file; nullopt = not indexed (junk).
[[nodiscard]] std::optional<NodeKind> classify(std::string_view name, std::string_view mime);
[[nodiscard]] std::optional<IndexNode> node_from_wire(const wire::File& f);
[[nodiscard]] int64_t parse_rfc3339_ns(std::string_view s);

// "user" (My Drive + shared with me) or "drive:<sharedDriveId>".
using Corpus = std::string;
[[nodiscard]] std::string drive_of(const Corpus& c);  // "" for "user"

// Every folder of a corpus, or every file that may be a video, a subtitle or a cover.
[[nodiscard]] ListQuery listing_query(const Corpus& corpus, bool folders);

} // namespace mpvx::cloud
