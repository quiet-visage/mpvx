#pragma once

// Finding videos in the library without changing what the picker shows
// (docs/plugin-system-spec.md §5.6). No Slint: plugins use it too.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mpvx {

struct LibraryQuery {
    enum class Kind : uint8_t { List, Search, ContinueWatching, Playlist };
    Kind kind{Kind::List};
    std::string text;    // Search
    std::string folder;  // List: a LibraryEntry::path; "" = the top. Playlist: its ID
    std::size_t offset{0}, limit{50};
};

struct LibraryEntry {
    std::string path;  // what mpv opens, or a folder's own name for itself (an address, for remote ones)
    std::string title;
    std::string folder;  // the one it is in; "" at the top, and outside the library
    bool is_folder{false};
    double duration{0}, position{0};  // seconds; 0 = unknown, or not started
    bool watched{false};
    bool available{true};  // false: the file of a playlist's entry is gone
};

struct LibraryPage {
    std::vector<LibraryEntry> entries;
    bool more{false};  // there are entries after these
};

// Why the player's file can't be read as one.
enum class OpenRangeError : uint8_t {
    NotAFile,     // for example a web page that yt-dlp opened
    Metered,      // the network is, and the file is remote
    Unavailable,  // gone, or its service can't be reached
};

} // namespace mpvx
