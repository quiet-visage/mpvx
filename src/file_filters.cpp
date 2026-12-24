// Portable picker helpers: file-type filters, start folder, file:// URI decoding.
// The pickers themselves are per platform (src/platform/<p>/file_dialog_*.cpp).
#include "mpvx/file_dialog.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <span>

namespace mpvx {

namespace {

constexpr std::array<std::string_view, 9> k_video_extensions{
    "mp4", "mkv", "webm", "mov", "avi", "m4v", "ts", "flv", "wmv"};
constexpr std::array<std::string_view, 8> k_subtitle_extensions{
    "srt", "ass", "ssa", "vtt", "sub", "idx", "sup", "smi"};

[[nodiscard]] FileFilter make_filter(std::string name, std::span<const std::string_view> extensions) {
    FileFilter filter{.name = std::move(name), .globs = {}};
    filter.globs.reserve(extensions.size() * 2);
    // Picker globs are case-sensitive, so list the upper-case spelling as well.
    for (const auto ext : extensions) {
        filter.globs.push_back(std::format("*.{}", ext));
    }
    for (const auto ext : extensions) {
        std::string upper(ext);
        for (auto& c : upper) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            }
        }
        filter.globs.push_back(std::format("*.{}", upper));
    }
    return filter;
}

[[nodiscard]] FileFilter all_files_filter() {
    return FileFilter{.name = "All files", .globs = {"*"}};
}

[[nodiscard]] int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

} // namespace

std::vector<FileFilter> video_file_filters() {
    return {make_filter("Video files", k_video_extensions), all_files_filter()};
}

std::vector<FileFilter> subtitle_file_filters() {
    return {make_filter("Subtitle files", k_subtitle_extensions), all_files_filter()};
}

bool is_subtitle_file(std::string_view name) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string_view ext = name.substr(dot + 1);
    const auto same = [](char a, char b) { return a == b || (a >= 'A' && a <= 'Z' && a - 'A' + 'a' == b); };
    return std::ranges::any_of(k_subtitle_extensions, [&](std::string_view known) { return std::ranges::equal(ext, known, same); });
}

std::vector<std::string> picker_mime_types(const DialogRequest& request) {
    if (request.directory || request.filters.empty() || request.filters.front().globs.empty()) return {"*/*"};
    bool all_video = true;
    bool all_json = true;
    for (const std::string& glob : request.filters.front().globs) {
        if (!glob.starts_with("*.")) return {"*/*"};
        std::string ext = glob.substr(2);
        for (auto& c : ext) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        all_video = all_video && std::ranges::find(k_video_extensions, ext) != k_video_extensions.end();
        all_json = all_json && ext == "json";
    }
    if (all_video) return {"video/*"};
    // Downloaded JSON files are often typed as plain text or as unknown binary data.
    if (all_json) return {"application/json", "text/plain", "application/octet-stream"};
    // Subtitles and other types have no dependable MIME types on Android.
    return {"*/*"};
}

std::string picker_start_dir_for(std::string_view media_path) {
    if (media_path.empty() || media_path.contains("://")) {
        return {};
    }
    std::error_code ec;
    const auto dir = std::filesystem::absolute(std::filesystem::path(media_path), ec).parent_path();
    if (ec || dir.empty() || !std::filesystem::is_directory(dir, ec) || ec) {
        return {};
    }
    return dir.string();
}

std::optional<std::string> file_uri_to_path(std::string_view uri) {
    constexpr std::string_view scheme = "file://";
    if (!uri.starts_with(scheme)) {
        return std::nullopt;
    }
    uri.remove_prefix(scheme.size());
    const auto slash = uri.find('/');
    if (slash == std::string_view::npos) {
        return std::nullopt;
    }
    const auto host = uri.substr(0, slash);
    if (!host.empty() && host != "localhost") {
        return std::nullopt;
    }
    uri.remove_prefix(slash);

    std::string path;
    path.reserve(uri.size());
    for (size_t i = 0; i < uri.size(); ++i) {
        char c = uri[i];
        if (c == '%') {
            if (i + 2 >= uri.size()) {
                return std::nullopt;
            }
            const int hi = hex_value(uri[i + 1]);
            const int lo = hex_value(uri[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            c = static_cast<char>((hi << 4) | lo);
            i += 2;
        }
        if (c == '\0') {
            return std::nullopt;
        }
        path.push_back(c);
    }
    return path;
}

} // namespace mpvx
