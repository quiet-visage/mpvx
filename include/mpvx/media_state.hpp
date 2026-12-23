#pragma once

// Everything about the open file at one moment, for observers outside the app's own UI
// (docs/plugin-system-spec.md §5.6). Taken in one piece, so that the chapters of one file can't be
// combined with the number of the next.

#include "mpvx/core.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace mpvx {

enum class MediaEnd : uint8_t { Eof, Stopped, Replaced, Error };

struct MediaState {
    std::uint64_t load{0};  // counts opened files; 0 = none is open, or its details aren't known yet
    std::string path;       // or address
    std::string title;
    double duration{0};     // 0 = unknown, as for a live stream
    double position{0};
    double speed{1};
    bool paused{false};
    bool buffering{false};
    std::uint64_t seeks{0};  // completed so far, including the start of each file
    std::vector<MediaTrack> tracks;
    std::vector<Chapter> chapters;
    int chapter{-1};        // index in `chapters`; -1 = before the first, or none

    double volume{100};
    double volume_max{100};
    bool muted{false};

    // How many files have ended, and why the last one did. A file ends once: with keep-open that is
    // when it reaches its end, although it stays open, paused there.
    std::uint64_t ends{0};
    MediaEnd ended{MediaEnd::Stopped};
};

} // namespace mpvx
