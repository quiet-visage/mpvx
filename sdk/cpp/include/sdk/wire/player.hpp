#pragma once

// The player: events and control (docs/plugin-system-spec.md §5.6, §10.6, §10.7).

#include <glaze/json/raw_string.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::plugin::wire {

// Events. `load` numbers each opened file, from 1.
struct NoFile {  // player.file when nothing is open
    std::optional<std::uint64_t> load;
};
struct PlayerFile {
    std::uint64_t load{0};
    std::string title;
    std::optional<double> duration;  // null for live streams
    bool remote{false};
};
struct PlayerFileWithPath {  // with the permission player.paths
    std::uint64_t load{0};
    std::string title;
    std::optional<double> duration;
    bool remote{false};
    std::string uri;
};
struct PlayerClock {
    std::uint64_t load{0};
    double position{0}, speed{1};
    bool paused{false}, buffering{false};
    std::int64_t at_ms{0};  // CLOCK_MONOTONIC
};
struct PlayerChapter {
    std::uint64_t load{0};
    int index{0};
    std::string title;
    double start{0};
    std::optional<double> end;  // null if unknown
};
struct Chapter {
    std::string title;  // "" if it has none
    double start{0};
    std::optional<double> end;  // absent if unknown
};
struct ChaptersResult {
    std::uint64_t load{0};
    std::vector<Chapter> chapters;
};
struct Track {
    int id{0};
    std::string kind, title, language, codec;  // kind: video, audio or subtitle
    bool selected{false}, external{false};
};
struct PlayerTracks {
    std::uint64_t load{0};
    std::vector<Track> tracks;
};
struct PlayerVolume {
    double volume{0};
    bool muted{false};
};
struct PlayerEnded {
    std::uint64_t load{0};
    std::string reason;  // eof, stopped, replaced or error
};
struct PlayerStatus {  // the events' contents, null where there is none
    glz::raw_json file{"null"}, clock{"null"}, chapter{"null"}, tracks{"null"}, volume{"null"};
    std::string loop{"off"};  // off, video or queue
};

// Control
struct LoadParams {  // of play, pause, stop, next and previous
    std::optional<std::uint64_t> load;
};
struct SeekParams {
    std::optional<double> to, by;  // exactly one
    std::optional<std::uint64_t> load;
    std::optional<bool> exact;
};
struct SetVolumeParams {
    double volume{0};
};
struct SetMuteParams {
    bool muted{false};
};
struct SetSpeedParams {
    double speed{1};
};
struct SetLoopParams {
    std::string mode;  // off, video or queue
};
struct SetFullscreenParams {
    bool fullscreen{false};
};
struct SetTrackParams {
    std::string kind;
    std::optional<int> id;  // null = off
    std::optional<std::uint64_t> load;
};
struct OpenParams {
    std::optional<std::string> item, uri;  // exactly one
};
struct YtdlInfo {  // what mpvx reads of yt-dlp's own JSON
    std::optional<std::string> webpage_url;
};
struct YtdlResult {
    std::uint64_t load{0};
    std::string webpage_url, format;
    glz::raw_json info{"{}"};
};
struct ReadParams {
    std::uint64_t load{0}, offset{0}, length{0};
};
struct ReadResult {
    std::string data;  // base64
    std::uint64_t size{0};
};
struct AddSubtitlesParams {
    std::uint64_t load{0};
    std::string title;
    std::optional<std::string> language;
    std::string format, text;
    std::optional<bool> select;
};

} // namespace mpvx::plugin::wire
