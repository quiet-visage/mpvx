#pragma once

// The watch queue (docs/playlists-queue-spec.md §3, §7.1): the temporary, ordered list of videos
// Next/Previous and Autoplay move through. mpvx owns it; mpv only ever holds the current file.
// GUI-thread only, no locks. Pure logic: unit-testable without mpv or Slint.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

// Guardrail: a queue never holds more than this many items. A longer list is cut to a window
// around the start position, so the clicked video and its neighbours are always kept.
inline constexpr std::size_t kMaxQueueItems = 10000;

struct QueueItem {
    std::string path;   // playback path / gdrive:// URI / URL
    std::string title;  // display title (library title, else file name)
    friend bool operator==(const QueueItem&, const QueueItem&) = default;
};

enum class QueueSourceKind : uint8_t { Folder, Shelf, Search, Playlist, LoneFile, Url };

struct QueueSource {
    QueueSourceKind kind{QueueSourceKind::LoneFile};
    std::string id;    // folder path/URI, playlist id, or search query
    std::string name;  // suggested name for "Save queue as playlist" (§5.8)
    friend bool operator==(const QueueSource&, const QueueSource&) = default;
};

class PlaybackQueue {
public:
    // Replaces the queue and returns its new generation. `start` is clamped into range.
    // `provisional`: a queue of one waiting for resolve() (§3.1.1).
    uint64_t replace(QueueSource src, std::vector<QueueItem> items, std::size_t start,
                     bool provisional = false);
    // Swaps a provisional queue for the resolved list if `generation` is still current and the
    // current item's path is in `items` (its first occurrence becomes the position). Returns
    // whether it applied; otherwise the queue is left untouched.
    // `source`, when given, replaces the provisional source (the folder name is only known once
    // the library has listed it).
    bool resolve(uint64_t generation, std::vector<QueueItem> items,
                 std::optional<QueueSource> source = std::nullopt);
    void clear();

    // Editing (Up Next, docs/playlists-queue-spec.md §3.9). Each returns whether it applied, and
    // any edit ends a provisional queue: its pending folder list is then ignored (§3.9.3).
    bool jump_to(std::size_t index);             // that entry becomes current
    bool insert_next(QueueItem item);            // right after the current entry
    bool append(QueueItem item);                 // at the end
    bool remove_at(std::size_t index);           // never the current entry
    void keep_current();                         // removes all others

    [[nodiscard]] uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] bool provisional() const noexcept { return provisional_; }
    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }

    [[nodiscard]] const QueueItem* current() const;
    // The entry Next would play: pos + 1, or the first entry when `wrap` (Loop queue) and at the
    // end. nullptr when there is none.
    [[nodiscard]] const QueueItem* peek_next(bool wrap) const;
    // pos - 1, or nullptr at the first entry (Previous then restarts the video, §3.2).
    [[nodiscard]] const QueueItem* peek_prev() const;
    // Move and return the new current item; nullptr (and no move) when there is none.
    const QueueItem* advance(bool wrap);
    const QueueItem* back();

    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] const QueueSource& source() const noexcept { return source_; }
    [[nodiscard]] std::span<const QueueItem> items() const noexcept { return items_; }

private:
    QueueSource source_;
    std::vector<QueueItem> items_;
    std::size_t pos_ = 0;
    uint64_t generation_ = 0;
    bool provisional_ = false;
};

// Queue/HUD title for a library video: the card title, plus its episode code when the title is a
// show name shared by several files ("Show · S01E02"), so "Play next: …" names the episode.
[[nodiscard]] std::string video_display_title(std::string_view title, std::string_view episode_code);

// Cuts `items` to at most kMaxQueueItems around `start`; returns the start's new index.
std::size_t clamp_queue_window(std::vector<QueueItem>& items, std::size_t start);

} // namespace mpvx
