#pragma once

// Library view models: folders, shelves, grid, hero and keyboard focus.

#include "app-window.h"
#include "app/queue_builder.hpp"
#include "mpvx/library.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mpvx::app {

// GUI-thread-only controller managing persistent nested VectorModels and O(1) cell updates.
// Glass library additions (docs/glass-visual-language-ui-spec.md): card metadata (§10.4),
// ambient color (§6), the hero candidate and still (§9), the grid model (§10.7 G6) and keyboard
// focus by (section, id) (§11.2, §14 E5/E8).
class PickerUiController {
public:
    // Thumbnails kept besides the ones on screen (this view's other cards and earlier views),
    // most recently shown first, so scrolling and going back is instant. Older ones are read from
    // disk again when their card comes into view.
    static constexpr std::size_t kOffscreenThumbnailCapacity = mpvx::kL1PixelCacheCapacity;

    explicit PickerUiController(const slint::ComponentHandle<MainWindow>& ui);

    void set_library(std::shared_ptr<mpvx::LibraryService> library) { library_ = std::move(library); }
    void set_active_media_path(std::shared_ptr<const std::string> p) { active_media_path_ = std::move(p); }

    void apply_snapshot(const std::shared_ptr<const mpvx::LibraryViewSnapshot>& snap);

    void apply_thumbnail_updates(std::vector<mpvx::ThumbnailUpdate> updates);

    // What the library shows on screen: grid rows [first, last] (last -1: none) and whether the
    // shelf at `index` is in view. Asks for the thumbnails that were dropped meanwhile.
    void set_grid_rows_in_view(int first, int last);
    void set_shelf_in_view(int index, bool in_view);

    // Frees every thumbnail that isn't on screen (low memory, "Clear thumbnail cache").
    void drop_offscreen_thumbnails() { trim_thumbnails(0); }
    [[nodiscard]] std::size_t cached_thumbnail_count() const noexcept { return thumbnails_.size(); }

    // Leaving the player for the library starts a new Home visit (§14 E7): the next snapshot
    // picks the hero afresh, so the video just watched leads instead of the one pinned before.
    void start_home_visit() { unpin_hero(); }

    void unpin_hero();

    void unpin_hero_if_path(std::string_view path);

    // Forget the current hero so the next snapshot requests its still again (thumbnails
    // re-enabled in Settings).
    void invalidate_hero();

    // Full-size hero still from the library worker (§9.2), cropped to 2.39:1.
    void apply_hero_still(uint64_t cache_key, slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels);

    // Column change: only the direct-video rows depend on it (§10.7 G6). Continue Watching and
    // shelves keep their models, so shelf scroll positions and card instances survive.
    void set_grid_columns(int cols);

    [[nodiscard]] std::optional<std::string> breadcrumb_path_at(int index) const;

    // The library's display title for a video on screen, so a load shows it straight away
    // (a remote file's URI only carries its id; mpv learns the name once the stream opens).
    [[nodiscard]] std::optional<std::string> title_for_path(std::string_view path) const;

    // ---------------------------------------------------------------- keyboard focus (§11)
    void clear_focus();

    void set_shelf_first_visible(std::string key, int index) { first_visible_[std::move(key)] = std::max(0, index); }

    // 0 left, 1 right, 2 up, 3 down
    void focus_move(int dir);

    void focus_hero();

    // Enter on the focused card: same as a click (precomputed resumable from C++).
    void focus_activate();

    // What the library knows about a video on screen (playlist entries copy it, §5.1).
    struct VideoInfo {
        std::string title;
        double duration_sec = 0;
        uint64_t size = 0;
        bool unavailable = false;
        std::string unavailable_reason;
    };
    [[nodiscard]] std::optional<VideoInfo> video_info(std::string_view path) const;

    // The playlist on screen (LibraryNavKind::Playlist), or "".
    [[nodiscard]] std::string viewed_playlist() const;

    // The first entry Play in a playlist view starts at: (path, "entry:<id>"), skipping
    // unavailable entries (§5.6).
    [[nodiscard]] std::optional<std::pair<std::string, std::string>> first_playable_entry() const;

    // The queue a card click starts (docs/playlists-queue-spec.md §3.1). `section` is the card's
    // keyboard-focus section id ("hero", "cw", "grid", or a shelf folder path).
    [[nodiscard]] mpvx::app::QueueRequest queue_for_click(std::string_view section, std::string_view path) const;

private:
    struct ModelCellRef {
        std::shared_ptr<slint::VectorModel<VideoEntry>> model;
        size_t row_index;
    };
    enum class SectionKind : uint8_t { Hero, Shelf, Grid };
    struct Section {
        std::string key;   // "hero", "cw", "grid", or the shelf's folder path
        SectionKind kind;
        std::vector<ModelCellRef> cells;
        std::vector<std::string> ids;
    };
    struct Focus {
        std::string section;
        std::string id;
        int index = -1;  // fallback when the id disappears (§14 E8)
    };

    // Replaces a model's rows, touching only rows that changed when the row count is the same.
    // set_vector() resets the model, which makes Slint destroy and recreate every delegate
    // (lost hover/scroll state, a visible rebuild); set_row_data() just updates one.
    template <typename T>
    static void sync_rows(slint::VectorModel<T>& model, std::vector<T> rows) {
        if (model.row_count() != rows.size()) {
            model.set_vector(std::move(rows));
            return;
        }
        for (size_t i = 0; i < rows.size(); ++i) {
            if (auto cur = model.row_data(i); !cur || !(*cur == rows[i])) model.set_row_data(i, std::move(rows[i]));
        }
    }

    struct CachedThumbnail {
        slint::Image image;
        slint::Image bleed;
        bool has_bleed = false;
        uint64_t last_shown = 0;  // show_clock_ value
    };
    // Rebuilds on_screen_, trims the other thumbnails and asks for the missing ones on screen.
    void refresh_on_screen();
    // Keeps the thumbnails on screen and the `keep_offscreen` most recently shown others. The
    // cards of dropped ones lose their image too, without asking for it again.
    void trim_thumbnails(std::size_t keep_offscreen);

    static void set_ambient(VideoEntry& ve, uint32_t packed);

    [[nodiscard]] VideoEntry to_video_entry(
        const mpvx::ScannedVideoItem& item,
        const mpvx::StringArena& arena) const;

    void rebuild_direct_rows(const mpvx::LibraryViewSnapshot& snap);

    // Up Next (§9.1, watch-history spec §6.3): pinned per Home visit; otherwise the most recently
    // watched in-progress video, else the newest direct video. Only on Home without a search.
    const mpvx::ScannedVideoItem* choose_hero(const mpvx::LibraryViewSnapshot& snap);

    // Visual order, as VideoPicker lays it out (hero, Continue Watching, grid, shelves).
    void rebuild_sections();

    void locate_focus(int& si, int& idx) const;

    // After a rebuild: same (section, id), else the same index in the same section, else none.
    void resolve_focus();

    [[nodiscard]] int visual_column(const Section& s, int idx) const;

    void enter_section(int si, int col, bool from_above);

    void set_focus(int si, int idx, bool scroll);

    [[nodiscard]] std::optional<VideoEntry> focused_entry() const;

    void refresh_focused_entry();

    void publish_focus(bool scroll);

    // Bleed of the playing video, behind the library while the mini player runs (§6.3).
    void refresh_now_playing();

    slint::ComponentWeakHandle<MainWindow> ui_;  // weak: the window's callbacks own this controller
    std::shared_ptr<mpvx::LibraryService> library_;
    std::shared_ptr<const std::string> active_media_path_;
    std::shared_ptr<slint::VectorModel<FolderNode>> folders_model_;
    std::shared_ptr<slint::VectorModel<slint::SharedString>> breadcrumbs_model_;
    std::shared_ptr<slint::VectorModel<VideoEntry>> continue_model_;
    std::shared_ptr<slint::VectorModel<VideoGridRow>> direct_rows_model_;
    std::shared_ptr<slint::VectorModel<ShelfSection>> shelves_model_;
    std::shared_ptr<slint::VectorModel<VideoEntry>> hero_model_;
    std::vector<std::shared_ptr<slint::VectorModel<VideoEntry>>> shelf_models_;
    std::unordered_set<const void*> row_models_;
    std::vector<std::shared_ptr<slint::VectorModel<VideoEntry>>> row_model_list_;  // by row index
    uint32_t scan_gen_ = 0;  // VideoEntry::thumb_request for rows still missing a thumbnail
    std::vector<ModelCellRef> grid_cells_;

    int grid_columns_{4};
    std::shared_ptr<const mpvx::LibraryViewSnapshot> last_snapshot_;
    std::unordered_map<uint64_t, std::vector<ModelCellRef>> key_to_cells_;
    std::unordered_map<uint64_t, CachedThumbnail> thumbnails_;
    std::unordered_map<uint64_t, uint32_t> ambient_by_key_;
    static constexpr int kGridRowMargin = 2;  // rows loaded early above and below the screen
    int grid_first_row_{0};
    int grid_last_row_{5};  // until the window reports its real range
    std::unordered_set<int> shelves_in_view_;
    std::unordered_set<uint64_t> on_screen_;  // keys whose thumbnails are never dropped
    uint64_t now_playing_key_{0};
    uint64_t show_clock_{0};
    uint64_t view_clock_{0};  // show_clock_ when the current view was applied

    uint64_t hero_key_{0};
    uint64_t hero_pinned_key_{0};
    bool hero_pinned_from_cw_{false};
    bool hero_still_is_full_{false};

    std::vector<Section> sections_;
    Focus focus_;
    std::unordered_map<std::string, int> first_visible_;
    int grid_scroll_serial_{0};
};

} // namespace mpvx::app
