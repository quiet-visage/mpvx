#pragma once

// Saved playlists (docs/playlists-queue-spec.md §5, §7.2): one TSV file per playlist under
// $XDG_DATA_HOME/mpvx/playlists/. No JSON, so the core builds without a JSON library.
//
// Guardrails: every file is size- and shape-checked before it is trusted (limits below). A file
// that fails is renamed to `<id>.tsv.broken` and reported; it is never truncated or deleted.
// A file written by a newer format version loads read-only, so it is never rewritten with its
// unknown data lost.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mpvx {

inline constexpr int kPlaylistFormatVersion = 1;
inline constexpr std::size_t kMaxPlaylistFileBytes = 4u * 1024u * 1024u;
inline constexpr std::size_t kMaxPlaylistEntries = 10000;
inline constexpr std::size_t kMaxPlaylists = 1000;
inline constexpr std::size_t kMaxPlaylistNameChars = 200;  // UTF-8 code points, after trimming
inline constexpr std::size_t kMaxPlaylistFieldBytes = 4096;
inline constexpr std::chrono::hours kPlaylistTrashRetention{24 * 30};

struct PlaylistEntry {
    std::string id;     // 32 hex digits; stable across moves and edits
    std::string key;    // media key (LibraryService::history_key_for)
    std::string path;   // playback path/URI when added (gdrive://…, absolute path, URL)
    std::string title;  // copy for display when the file is unavailable
    double duration_sec = 0;
    uint64_t size = 0;  // local re-matching (§5.7); 0 if unknown
    int64_t added_at = 0;  // unix ms
    friend bool operator==(const PlaylistEntry&, const PlaylistEntry&) = default;
};

struct Playlist {
    std::string id;  // 32 hex digits
    std::string name;
    int64_t created_at = 0;
    int64_t changed_at = 0;  // entries changed: the "last active" order (§1.3 #6)
    std::vector<PlaylistEntry> entries;
    // Line types this version doesn't know, written back unchanged (v2 fields, §10.4).
    std::vector<std::string> extra_lines;
    int version = kPlaylistFormatVersion;
    friend bool operator==(const Playlist&, const Playlist&) = default;
};

struct PlaylistSummary {
    std::string id;
    std::string name;
    std::size_t count = 0;
    int64_t changed_at = 0;
    bool read_only = false;
    friend bool operator==(const PlaylistSummary&, const PlaylistSummary&) = default;
};

// Pure functions (fuzzed: tests/fuzz/fuzz_playlist_parse.cpp).
[[nodiscard]] std::string serialize_playlist(const Playlist& p);
[[nodiscard]] std::expected<Playlist, std::string> parse_playlist(std::string_view text);
// Trimmed name, or nullopt if empty, too long or containing control characters.
[[nodiscard]] std::optional<std::string> normalize_playlist_name(std::string_view name);
// True if `s` holds no NUL and no C0 control other than tab, LF and CR (which TSV escaping
// round-trips).
[[nodiscard]] bool playlist_text_ok(std::string_view s) noexcept;

// What the library needs to show a playlist view (docs/playlists-queue-spec.md §7.6): read-only,
// so LibraryService is testable without the store's writer thread.
class PlaylistReader {
public:
    virtual ~PlaylistReader() = default;
    [[nodiscard]] virtual std::optional<Playlist> get(std::string_view id) const = 0;
};

class PlaylistStore final : public PlaylistReader {
public:
    // Runs `fn` on the GUI thread (slint::invoke_from_event_loop in the app). Empty: called
    // directly on the mutating thread (tests).
    using Post = std::function<void(std::function<void()>)>;
    struct Options {
        std::filesystem::path dir;
        Post post;
        std::chrono::milliseconds coalesce{500};  // at most one write per playlist per window
        std::function<int64_t()> now_ms;          // unix ms; default: system clock
    };

    explicit PlaylistStore(Options opts);  // loads every <id>.tsv, purges old trash
    ~PlaylistStore();                       // flushes pending writes, then joins the writer
    PlaylistStore(const PlaylistStore&) = delete;
    PlaylistStore& operator=(const PlaylistStore&) = delete;

    [[nodiscard]] std::vector<PlaylistSummary> list_by_changed() const;  // newest first
    [[nodiscard]] std::optional<Playlist> get(std::string_view id) const override;
    [[nodiscard]] std::vector<std::string> containing(std::string_view media_key) const;  // ✓ marks
    [[nodiscard]] std::optional<std::string> last_active() const;  // first of list_by_changed
    [[nodiscard]] bool read_only(std::string_view id) const;

    // Mutations return nullopt / false when the playlist is missing or read-only, the name or
    // entry is invalid, or a limit would be exceeded. Nothing changes then.
    std::optional<std::string> create(std::string_view name);  // returns the playlist id
    // Appends; `e.id` and `e.added_at` are assigned. Returns the entry id.
    std::optional<std::string> add(std::string_view playlist_id, PlaylistEntry e);
    // Appends several entries in order (Save queue as playlist, §5.8). Returns how many.
    std::size_t add_all(std::string_view playlist_id, std::vector<PlaylistEntry> entries);
    bool remove_entry(std::string_view playlist_id, std::string_view entry_id);
    // Re-inserts an entry removed by remove_entry at `index` (Undo of Remove, §5.6).
    bool restore_entry(std::string_view playlist_id, PlaylistEntry e, std::size_t index);
    bool move_entry(std::string_view playlist_id, std::string_view entry_id, std::size_t to);
    bool rename(std::string_view playlist_id, std::string_view name);
    bool remove(std::string_view playlist_id);   // to .trash/
    bool restore(std::string_view playlist_id);  // Undo of remove(): back from .trash/
    // Rewrites an entry's path/key after local re-matching (§5.7). Doesn't change changed_at.
    bool relink_entry(std::string_view playlist_id, std::string_view entry_id, std::string path, std::string key);

    // Files that couldn't be read this session (renamed to .broken), for a toast.
    [[nodiscard]] std::vector<std::string> broken_files() const;
    void set_on_changed(std::function<void()> fn);
    // Writes every pending change now (tests; the destructor does it too).
    void flush();

    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return opts_.dir; }

private:
    struct Slot {
        Playlist playlist;
        bool read_only = false;
    };
    void load_all();
    void purge_trash();
    void mark_dirty_locked(const std::string& id);
    void notify_changed();
    void writer_loop(std::stop_token stop);
    void write_pending(std::unordered_set<std::string> ids);
    [[nodiscard]] int64_t now() const;
    int64_t next_stamp_locked();
    [[nodiscard]] std::filesystem::path file_for(std::string_view id) const;
    [[nodiscard]] std::filesystem::path trash_for(std::string_view id) const;
    Slot* slot_locked(std::string_view id);
    const Slot* slot_locked(std::string_view id) const;

    Options opts_;
    mutable std::mutex mutex_;  // playlists_, dirty_, broken_, on_changed_
    std::unordered_map<std::string, Slot> playlists_;
    std::unordered_set<std::string> dirty_;
    std::vector<std::string> broken_;
    std::function<void()> on_changed_;
    int64_t last_stamp_ = 0;  // newest created/changed stamp handed out (guarded by mutex_)
    std::condition_variable_any cv_;
    std::mutex write_mutex_;  // one writer of playlist files at a time (fixed .tmp names)
    std::jthread writer_;
};

} // namespace mpvx
