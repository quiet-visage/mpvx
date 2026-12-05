#pragma once

// Playlists in the UI (docs/playlists-queue-spec.md §5.3–§5.8): the Add-to-playlist popover and
// its duplicate confirmation, Quick add, the Undo toasts, the sidebar section, editing in a
// playlist view, and Save queue as playlist. GUI-thread only; the store does the I/O.

#include "app-window.h"
#include "app/playlist_picker.hpp"
#include "mpvx/playlists.hpp"
#include "mpvx/queue.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mpvx::app {

// What is known about a video when it is added (title etc. are copies for display, §5.1).
struct VideoRef {
    std::string path;
    std::string key;          // media key (LibraryService::history_key_for)
    std::string title;
    std::string folder_name;  // for the suggested playlist name; "" if unknown
    double duration_sec = 0;
    uint64_t size = 0;
};

class PlaylistController : public std::enable_shared_from_this<PlaylistController> {
public:
    struct Hooks {
        // path "" = the playing video. nullopt: nothing to add.
        std::function<std::optional<VideoRef>(std::string_view path)> describe;
        std::function<void(std::string text, std::string action, std::function<void()> on_action)> toast;
        std::function<void(std::string text)> notice;
        std::function<std::vector<QueueItem>()> queue_items;
        std::function<QueueSource()> queue_source;
        std::function<std::string(std::string_view path)> key_for;   // media key of a queue item
        std::function<void(const std::string& playlist_id)> show_playlist;  // navigate to it
        std::function<void()> go_home;
        std::function<void()> play_view;           // Play in the playlist header (§5.6)
        std::function<std::string()> viewed_playlist;  // the playlist on screen, or ""
        std::function<void()> refresh_view;          // rescan the playlist on screen
    };

    static constexpr std::chrono::milliseconds kUndoToast{5000};

    static std::shared_ptr<PlaylistController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                       std::shared_ptr<PlaylistStore> store, Hooks hooks);

    // Entry points (§5.5). `path` "" = the playing video. The caller has set the anchor.
    void open_popover(std::string_view path);
    void quick_add();          // Shift+P: to the last active playlist, no popover
    void open_save_queue();    // §5.8
    // Store changed (posted to the GUI thread): sidebar, open popover rows, the view.
    void on_store_changed();

    [[nodiscard]] const PlaylistPickerModel& model() const noexcept { return model_; }

private:
    PlaylistController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<PlaylistStore> store, Hooks hooks);
    void wire(MainWindow& ui);
    void publish_rows();
    void publish_sidebar();
    void handle(const PickerActivation& a);
    void add_to(const std::string& playlist_id);
    void show_confirm(const std::string& playlist_id);
    void close_popover();
    void save_queue(std::string_view name);
    void entry_action(std::string_view entry_id, std::string_view verb);
    [[nodiscard]] PlaylistEntry entry_for(const VideoRef& v) const;
    [[nodiscard]] std::string name_of(std::string_view playlist_id) const;

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<PlaylistStore> store_;
    Hooks hooks_;
    PlaylistPickerModel model_;
    std::optional<VideoRef> subject_;   // what the open popover adds
    std::string confirm_id_;            // duplicate confirmation target
    bool confirm_from_quick_ = false;   // Cancel closes instead of returning to the list
    bool save_queue_mode_ = false;
};

} // namespace mpvx::app
