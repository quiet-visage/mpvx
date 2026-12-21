#pragma once

// End-of-video HUD and Autoplay (docs/playlists-queue-spec.md §3.4, §3.7, §4).
// GUI-thread only. The decision is a pure function; the controller owns the countdown timer and
// the MainWindow end-hud-* properties. Slint shows the HUD only in the full player, so the same
// "ended" state covers the mini tile: expanding it reveals the HUD (§3.7).

#include "app-window.h"

#include <functional>
#include <string>

namespace mpvx::app {

enum class EofAction : uint8_t {
    ShowHud,     // wait on the HUD (Autoplay off, or end of queue)
    Countdown,   // HUD (or the tile's pulsing progress line) counts down, then plays next
    AdvanceNow,  // Autoplay on, no delay: play next immediately, no HUD
    StayPaused,  // the pill: paused by definition, never autoplays
};

struct EofInputs {
    bool autoplay = false;
    int delay_s = 0;
    bool has_next = false;
    bool pill = false;
};

[[nodiscard]] EofAction decide_on_eof(const EofInputs& in) noexcept;

class EndHudController {
public:
    struct Hooks {
        std::function<bool()> autoplay;
        std::function<int()> autoplay_delay_s;
        std::function<bool()> has_next;
        std::function<std::string()> next_title;
        std::function<bool()> in_pill;
        std::function<void()> play_next;  // advance the queue and start it on the current surface
    };

    EndHudController(slint::ComponentWeakHandle<MainWindow> ui, Hooks hooks);

    // The current file reached its end (already on the GUI thread).
    void on_eof();
    // Autoplay switched from any of its homes (§3.4).
    void on_autoplay_changed(bool on);
    // The queue changed while ended (resolution arrived, §3.1.1): refresh the HUD's form, and let
    // Autoplay act if it now has a next video.
    void on_queue_changed();
    // Playback left the end: a new file, a seek, Next/Previous, replay (§4.3).
    void reset();
    // Esc: hide the HUD, stay paused on the last frame.
    void dismiss();
    // "Play next" clicked (also skips a running countdown).
    void play_next_now();
    // The app left the foreground and playback must stop there (Android, background audio off):
    // the countdown stops and the HUD stays. Autoplay doesn't start it again by itself until the
    // next end; a queue update meanwhile only refreshes the HUD.
    void cancel_countdown();

    [[nodiscard]] bool ended() const noexcept { return ended_; }
    [[nodiscard]] bool counting_down() const noexcept { return counting_; }

    static constexpr int kTickMs = 100;

private:
    void apply(EofAction action);
    void start_countdown();
    void stop_countdown();
    void tick();
    void publish();

    slint::ComponentWeakHandle<MainWindow> ui_;
    Hooks hooks_;
    slint::Timer timer_;
    bool ended_ = false;
    bool dismissed_ = false;
    bool counting_ = false;
    bool held_ = false;  // cancel_countdown(): no automatic restart until the next end
    int elapsed_ms_ = 0;
    int total_ms_ = 0;
};

} // namespace mpvx::app
