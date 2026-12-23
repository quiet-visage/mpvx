#include "cloud/listing.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <ctime>
#include <format>
#include <initializer_list>

namespace mpvx::cloud {

namespace {

[[nodiscard]] bool ext_is(std::string_view name, std::initializer_list<std::string_view> exts) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos) return false;
    std::string ext(name.substr(dot));
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return std::ranges::find(exts, std::string_view(ext)) != exts.end();
}

[[nodiscard]] std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The same as mpvx::is_supported_video_extension(), which plugins can't use.
[[nodiscard]] bool is_video_name(std::string_view name) {
    return name.rfind('.') != 0 && ext_is(name, {".mp4", ".mkv", ".webm", ".mov", ".avi", ".m4v", ".ts", ".flv", ".wmv"});
}

} // namespace

int64_t parse_rfc3339_ns(std::string_view s) {
    // 2024-05-01T12:34:56.789Z
    if (s.size() < 20) return 0;
    auto num = [&](std::size_t off, std::size_t len) {
        int v = 0;
        std::from_chars(s.data() + off, s.data() + off + len, v);
        return v;
    };
    std::tm tm{};
    tm.tm_year = num(0, 4) - 1900;
    tm.tm_mon = num(5, 2) - 1;
    tm.tm_mday = num(8, 2);
    tm.tm_hour = num(11, 2);
    tm.tm_min = num(14, 2);
    tm.tm_sec = num(17, 2);
    const int64_t secs = static_cast<int64_t>(timegm(&tm));
    int64_t frac_ns = 0;
    if (s.size() > 20 && s[19] == '.') {
        int64_t scale = 100'000'000;
        for (std::size_t i = 20; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && scale > 0; ++i) {
            frac_ns += (s[i] - '0') * scale;
            scale /= 10;
        }
    }
    return secs * 1'000'000'000 + frac_ns;
}

std::optional<NodeKind> classify(std::string_view name, std::string_view mime) {
    if (mime == kFolderMime) return NodeKind::Folder;
    if (mime == kShortcutMime) return NodeKind::Shortcut;
    // Drive often labels .mkv and friends application/octet-stream: the extension decides (§6.3).
    if (is_video_name(name) || mime.starts_with("video/")) return NodeKind::Video;
    if (ext_is(name, {".srt", ".ass", ".ssa", ".vtt", ".sub"})) return NodeKind::Subtitle;
    if (mime.starts_with("image/") || ext_is(name, {".jpg", ".jpeg", ".png", ".webp"})) {
        const std::string l = lower(name);
        if (l.starts_with("cover.") || l.starts_with("poster.") || l.starts_with("folder.") ||
            ext_is(name, {".jpg", ".jpeg", ".png", ".webp"})) {
            return NodeKind::Image;
        }
    }
    return std::nullopt;
}

std::optional<IndexNode> node_from_wire(const wire::File& f) {
    if (!is_drive_id(f.id) || !f.name) return std::nullopt;
    const std::string mime = f.mimeType.value_or("");
    auto kind = classify(*f.name, mime);
    if (!kind) return std::nullopt;
    IndexNode n;
    n.id = f.id;
    n.name = *f.name;
    n.mime = mime;
    n.kind = *kind;
    if (f.parents) n.parents = *f.parents;
    if (f.size) n.size = parse_u64(*f.size).value_or(0);
    if (f.modifiedTime) n.mtime_ns = parse_rfc3339_ns(*f.modifiedTime);
    n.md5 = f.md5Checksum.value_or("");
    n.thumb = f.thumbnailLink.value_or("");
    n.drive_id = f.driveId.value_or("");
    if (f.videoMediaMetadata) {
        MediaHint h;
        if (f.videoMediaMetadata->durationMillis) {
            h.duration_sec = static_cast<double>(parse_u64(*f.videoMediaMetadata->durationMillis).value_or(0)) / 1000.0;
        }
        h.width = static_cast<uint32_t>(f.videoMediaMetadata->width.value_or(0));
        h.height = static_cast<uint32_t>(f.videoMediaMetadata->height.value_or(0));
        if (h.duration_sec > 0 || h.width > 0) n.hint = h;
    }
    if (f.shortcutDetails) {
        n.target = f.shortcutDetails->targetId;
        n.target_mime = f.shortcutDetails->targetMimeType.value_or("");
        if (!is_drive_id(n.target)) return std::nullopt;
    }
    return n;
}

std::string drive_of(const Corpus& c) { return c.starts_with("drive:") ? c.substr(6) : std::string(); }

ListQuery listing_query(const Corpus& corpus, bool folders) {
    static constexpr std::string_view kFolderQ = "mimeType = 'application/vnd.google-apps.folder' and trashed = false";
    static constexpr std::string_view kCandidateQ =
        "(mimeType contains 'video/' or mimeType = 'application/octet-stream' or "
        "mimeType = 'application/vnd.google-apps.shortcut' or mimeType contains 'text/' or "
        "mimeType = 'application/x-subrip' or (mimeType contains 'image/' and (name contains 'cover' or "
        "name contains 'poster' or name contains 'folder'))) and trashed = false";
    ListQuery q;
    q.q = folders ? kFolderQ : kCandidateQ;
    q.fields = folders ? "nextPageToken,incompleteSearch,files(id,name,mimeType,parents,driveId)"
                       : std::format("nextPageToken,incompleteSearch,files({})", kCandidateFields);
    if (const std::string drive = drive_of(corpus); !drive.empty()) {
        q.corpora = "drive";
        q.drive_id = drive;
    }
    return q;
}

} // namespace mpvx::cloud
