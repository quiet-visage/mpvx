#pragma once

// Which queue a "play" starts (docs/playlists-queue-spec.md §3.1, §7.4). Pure functions over a
// library snapshot, so every rule is unit-testable without the picker or mpv.

#include "mpvx/library.hpp"
#include "mpvx/queue.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::app {

struct QueueRequest {
    QueueSource source;
    std::vector<QueueItem> items;
    std::size_t start = 0;
    // Set when `items` is a provisional queue of one, completed by LibraryService::resolve_queue
    // (§3.1.1).
    std::optional<QueueQuery> resolve;
};

// A click (or Enter) on a card. `section` is the keyboard-focus section id of the card: "hero",
// "cw", "grid", or a shelf's folder path (R5). In a playlist view it is "entry:<entry id>", so
// a click on the second copy of a duplicated video starts there (§5.6). Falls back to a queue of one when the section or
// path isn't in the snapshot (it changed under the click).
inline constexpr std::string_view kEntrySectionPrefix = "entry:";

[[nodiscard]] QueueRequest build_picker_queue(const LibraryViewSnapshot& snap, std::string_view section,
                                              std::string_view path);

// A URL or anything else that is its own queue (§3.1: Open URL).
[[nodiscard]] QueueRequest lone_queue(std::string path, std::string title);

// A file opened outside the library (Open file…, the command line, a Drive link): it plays at
// once, and its folder's videos follow in name order once listed (§3.1).
[[nodiscard]] QueueRequest sibling_queue(std::string path, std::string title);

} // namespace mpvx::app
