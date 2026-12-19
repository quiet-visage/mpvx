#pragma once

// Mini player state machine and render-target sizing (docs/mini-player-ui-spec.md).

#include "app-window.h"
#include "app/video_output.hpp"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::app {

// Render-target state of the mini player (docs/mini-player-ui-spec.md §5.2).
enum class RenderTargetMode : uint8_t { Full, FullToMini, Mini };

// GUI-thread-only state machine for the mini player (docs/mini-player-ui-spec.md §5, §7.4).
// Owns render-target sizing for both full and mini mode. All timers are slint::Timer
// single-shots guarded by generation counters, so a stale timer can never act after a
// later transition. No locks: every method runs on the GUI thread.
class MiniPlayerController : public std::enable_shared_from_this<MiniPlayerController> {
public:
    MiniPlayerController(slint::ComponentWeakHandle<MainWindow> ui,
                         std::shared_ptr<mpvx::Player> player,
                         std::shared_ptr<mpvx::app::VideoOutput> renderer,
                         std::shared_ptr<mpvx::LibraryService> library,
                         std::shared_ptr<std::string> active_media_path);

    // --- Render-target sizing ---

    void set_video_size(mpvx::VideoDisplaySize size);

    void on_window_resized();

    void on_mini_geometry_changed();

    // --- Transitions ---

    // Player -> Picker (Library button, Esc in the player). Playback continues in the tile.
    void enter_picker();

    // Mini (tile or pill) or plain picker -> Player. Playback state is untouched, so
    // expanding from the pill stays paused (§4.2).
    void expand();

    // Loading another file from the picker leaves mini mode first (§3.3).
    void leave_for_load();

    // Tile ✕ / Ctrl+W: pause and collapse to the pill. The file stays loaded (§3.5).
    void minimize();

    void set_flush_callback(std::function<void(bool)> fn) { flush_progress_ = std::move(fn); }

    // Pill -> tile. `resume` for ▶ / Space; the pill body restores still paused.
    void restore(bool resume);

    void set_fps_cap(bool enabled);

    // Called on the GUI thread with the latest playback state.
    void on_playback_state(mpvx::PlaybackState state);

    // Track list changed. A tile opened while the file was loading (enter_picker) fades out if
    // the file turns out to be audio-only, like the plain crossfade enter_picker uses for audio.
    // An empty list is the previous file ending (END_FILE), not an answer about this one.
    void on_tracks(const std::vector<mpvx::MediaTrack>& tracks);

private:
    static constexpr int64_t kSettleSlackMs = 40;

    std::optional<slint::ComponentHandle<MainWindow>> lock() const { return ui_.lock(); }

    // Largest video-aspect rectangle inside the window (full) or the tile (mini), in
    // physical pixels (§7.2).
    void apply_target();

    void settle_shrink(uint64_t gen);

    void settle_restore(uint64_t gen);

    // Playback went idle or failed while mini: fade out in place, then leave mini mode (§8).
    void close_on_idle();

    // Undo close_on_idle() before its timer fires: fade back in, shadow and cap as before.
    void cancel_close();

    // The cap applies only to a playing tile (§3.6); every other state runs at full rate.
    void update_frame_cap();

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<mpvx::Player> player_;
    std::shared_ptr<mpvx::app::VideoOutput> renderer_;
    std::shared_ptr<mpvx::LibraryService> library_;
    std::shared_ptr<std::string> active_media_path_;
    std::function<void(bool)> flush_progress_;

    RenderTargetMode mode_{RenderTargetMode::Full};
    uint64_t target_gen_{0}; // guards render-target settle and idle-close timers
    uint64_t shadow_gen_{0}; // guards shadow fade-in timers
    double aspect_{0.0};
    bool fps_cap_{false};
};

} // namespace mpvx::app
