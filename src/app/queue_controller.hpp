#pragma once

// Up Next: seeing and editing the watch queue (docs/playlists-queue-spec.md §3.9). GUI-thread only.
// Publishes the popover rows, handles jump / remove / the keyboard highlight, and the cards'
// Play next / Add to queue. Playing goes through hooks into main.cpp's start_playback.

#include "app-window.h"
#include "mpvx/queue.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace mpvx::app {

class QueueController : public std::enable_shared_from_this<QueueController> {
public:
    struct Hooks {
        // Play a queue entry on the current surface (like Next; the queue is kept).
        std::function<void(const std::string& path)> play_entry;
        // Nothing loaded: play the video as a click would (a new queue).
        std::function<void(const std::string& path, const std::string& section)> play_new;
        std::function<std::string(std::string_view path)> title_for;  // display title of a card
        std::function<void(std::string text)> notice;
        std::function<void()> queue_edited;  // refresh Next / Previous / the HUD (sync_queue_ui)
        std::function<bool()> loop_on;       // Loop queue
    };

    static std::shared_ptr<QueueController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                    std::shared_ptr<PlaybackQueue> queue, Hooks hooks);

    void toggle();   // open / close Up Next (anchor set by the caller)
    void refresh();  // the queue changed: republish when open
    void jump(int index);
    void remove(int index);
    void move_highlight(int delta);
    // Card context menu: "next" = Play next, "append" = Add to queue (§3.9.3).
    // `section`: the card's section, so an empty queue starts as that click would.
    void queue_action(std::string_view path, std::string_view verb, std::string_view section = {});

    [[nodiscard]] int highlight() const noexcept { return highlight_; }

private:
    QueueController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<PlaybackQueue> queue, Hooks hooks);
    void wire(MainWindow& ui);
    void publish();
    [[nodiscard]] bool open() const;

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<PlaybackQueue> queue_;
    Hooks hooks_;
    int highlight_ = -1;
};

} // namespace mpvx::app
