#pragma once

// The library and the queue (docs/plugin-system-spec.md §5.6).

#include <optional>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

struct Item {
    std::string item, title, kind;  // kind: video or folder
    std::optional<double> duration, position;
    std::optional<bool> watched;
    std::optional<std::string> folder;
    std::optional<int> index;       // only in playlists.get: the position in the playlist, from 0
    std::optional<bool> available;  // false: the file of a playlist's video is gone; absent otherwise
};
struct SearchParams {
    std::string query;
    std::optional<std::string> cursor;
    std::optional<int> limit;
};
struct ListParams {
    std::optional<std::string> folder, cursor;
    std::optional<int> limit;
};
struct ContinueWatchingParams {
    std::optional<std::string> cursor;
    std::optional<int> limit;
};
struct ItemsResult {
    std::vector<Item> items;
    std::optional<std::string> cursor;  // absent = last page
};
struct SetWatchedParams {  // with the permission history.write
    std::vector<std::string> items;  // videos
    bool watched{false};
};
struct QueueResult {
    std::vector<Item> items;
    std::optional<int> current;
};
struct QueueAddParams {
    std::string item;
    std::optional<bool> next;
};
struct QueueRemoveParams {  // also of queue.play
    int index{0};
    std::string item;  // both must match
};
struct PlaylistInfo {
    std::string playlist, name;
    std::uint64_t count{0};
    std::optional<bool> read_only;  // true: written by a newer mpvx, so it can't be changed; absent otherwise
};
struct PlaylistsResult {  // the last changed first
    std::vector<PlaylistInfo> playlists;
};
struct PlaylistGetParams {
    std::string playlist;
    std::optional<std::string> cursor;
    std::optional<int> limit;
};
struct PlaylistPlayParams {
    std::string playlist;
    std::optional<int> index;  // in the playlist; absent = the first one that can be played
    std::optional<std::string> item;  // with `index`: both must match
};
// Changes, with the permission playlists.write
struct PlaylistCreateParams {
    std::string name;
    std::optional<std::vector<std::string>> items;
};
struct PlaylistCreateResult {
    std::string playlist;
    std::uint64_t added{0};
};
struct PlaylistAddParams {
    std::string playlist;
    std::vector<std::string> items;
};
struct PlaylistAddResult {
    std::uint64_t added{0};
};
struct PlaylistRemoveParams {  // an entry, not the playlist
    std::string playlist;
    int index{0};
    std::string item;  // both must match
};
struct PlaylistMoveParams {
    std::string playlist;
    int index{0};
    std::string item;  // both must match
    int to{0};         // its index afterwards; behind the end = the last one
};
struct PlaylistRenameParams {
    std::string playlist, name;
};
struct PlaylistIdParams {  // of playlists.delete and playlists.restore
    std::string playlist;
};

} // namespace mpvx::plugin::wire
