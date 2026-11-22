#pragma once

// yt-dlp info dict DTOs (docs/google-drive-spec.md §7.2–7.4). Only what plan_transfer and the
// executors use.

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::cloud::wire::ytdlp {

struct Fragment {
    std::optional<std::string> url;
    std::optional<std::string> path;
};

struct Format {
    std::optional<std::string> format_id;
    std::optional<std::string> url;
    std::optional<std::string> ext;
    std::optional<std::string> protocol;
    std::optional<double> filesize;
    std::optional<double> filesize_approx;
    std::optional<std::string> vcodec;
    std::optional<std::string> acodec;
    std::optional<bool> has_drm;
    std::optional<std::map<std::string, std::string>> http_headers;
    std::optional<std::vector<Fragment>> fragments;
};

struct Subtitle {
    std::optional<std::string> ext;
    std::optional<std::string> url;
};

struct InfoDict {
    std::optional<std::string> id;
    std::optional<std::string> title;
    std::optional<std::string> ext;
    std::optional<std::string> url;
    std::optional<std::string> protocol;
    std::optional<std::string> format_id;
    std::optional<std::string> webpage_url;
    std::optional<std::string> original_url;
    std::optional<std::string> extractor_key;
    std::optional<std::string> thumbnail;
    std::optional<std::string> _type;
    std::optional<bool> is_live;
    std::optional<std::string> live_status;
    std::optional<bool> has_drm;
    std::optional<double> filesize;
    std::optional<double> filesize_approx;
    std::optional<std::map<std::string, std::string>> http_headers;
    std::optional<std::vector<Fragment>> fragments;
    std::optional<std::vector<Format>> requested_formats;
    std::optional<std::string> vcodec;
    std::optional<std::string> acodec;
};

struct PlaylistEntry {
    std::optional<std::string> id;
    std::optional<std::string> url;
    std::optional<std::string> title;
    std::optional<std::string> webpage_url;
};

struct Playlist {
    std::optional<std::string> _type;
    std::optional<std::string> title;
    std::optional<std::string> id;
    std::optional<std::vector<PlaylistEntry>> entries;
};

} // namespace mpvx::cloud::wire::ytdlp
