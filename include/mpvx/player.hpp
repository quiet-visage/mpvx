#pragma once

#include "mpvx/core.hpp"
#include "mpvx/events.hpp"
#include "mpvx/media_state.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// Forward declarations from libmpv
struct mpv_handle;
struct mpv_node;

namespace mpvx {

[[nodiscard]] std::vector<MediaTrack> parse_track_list_node(const mpv_node& root);
[[nodiscard]] std::vector<Chapter> parse_chapter_list_node(const mpv_node& root);
// Parses an mpv `video-out-params` map into its display size (dw/dh, swapped for
// 90/270 degree rotation). Returns {0, 0} for anything that is not a valid map.
[[nodiscard]] VideoDisplaySize parse_video_out_params_node(const mpv_node& root);

struct PlaybackProgressSnapshot {
    std::string path;           // raw playback path / URI (for UI & display)
    std::string canonical_key;  // pre-computed watch-history key (0 syscalls on time-pos hot path)
    double position_sec{0.0};
    double duration_sec{0.0};
    uint64_t load_gen{0};
    bool can_record{false};
};

// Options applied before mpv_initialize, so the first file never starts with the wrong
// decoder or track (docs/configuration-ui-spec.md §9.2). Defaults match mpvx's built-ins.
struct PlayerOptions {
    std::string hwdec{"auto-safe"};
    std::string aspect{"auto"};    // video-aspect-override; "auto" = the file's own
    std::string alang;             // comma-separated ISO 639 codes, "" = mpv default
    std::string slang;
    std::string sub_auto{"exact"};
    bool sub_visible{true};
    double speed{1.0};
    double volume{100.0};
    double volume_max{150.0};
    // Platform-dependent behaviour (docs/android-port-spec.md §5.4); defaults are the desktop's.
    bool ytdl{true};            // mpv's yt-dlp hook; off where no yt-dlp binary exists (Android)
    bool terminal_log{true};    // mpv prints its log on stdout (terminal=yes, msg-level=all=v)
    std::string log_level;      // non-empty: mpv_request_log_messages(level), printed as "[mpv/<module>] ..."
    // Extra mpv options set before mpv_initialize, in order (platform defaults such as ao, cache sizes).
    std::vector<std::pair<std::string, std::string>> extra_options;
    // Called right after mpv_initialize with the new handle (registers the addresses of plugins,
    // docs/plugin-system-spec.md §8). Keeps the core free of a plugin dependency.
    std::function<void(mpv_handle*)> on_handle_created;
};

class Player {
public:
    Player();
    ~Player();

    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    [[nodiscard]] Result<void> initialize();
    [[nodiscard]] Result<void> initialize(const PlayerOptions& options);
    void shutdown();

    [[nodiscard]] Result<void> load_file(std::string_view path);
    [[nodiscard]] Result<void> play();
    [[nodiscard]] Result<void> pause();
    [[nodiscard]] Result<void> toggle_pause();
    [[nodiscard]] Result<void> stop();
    [[nodiscard]] Result<void> seek(double seconds, bool exact = false);
    [[nodiscard]] Result<void> set_volume(double volume);
    [[nodiscard]] Result<void> set_mute(bool muted);

    // Playlist & Relative Navigation
    [[nodiscard]] Result<void> playlist_prev();
    [[nodiscard]] Result<void> playlist_next();
    // mpv's own playlist-count: 1 for every file mpvx loads (loadfile replace), more only for
    // a URL mpv expanded itself (docs/playlists-queue-spec.md §3.6).
    [[nodiscard]] int64_t playlist_count() const noexcept;
    [[nodiscard]] Result<void> seek_relative(double delta_seconds);

    // Track Selection & External Subtitles
    [[nodiscard]] Result<void> set_subtitle_track(int sid); // sid <= 0 sets "no"
    // select = false adds the track with "auto" (preferred-language selection decides).
    // Without a title, the track menu shows the file's name.
    [[nodiscard]] Result<void> add_subtitle_file(std::string_view path, bool select = true, std::string_view title = {},
                                                 std::string_view language = {});
    [[nodiscard]] Result<void> set_audio_track(int aid);
    [[nodiscard]] std::vector<MediaTrack> tracks() const;

    // Chapters
    [[nodiscard]] Result<void> set_chapter(int chapter_index);
    [[nodiscard]] std::vector<Chapter> chapters() const;
    [[nodiscard]] int current_chapter() const noexcept;

    // Loop & A/B Loop
    [[nodiscard]] Result<void> set_loop_mode(LoopMode mode);
    [[nodiscard]] LoopMode loop_mode() const noexcept;
    [[nodiscard]] Result<void> cycle_ab_loop();
    [[nodiscard]] Result<void> clear_ab_loop();
    [[nodiscard]] AbLoopState ab_loop_state() const noexcept;
    [[nodiscard]] std::optional<double> ab_loop_a() const noexcept;
    [[nodiscard]] std::optional<double> ab_loop_b() const noexcept;

    // Playback Settings
    [[nodiscard]] Result<void> set_speed(double speed);
    [[nodiscard]] double speed() const noexcept;
    [[nodiscard]] Result<void> set_hwdec(std::string_view mode);
    [[nodiscard]] Result<void> set_aspect_override(std::string_view aspect);
    // Generic async string property (alang, slang, sub-auto, sub-visibility, volume-max, ...).
    [[nodiscard]] Result<void> set_property_async(std::string_view name, std::string_view value);

    // Mini player profile: hides subtitles and the OSD (both slow down SW rendering and are
    // unreadable at tile size). Leaving restores the values in effect before entering.
    // Idempotent; asynchronous mpv calls only, so it is safe on the GUI thread.
    [[nodiscard]] Result<void> set_mini_profile(bool mini);

    // One-shot resume target applied automatically on MPV_EVENT_FILE_LOADED
    void set_pending_resume(double seconds) noexcept;
    void clear_pending_resume() noexcept;

    [[nodiscard]] double duration() const noexcept;
    [[nodiscard]] double time_pos() const noexcept;
    [[nodiscard]] double volume() const noexcept;
    [[nodiscard]] bool is_muted() const noexcept;
    [[nodiscard]] bool is_buffering() const noexcept;
    [[nodiscard]] PlaybackState state() const noexcept;
    // True once a pause has been requested (pause()) or observed, even before mpv confirms
    // it; false once a resume has been requested or observed. While a request is still on its
    // way to mpv, mpv's own reports of `pause` are ignored, so a report of an older request
    // can't undo a newer one (rapid play/pause taps).
    [[nodiscard]] bool is_paused() const noexcept;
    // What the play/pause button shows: a file is loaded or opening and isn't paused. Unlike
    // state(), it already includes requests mpv hasn't applied yet, and it is true while a file
    // opens (state() is Idle until MPV_EVENT_FILE_LOADED).
    [[nodiscard]] bool wants_playing() const noexcept;
    // mpv's `idle-active`: no file is loaded or loading. Unlike PlaybackState::Idle (which
    // is also reported between playlist entries on END_FILE), this means playback is over.
    [[nodiscard]] bool is_idle_active() const noexcept;
    // The current file reached MPV_EVENT_FILE_LOADED: time_pos()/duration() describe it. False
    // while a new file is still opening (time_pos/duration are reset to 0 by load_file).
    [[nodiscard]] bool is_file_loaded() const noexcept;
    // load_file() was called and the file hasn't loaded or failed yet.
    [[nodiscard]] bool is_opening() const noexcept;
    // True once the current file is loaded, past initial open, and any pending resume seek has
    // settled: safe to record time_pos() into watch history without clobbering a resume target.
    [[nodiscard]] bool can_record_progress() const noexcept;
    // Atomic snapshot of playback identity, position, duration, load generation, and recordability.
    [[nodiscard]] PlaybackProgressSnapshot progress_snapshot() const;
    // Path/URI of the file currently opening or loaded (thread-safe; empty when stopped/idle).
    [[nodiscard]] std::string current_path() const;
    [[nodiscard]] VideoDisplaySize video_display_size() const noexcept;
    // yt-dlp JSON from mpv's ytdl hook for the current file (user-data/mpv/ytdl/json-subprocess-result),
    // and the ytdl-format in effect: "Save to Drive" saves exactly what is playing (§7.2, §7.3).
    [[nodiscard]] std::string ytdl_json() const;
    [[nodiscard]] std::string ytdl_format() const;

    void set_callbacks(PlayerCallbacks callbacks);

    // Everything about the open file in one piece. `load` stays 0 until the title, duration, tracks
    // and chapters of a new file are known, so they never belong to the one before. Any thread.
    [[nodiscard]] MediaState media_state() const;
    // One observer besides the callbacks above. Called on the mpv event thread when something in
    // media_state() may have changed, except for the position alone. It must not block.
    void set_media_observer(std::function<void()> observer);

    [[nodiscard]] mpv_handle* handle() const noexcept { return mpv_; }

private:
    void event_loop();
    void observe_properties();
    void handle_mpv_event(void* event_ptr);
    void update_ab_loop_state_locked();
    void update_playback_state(PlaybackState next_state, bool force_notify = false);
    void set_buffering_state(bool buffering);
    void recompute_buffering_state();
    void publish_video_size(VideoDisplaySize size, bool notify_if_unchanged);
    // Writes loop-file / loop-playlist for loop_mode_ and the current playlist-count (§3.5).
    [[nodiscard]] Result<void> apply_loop_properties(LoopMode mode);
    void clear_start_option_after_resume();  // event thread (§4.3)
    void sync_effective_playlist_item(std::string_view item_path);  // event thread (§4.4)
    void maybe_report_eof();  // event thread
    // For media_state(): asks mpv for the details of the file that just loaded, and takes the
    // answers (event thread).
    void request_media_details();
    void on_media_reply(const void* event_ptr);
    void count_media_end(MediaEnd reason);  // only the first one of each file counts
    void notify_media_observer();
    // Sets paused_ and sends `pause` to mpv, counted until mpv replies.
    Result<void> request_pause(bool paused);
    void on_pause_reply();                 // event thread
    void adopt_observed_pause(bool paused);  // event thread

    mpv_handle* mpv_{nullptr};
    std::atomic<bool> running_{false};
    std::thread event_thread_;

    mutable std::mutex mutex_;
    PlayerCallbacks callbacks_;

    std::atomic<PlaybackState> state_{PlaybackState::Idle};
    std::atomic<bool> paused_{false};
    std::atomic<bool> idle_active_{true}; // mpv starts idle (idle=yes)
    std::atomic<bool> file_loaded_{false};
    std::atomic<bool> eof_reached_{false};
    std::atomic<double> duration_{0.0};
    std::atomic<double> time_pos_{0.0};
    std::atomic<double> volume_{100.0};
    std::atomic<double> volume_max_{150.0};
    std::atomic<bool> muted_{false};
    std::atomic<bool> buffering_{false};
    std::atomic<bool> opening_{false};
    // load_file() calls so far, and that count when the current file started (event thread
    // only). They differ while a newer load_file() is pending: the file ending then was replaced,
    // so its END_FILE must neither clear opening_ nor report an error for the new file.
    std::atomic<uint64_t> load_requests_{0};
    uint64_t started_request_{0};
    // The playlist entry of the last loadfile mpv has carried out, and its request (event thread).
    int64_t requested_entry_{-1};
    uint64_t requested_entry_load_{0};
    std::atomic<bool> seeking_{false};
    std::atomic<bool> core_idle_{false};
    std::atomic<bool> paused_for_cache_{false};
    std::atomic<double> speed_{1.0};
    std::atomic<int> current_chapter_{-1};
    std::atomic<int64_t> playlist_pos_{0};
    std::atomic<int64_t> playlist_count_{0};
    // End-of-file edge state (event thread only, §3.3). mpv sets eof-reached when the demuxer
    // runs out, while buffered audio still plays; keep-open pauses at the real end. So the end is
    // reported when both observed values hold.
    bool eof_notified_{false};
    bool eof_observed_{false};
    bool pause_observed_{false};
    // `pause` requests sent to mpv whose reply hasn't arrived; paused_ is written under the lock.
    std::mutex pause_mutex_;
    int pause_requests_in_flight_{0};
    bool resume_fallback_seek_{false};  // event thread only: waiting for fallback seek's MPV_EVENT_SEEK
    std::atomic<double> pending_resume_sec_{-1.0};
    std::atomic<bool> resume_in_flight_{false};
    std::atomic<LoopMode> loop_mode_{LoopMode::Off};
    std::atomic<AbLoopState> ab_loop_state_{AbLoopState::Off};
    std::atomic<uint64_t> video_size_{0}; // (width << 32) | height
    std::atomic<bool> sub_visibility_{true};
    std::atomic<int64_t> osd_level_{1};
    std::atomic<bool> mini_profile_{false};
    std::atomic<bool> saved_sub_visibility_{true};
    std::atomic<int64_t> saved_osd_level_{1};

    std::optional<double> ab_loop_a_;
    std::optional<double> ab_loop_b_;
    std::vector<MediaTrack> tracks_;
    std::vector<Chapter> chapters_;
    // Snapshot-coherent playback state (all guarded by mutex_, spec §4.1)
    std::string current_path_;
    std::string current_history_key_;
    std::string effective_path_;
    std::string effective_history_key_;
    double snap_time_pos_{0.0};
    double snap_duration_{0.0};
    uint64_t snap_load_gen_{0};
    uint64_t snap_started_gen_{0};
    bool snap_file_loaded_{false};
    bool snap_opening_{false};
    bool snap_resume_in_flight_{false};
    std::string observed_path_;  // event thread only (mpv `path` property for multi-item playlists)
    std::string media_title_;
    std::string ytdl_json_;    // guarded by mutex_
    std::string ytdl_format_;  // guarded by mutex_

    // media_state(), guarded by mutex_
    std::function<void()> media_observer_;
    uint64_t described_gen_{0};  // the load request whose details are known; 0 = none
    uint64_t media_seeks_{0};
    uint64_t media_ends_{0};
    MediaEnd media_end_{MediaEnd::Stopped};
    bool media_ended_{true};     // the file that started last has been counted in media_ends_
    int details_missing_{0};     // event thread only
};

} // namespace mpvx
